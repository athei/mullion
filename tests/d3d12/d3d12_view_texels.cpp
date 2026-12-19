// Direct3D 12 leaves a buffer view undefined when the shader declares its slot as another kind of buffer
// (D3D12_SHADER_RESOURCE_VIEW_DESC; https://microsoft.github.io/DirectX-Specs/d3d/ResourceBinding.html). drivers read
// such a view anyway, and games ship shaders that do; the expectations here are those VKD3D-Proton's tests record of
// the drivers (tests/d3d12_robustness.c, test_undefined_typed_read_structured_raw, outside its AMD and
// Vulkan-descriptor-heap branches):
//   - a ByteAddressBuffer given a typed view reads the view's bytes, its elements times the format's size, from its
//     first element on, and 0 past them.
#include "d3d12_test.hpp"
#include <vector>

static const char hlsl[] = R"hlsl(
ByteAddressBuffer source : register(t0);
uint4 texel(uint i) { return uint4(source.Load(i * 4), 0, 0, 0); }
RWStructuredBuffer<uint4> results : register(u0);
[numthreads(64, 1, 1)] void read(uint i : SV_DispatchThreadID) { results[i] = texel(i); }
)hlsl";

static const UINT kWords = 256, kTexels = 64, kBase = 0x1000;

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  std::string read;
  if (!expect(!(read = compiler.compile(hlsl, "read", "cs")).empty(), "ByteAddressBuffer did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].DescriptorTable = {1, &range};
  auto rs = root_signature(device.Get(), {2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  ComPtr<ID3D12PipelineState> pipeline;
  D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(read)};
  CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));

  // the source's word i holds kBase + i
  auto data = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, kWords * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  {
    UINT *mapped;
    CHECK(data->Map(0, nullptr, (void **)&mapped));
    for (UINT i = 0; i < kWords; i++)
      mapped[i] = kBase + i;
    data->Unmap(0, nullptr);
  }
  auto results = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, kTexels * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, kWords * 4, D3D12_RESOURCE_STATE_COPY_DEST);

  // the views: typed ones of 8- and 16-byte elements, read raw
  struct View {
    DXGI_FORMAT format;
    UINT first, count;
  };
  const std::vector<View> views = {{DXGI_FORMAT_R32G32_UINT, 2, 6}, {DXGI_FORMAT_R32G32B32A32_UINT, 2, 6}};
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC hd{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(views.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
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
    desc.Buffer = {views[v].first, views[v].count, 0, D3D12_BUFFER_SRV_FLAG_NONE};
    device->CreateShaderResourceView(data.Get(), &desc, cpu(v));
  }

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // one dispatch with the source table at `source`, its results copied back: null when the list did not run
  auto run = [&](UINT source) -> const UINT * {
    if (FAILED(forget(back.Get())) || FAILED(allocator->Reset()) ||
        FAILED(list->Reset(allocator.Get(), pipeline.Get())))
      return nullptr;
    list->SetDescriptorHeaps(1, heap.GetAddressOf());
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootDescriptorTable(0, gpu(source));
    list->SetComputeRootUnorderedAccessView(1, results->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
    transition(list.Get(), results.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(back.Get(), 0, results.Get(), 0, kTexels * 16);
    transition(list.Get(), results.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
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
    step("a ByteAddressBuffer given view %u (typed, from element %u, %u elements)", v, view.first, view.count);
    UINT want[kTexels * 4] = {};
    UINT size = view.format == DXGI_FORMAT_R32G32_UINT ? 2 : 4, words = view.count * size;
    for (UINT i = 0; i < kTexels; i++)
      want[i * 4] = i < words ? kBase + view.first * size + i : 0;
    const UINT *got = run(v);
    if (!expect(got != nullptr, "the dispatch ran"))
      continue;
    UINT wrong = compare(got, want, kTexels * 4, 4);
    back->Unmap(0, nullptr);
    expect(!wrong, "%u of %u words are wrong", wrong, kTexels * 4);
  }
  return verdict();
}
