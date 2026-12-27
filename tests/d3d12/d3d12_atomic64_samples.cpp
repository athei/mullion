// contract: an atomic of a pixel shader on a typed resource builds on what every run before it left, at any sample
// count, and a run gives one output to all samples of its pixel. a pixel shader runs once for a pixel, and once for
// each sample if it takes SV_SampleIndex (D3D11.3 16.2), and an atomic is one step that returns what the memory held
// (22.17.24 imm_atomic_iadd, 22.17.22 imm_atomic_exch, there for 32 bits). shader model 6.6 has 64-bit atomics on
// RWBuffer<uint64_t> and RWTexture2D<uint64_t>, and an exchange on RWBuffer<float> and RWTexture2D<float>.
// https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_Int64_and_Float_Atomics.html
// a triangle covers SIDE by SIDE pixels, and every run does one atomic. the forms:
// - each: a run for each sample, on one element. an add leaves the number of runs there, and the runs get each number
//   below that once. in an exchange each run leaves a number of its own, from 1 on, and the runs get 0 and all numbers
//   but the one that stays. the runs count what they got in a buffer
// - sum: a run for each pixel adds 1 to one element and does not ask what it held. it ends at the number of pixels
// - old: a run for each pixel, on an element of its own, whose output is what that held. every sample has it
// - discard: the same with a max, and a run discards if the element held as much before. none did
// - shared: as old, but all pixels have one element: what a run gets is not known, but all samples of a pixel have it.
//   whether it is right at more than one sample is not asked (docs/workarounds.md)
// the last three read every sample of the target. a raw buffer is the control in the first two: its atomics take the
// same lock and read no texel. only shared can tell a run that gets 0 for what the element held, as old's and discard's
// elements hold 0. at more than one sample each and sum leave out textures and float exchanges, which lose what other
// runs did there (docs/workarounds.md)
#include "d3d12_test.hpp"
#include <algorithm>

static constexpr UINT side = 16, pixels = side * side, most_samples = 8, rounds = 5;

static const char hlsl[] = R"hlsl(
// each: how many runs got each number, and how many got one past them. old, discard and shared: the target's samples
RWByteAddressBuffer marks : register(u0);
Texture2DMS<uint> target : register(t0);
#if KIND == 0
RWByteAddressBuffer memory : register(u1);
#elif KIND == 1 || KIND == 3
RWBuffer<T> memory : register(u1);
#define WORD(i) memory[i]
#else
RWTexture2D<T> memory : register(u1);
#define WORD(i) memory[uint2((i) % SIDE, (i) / SIDE)]
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
T atomic(uint i, uint number) {
  T old = 0;
#if KIND == 0
  memory.InterlockedAdd64(8 * i, 1, old);
#elif KIND < 3
  InterlockedAdd(WORD(i), 1, old);
#else
  InterlockedExchange(WORD(i), float(number), old);
#endif
  return old;
}
uint pixel(float4 position) { return uint(position.y) * SIDE + uint(position.x); }
uint ps_each(float4 position : SV_Position, uint index : SV_SampleIndex) : SV_Target {
  T old = atomic(1, pixel(position) * SAMPLES + index + 1);
  marks.InterlockedAdd(4 * uint(min(old, T(MARKS))), 1);
  // DXC leaves an index that nothing uses out of the shader
  return index;
}
uint ps_old(float4 position : SV_Position) : SV_Target { return uint(atomic(pixel(position), 1)) + 1; }
uint ps_shared(float4 position : SV_Position) : SV_Target { return uint(atomic(1, pixel(position) + 1)) + 1; }
#if KIND < 3
uint ps_sum(float4 position : SV_Position) : SV_Target {
#if KIND == 0
  memory.InterlockedAdd64(8, 1);
#else
  InterlockedAdd(WORD(1), 1);
#endif
  return 1;
}
uint ps_discard(float4 position : SV_Position) : SV_Target {
  T old;
#if KIND == 0
  memory.InterlockedMax64(8 * pixel(position), 5, old);
#else
  InterlockedMax(WORD(pixel(position)), 5, old);
#endif
  if (5 <= old)
    discard;
  return 1;
}
#endif
[numthreads(SIDE, SIDE, 1)] void cs(uint2 at : SV_DispatchThreadID) {
  [unroll] for (uint i = 0; i < SAMPLES; i++)
    marks.Store(4 * ((at.y * SIDE + at.x) * SAMPLES + i), target.Load(at, i));
}
)hlsl";

enum Kind { Raw, TypedAdd, TextureAdd, TypedExchange, TextureExchange, Kinds };
static const char *const kinds[] = {
    "64-bit atomics on a raw buffer", "64-bit atomics on a typed buffer", "64-bit atomics on a texture",
    "a float exchange on a typed buffer", "a float exchange on a texture"
};
enum Form { Each, Sum, Old, Discard, Shared, Forms };
static const char *const forms[] = {"each", "sum", "old", "discard", "shared"}, *const entries[] = {
                                                                                    "ps_each", "ps_sum", "ps_old",
                                                                                    "ps_discard", "ps_shared"
                                                                                };

static bool
has(Kind kind, Form form, UINT samples) {
  if (kind >= TypedExchange && (form == Sum || form == Discard))
    return false;
  // Metal reads the texel ahead of the lock at more than one sample, so these lose others (docs/workarounds.md)
  if (kind >= TextureAdd && form <= Sum && samples > 1)
    return false;
  // a raw buffer's loads are not a texel's, and a target of one sample has no others
  return form <= Sum || (kind != Raw && samples > 1);
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  if (!compiler.dxc) {
    printf("skipped: 64-bit and float atomics are DXIL only\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS9 options{};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options, sizeof(options))) ||
      !options.AtomicInt64OnTypedResourceSupported) {
    printf("skipped: no 64-bit atomics on typed resources\n");
    return 77;
  }

  // a number for each run and one more, for what is no run's. a row of the texture, 256 bytes, is two of the buffer's
  const UINT most = pixels * most_samples, marks_size = 4 * (most + 1), words_at = (marks_size + 255) & ~255u,
             words_size = 256 * side;
  D3D12_DESCRIPTOR_RANGE ranges[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 2}
  };
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
  parameter.DescriptorTable = {2, ranges};
  auto rs = root_signature(device.Get(), {1, &parameter});
  auto marks = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, marks_size, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto words = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, words_size, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  const UINT zeros_size = std::max(marks_size, words_size);
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, zeros_size, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, words_at + words_size, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(rs && marks && words && zeros && readback ? S_OK : E_FAIL);
  void *zero;
  CHECK(zeros->Map(0, nullptr, &zero));
  memset(zero, 0, zeros_size);
  zeros->Unmap(0, nullptr);
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  const D3D12_DESCRIPTOR_HEAP_DESC rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  auto view_at = [&](UINT i) {
    auto at = views->GetCPUDescriptorHandleForHeapStart();
    at.ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return at;
  };
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  for (UINT kind = 0; kind < Kinds; kind++) {
    const bool wide = kind < TypedExchange, texel = kind == TextureAdd || kind == TextureExchange;
    const DXGI_FORMAT format = wide ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32_FLOAT;
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D};
    desc.Width = desc.Height = side, desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format, desc.SampleDesc = {1, 0}, desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> texture;
    CHECK(device->CreateCommittedResource(
        &gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)
    ));
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
    view.Buffer = {0, most + 1, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
    device->CreateUnorderedAccessView(marks.Get(), nullptr, &view, view_at(0));
    view.Buffer.NumElements = words_size / 4;
    if (kind != Raw)
      view.Format = format, view.Buffer.NumElements = pixels, view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    device->CreateUnorderedAccessView(
        texel ? texture.Get() : words.Get(), nullptr, texel ? nullptr : &view, view_at(1)
    );

    for (UINT samples : {1, 2, 4, 8}) {
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{DXGI_FORMAT_R32_UINT, samples};
      device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels));
      if (!levels.NumQualityLevels) {
        expect(samples == 2 || samples == 8, "no R32_UINT target of %u samples", samples);
        continue;
      }
      desc.Format = DXGI_FORMAT_R32_UINT, desc.SampleDesc = {samples, 0};
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      const D3D12_CLEAR_VALUE cleared{DXGI_FORMAT_R32_UINT};
      ComPtr<ID3D12Resource> target;
      CHECK(device->CreateCommittedResource(
          &gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &cleared, IID_PPV_ARGS(&target)
      ));
      device->CreateRenderTargetView(target.Get(), nullptr, rtv);
      device->CreateShaderResourceView(target.Get(), nullptr, view_at(2));
      const std::vector<std::string> defines{
          "KIND=" + std::to_string(kind), std::string("T=") + (wide ? "uint64_t" : "float"),
          "SIDE=" + std::to_string(side), "SAMPLES=" + std::to_string(samples), "MARKS=" + std::to_string(most)
      };

      for (UINT form = 0; form < Forms; form++) {
        if (!has(Kind(kind), Form(form), samples))
          continue;
        step("%s, %u samples, %s", kinds[kind], samples, forms[form]);
        const bool reads_target = form >= Old;
        const auto vs = compiler.compile(hlsl, "vs", "vs_6_6", defines),
                   ps = compiler.compile(hlsl, entries[form], "ps_6_6", defines),
                   cs = reads_target ? compiler.compile(hlsl, "cs", "cs_6_6", defines) : vs;
        if (!expect(!vs.empty() && !ps.empty() && !cs.empty(), "the shaders did not compile"))
          continue;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get();
        pd.VS = bytecode(vs), pd.PS = bytecode(ps);
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = ~0u;
        pd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1, pd.RTVFormats[0] = DXGI_FORMAT_R32_UINT, pd.SampleDesc = {samples, 0};
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{rs.Get(), bytecode(cs)};
        ComPtr<ID3D12PipelineState> pipeline, reader;
        HRESULT made = device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pipeline));
        if (SUCCEEDED(made) && reads_target)
          made = device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&reader));
        if (!expect(SUCCEEDED(made), "the pipelines: %#lx", made))
          continue;
        UINT split = 0;
        for (UINT round = 0; round < rounds; round++) {
          CHECK(forget(readback.Get()));
          CHECK(allocator->Reset());
          CHECK(list->Reset(allocator.Get(), pipeline.Get()));
          list->CopyBufferRegion(marks.Get(), 0, zeros.Get(), 0, marks_size);
          list->CopyBufferRegion(words.Get(), 0, zeros.Get(), 0, words_size);
          D3D12_TEXTURE_COPY_LOCATION placed{zeros.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
              texels{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          placed.PlacedFootprint = {0, {format, side, side, 1, 256}};
          list->CopyTextureRegion(&texels, 0, 0, 0, &placed, nullptr);
          for (auto resource : {marks.Get(), words.Get(), texture.Get()})
            transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
          list->SetDescriptorHeaps(1, views.GetAddressOf());
          list->SetGraphicsRootSignature(rs.Get());
          list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
          const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
          const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
          list->RSSetViewports(1, &viewport);
          list->RSSetScissorRects(1, &scissor);
          list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
          const float none[4] = {};
          list->ClearRenderTargetView(rtv, none, 0, nullptr);
          list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          list->DrawInstanced(3, 1, 0, 0);
          if (reads_target) {
            transition(
                list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            );
            list->SetComputeRootSignature(rs.Get());
            list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
            list->SetPipelineState(reader.Get());
            list->Dispatch(1, 1, 1);
            transition(
                list.Get(), target.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_RENDER_TARGET
            );
          }
          for (auto resource : {marks.Get(), words.Get(), texture.Get()})
            transition(list.Get(), resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
          list->CopyBufferRegion(readback.Get(), 0, marks.Get(), 0, marks_size);
          placed.pResource = readback.Get(), placed.PlacedFootprint.Offset = words_at;
          if (texel)
            list->CopyTextureRegion(&placed, 0, 0, 0, &texels, nullptr);
          else
            list->CopyBufferRegion(readback.Get(), words_at, words.Get(), 0, words_size);
          for (auto resource : {marks.Get(), words.Get(), texture.Get()})
            transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
          const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
          if (!expect(ran == S_OK, "the device after the draw: %08lx", ran))
            return verdict();
          const char *bytes;
          CHECK(readback->Map(0, nullptr, (void **)&bytes));
          auto got = reinterpret_cast<const UINT *>(bytes);

          if (form <= Sum) {
            const UINT runs = pixels * (form == Each ? samples : 1);
            // what the element holds, as a number of the marks
            UINT64 left = 0;
            if (wide) {
              memcpy(&left, bytes + words_at + 8, sizeof(left));
              expect(left == runs, "round %u: %u runs add 1 and leave %llu", round, runs, left);
            } else {
              float number;
              memcpy(&number, bytes + words_at + 4, sizeof(number));
              left = number >= 1 && number <= float(runs) ? UINT64(number) : 0;
              expect(left && float(left) == number, "round %u: %g stays, want a run's number", round, number);
            }
            // the add gives 0 to runs - 1. the exchange gives 0 to runs, without the one that stays
            UINT wrong = 0, first = 0;
            for (UINT number = 0; form == Each && number <= most; number++) {
              const UINT want = wide ? number < runs : number <= runs && number != left;
              if (got[number] != want && !wrong++)
                first = number;
            }
            expect(!wrong, "round %u: %u numbers wrong, the first: %u runs got %u", round, wrong, got[first], first);
          } else {
            UINT wrong = 0, first = 0, here = 0;
            for (UINT i = 0; i < pixels * samples; i++) {
              const UINT want = form == Shared ? got[i - i % samples] : 1;
              if ((got[i] != want || !got[i]) && !wrong++)
                first = i;
            }
            for (UINT i = 0; i < pixels; i++)
              here += std::any_of(got + i * samples, got + (i + 1) * samples, [&](UINT v) {
                return v != got[i * samples];
              });
            split += here;
            expect(
                !wrong, "round %u: %u samples wrong, in %u pixels samples differ, the first: pixel %u, sample %u is %u",
                round, wrong, here, first / samples, first % samples, got[first]
            );
          }
          readback->Unmap(0, nullptr);
        }
        if (reads_target)
          printf(
              "%s, %u samples, %s: samples differ in %u of %u pixels\n", kinds[kind], samples, forms[form], split,
              rounds * pixels
          );
      }
    }
  }
  return verdict();
}
