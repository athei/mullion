// Direct3D 12 leaves a buffer view undefined when the shader declares its slot as another kind of buffer
// (D3D12_SHADER_RESOURCE_VIEW_DESC; https://microsoft.github.io/DirectX-Specs/d3d/ResourceBinding.html). drivers read
// such a view anyway, and games ship shaders that do; the expectations here are those VKD3D-Proton's tests record of
// the drivers (tests/d3d12_robustness.c, test_undefined_typed_read_structured_raw and
// test_undefined_structured_raw_read_typed, outside their AMD and Vulkan-descriptor-heap branches):
//   - a ByteAddressBuffer given a typed view reads the view's bytes, its elements times the format's size, from its
//     first element on, and 0 past them;
//   - a Buffer<uint4> or Buffer<float4> given a raw view reads its 32-bit words as R32_UINT texels (x, 0, 0, 1), and
//     given a structured view reads texels of the most of four 32-bit components whose size divides the stride, as
//     NVIDIA's drivers do, the components the texel lacks 0 and alpha 1; a float slot reads the bits; a texel past
//     the view reads (0, 0, 0, 1).
// a RWBuffer<uint4> given a raw or structured view writes the texel it would read, and nothing past the view.
#include "d3d12_test.hpp"
#include <vector>

static const char hlsl[] = R"hlsl(
#if KIND == 0
ByteAddressBuffer source : register(t0);
uint4 texel(uint i) { return uint4(source.Load(i * 4), 0, 0, 0); }
#elif KIND == 1
Buffer<uint4> source : register(t0);
uint4 texel(uint i) { return source[i]; }
#else
Buffer<float4> source : register(t0);
uint4 texel(uint i) { return asuint(source[i]); }
#endif
RWStructuredBuffer<uint4> results : register(u0);
RWBuffer<uint4> target : register(u1);
[numthreads(64, 1, 1)] void read(uint i : SV_DispatchThreadID) { results[i] = texel(i); }
[numthreads(64, 1, 1)] void write(uint i : SV_DispatchThreadID) { target[i] = uint4(100 + i, 200 + i, 300 + i, 400 + i); }
)hlsl";

static const UINT kWords = 256, kTexels = 64, kBase = 0x1000, kUntouched = 0xdeadbeef;

// the 32-bit components of a texel a typed slot reads of a structured view of `stride` bytes, 1 for a raw view (0)
static UINT
components(UINT stride) {
  return !stride ? 1 : stride % 16 == 0 ? 4 : stride % 12 == 0 ? 3 : stride % 8 == 0 ? 2 : 1;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const char *kinds[] = {"ByteAddressBuffer", "Buffer<uint4>", "Buffer<float4>"};
  std::string reads[3], write;
  for (int k = 0; k < 3; k++)
    if (!expect(
            !(reads[k] = compiler.compile(hlsl, "read", "cs", {"KIND=" + std::to_string(k)})).empty(),
            "%s did not compile", kinds[k]
        ))
      return verdict();
  if (!expect(!(write = compiler.compile(hlsl, "write", "cs", {"KIND=1"})).empty(), "RWBuffer<uint4> did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_DESCRIPTOR_RANGE ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0}
  };
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}
  };
  params[0].DescriptorTable = {1, &ranges[0]};
  params[1].DescriptorTable = {1, &ranges[1]};
  auto rs = root_signature(device.Get(), {3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  ComPtr<ID3D12PipelineState> pipelines[4];
  for (int k = 0; k < 4; k++) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(k < 3 ? reads[k] : write)};
    CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipelines[k])));
  }

  // the source's word i holds kBase + i; the target starts as kUntouched, copied from `fill`
  auto data = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, kWords * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto fill = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, kWords * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  {
    UINT *mapped;
    CHECK(data->Map(0, nullptr, (void **)&mapped));
    for (UINT i = 0; i < kWords; i++)
      mapped[i] = kBase + i;
    data->Unmap(0, nullptr);
    CHECK(fill->Map(0, nullptr, (void **)&mapped));
    for (UINT i = 0; i < kWords; i++)
      mapped[i] = kUntouched;
    fill->Unmap(0, nullptr);
  }
  auto results = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, kTexels * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto target = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, kWords * 4, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, kWords * 4, D3D12_RESOURCE_STATE_COPY_DEST);

  // the views: typed ones of 8- and 16-byte elements (read raw), a raw one, structured ones of each stride (read
  // typed); a raw and a structured one of the target (written typed)
  struct View {
    DXGI_FORMAT format;
    UINT first, count, stride;
    bool raw;
  };
  const UINT strides[] = {4, 8, 12, 16, 24, 32};
  std::vector<View> views = {
      {DXGI_FORMAT_R32G32_UINT, 2, 6, 0, false},
      {DXGI_FORMAT_R32G32B32A32_UINT, 2, 6, 0, false},
      {DXGI_FORMAT_R32_TYPELESS, 4, 16, 0, true}
  };
  for (UINT stride : strides)
    views.push_back({DXGI_FORMAT_UNKNOWN, 1, 5, stride, false});
  const View writes[] = {{DXGI_FORMAT_R32_TYPELESS, 0, 16, 0, true}, {DXGI_FORMAT_UNKNOWN, 2, 4, 8, false}};
  const UINT write_slot = UINT(views.size());
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC hd{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, write_slot + 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
  const UINT increment = device->GetDescriptorHandleIncrementSize(hd.Type);
  auto cpu = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * increment};
  };
  auto gpu = [&](UINT i) {
    return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * increment};
  };
  for (UINT v = 0; v < views.size(); v++) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{
        views[v].format, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
    };
    desc.Buffer = {
        views[v].first, views[v].count, views[v].stride,
        views[v].raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE
    };
    device->CreateShaderResourceView(data.Get(), &desc, cpu(v));
  }
  for (UINT w = 0; w < 2; w++) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{writes[w].format, D3D12_UAV_DIMENSION_BUFFER};
    desc.Buffer = {
        writes[w].first, writes[w].count, writes[w].stride, 0,
        writes[w].raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE
    };
    device->CreateUnorderedAccessView(target.Get(), nullptr, &desc, cpu(write_slot + w));
  }

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // one dispatch of a pipeline with the source table at `source` and the target table at `slot`, its results (or the
  // target, when `written`) copied back: null when the list did not run. the target starts and ends in COPY_DEST
  auto run = [&](int pipeline, UINT source, UINT slot, bool written) -> const UINT * {
    if (FAILED(forget(back.Get())) || FAILED(allocator->Reset()) ||
        FAILED(list->Reset(allocator.Get(), pipelines[pipeline].Get())))
      return nullptr;
    list->CopyBufferRegion(target.Get(), 0, fill.Get(), 0, kWords * 4);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetDescriptorHeaps(1, heap.GetAddressOf());
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootDescriptorTable(0, gpu(source));
    list->SetComputeRootDescriptorTable(1, gpu(slot));
    list->SetComputeRootUnorderedAccessView(2, results->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
    auto from = written ? target.Get() : results.Get();
    transition(list.Get(), from, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(back.Get(), 0, from, 0, written ? kWords * 4 : kTexels * 16);
    if (written) {
      transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    } else {
      transition(list.Get(), results.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    const UINT *got;
    if (FAILED(submit(device.Get(), queue.Get(), list.Get())) || FAILED(back->Map(0, nullptr, (void **)&got)))
      return nullptr;
    return got;
  };
  auto compare = [&](const UINT *got, const UINT *want, UINT words, UINT per) {
    UINT wrong = 0;
    for (UINT i = 0; i < words; i++)
      if (got[i] != want[i] && wrong++ < 3)
        printf("  word %u of %u: %#x, not %#x\n", i % per, i / per, got[i], want[i]);
    return wrong;
  };

  for (UINT v = 0; v < views.size(); v++) {
    const View &view = views[v];
    bool typed = view.format != DXGI_FORMAT_UNKNOWN && !view.raw;
    // a typed view is read raw; a raw or structured one through both typed slots
    for (int k = typed ? 0 : 1; k <= (typed ? 0 : 2); k++) {
      step(
          "a %s given view %u (%s of stride %u, from element %u, %u elements)", kinds[k], v,
          typed      ? "typed"
          : view.raw ? "raw"
                     : "structured",
          view.stride, view.first, view.count
      );
      UINT want[kTexels * 4] = {};
      if (typed) {
        UINT size = view.format == DXGI_FORMAT_R32G32_UINT ? 2 : 4, words = view.count * size;
        for (UINT i = 0; i < kTexels; i++)
          want[i * 4] = i < words ? kBase + view.first * size + i : 0;
      } else {
        UINT c = components(view.stride), start = view.raw ? view.first : view.first * view.stride / 4;
        UINT texels = (view.raw ? view.count : view.count * view.stride / 4) / c;
        for (UINT i = 0; i < kTexels; i++) {
          want[i * 4 + 3] = 1;
          for (UINT k = 0; k < c && i < texels; k++)
            want[i * 4 + k] = kBase + start + i * c + k;
        }
      }
      const UINT *got = run(k, v, write_slot, false);
      if (!expect(got != nullptr, "the dispatch ran"))
        continue;
      UINT wrong = compare(got, want, kTexels * 4, 4);
      back->Unmap(0, nullptr);
      expect(!wrong, "%u of %u words are wrong", wrong, kTexels * 4);
    }
  }

  for (UINT w = 0; w < 2; w++) {
    const View &view = writes[w];
    step(
        "a RWBuffer<uint4> given a %s view of stride %u, from element %u, %u elements", view.raw ? "raw" : "structured",
        view.stride, view.first, view.count
    );
    UINT c = components(view.stride), start = view.raw ? view.first : view.first * view.stride / 4;
    UINT texels = (view.raw ? view.count : view.count * view.stride / 4) / c;
    std::vector<UINT> want(kWords, kUntouched);
    for (UINT i = 0; i < texels; i++)
      for (UINT k = 0; k < c; k++)
        want[start + i * c + k] = 100 * (k + 1) + i;
    const UINT *got = run(3, 0, write_slot + w, true);
    if (!expect(got != nullptr, "the dispatch ran"))
      continue;
    UINT wrong = compare(got, want.data(), kWords, 1);
    back->Unmap(0, nullptr);
    expect(!wrong, "%u of %u words are wrong", wrong, kWords);
  }
  return verdict();
}
