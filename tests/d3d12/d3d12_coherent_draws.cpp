// contract: a pixel shader's globallycoherent read behind a barrier sees what another draw of the pass stored there
// before it raised a flag that the reader saw up (globallycoherent "causes memory barriers and syncs to flush data across
// the entire GPU such that other groups can see writes", HLSL, RWTexture2D). Metal's compiler does a texel read once for
// all samples of a pixel, ahead of the look at the flag, if the samples have the texel in common.
// the first draw stores the round's number to each texel, has a barrier and raises the texel's flag. the second waits for
// the flag, has a barrier and reads the texel, at 4 samples and once for each. nothing else orders the draws, so a run
// that gave up on the flag proves nothing and does not count. a reader that also writes the texture has a view that
// Metal knows as writable
#include "d3d12_test.hpp"

enum Kind { Texture, Typed, Kinds };
enum Count { Runs, Saw, Old, Counts };
static const char *const kinds[] = {"texture", "typed buffer"};
static constexpr UINT side = 64, rounds = 64, samples = 4;
static const char hlsl[] = R"hlsl(
#if KIND == 0
globallycoherent RWTexture2D<uint> memory : register(u0);
#define TEXEL(p) memory[p]
#else
globallycoherent RWBuffer<uint> memory : register(u0);
#define TEXEL(p) memory[(p).y * SIDE + (p).x]
#endif
RWStructuredBuffer<uint> flags : register(u1);
RWStructuredBuffer<uint> result : register(u2);
cbuffer Constants : register(b0) { uint round, across; }
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(float2(id & 1, id >> 1) * 4 - 1, 0.5, 1); }
uint write(float4 position : SV_Position) : SV_Target {
  uint2 at = uint2(position.xy);
  uint old;
  TEXEL(at) = round;
  DeviceMemoryBarrier();
  InterlockedMax(flags[at.y * SIDE + at.x], round, old);
  return old;
}
uint read(float4 position : SV_Position, uint index : SV_SampleIndex) : SV_Target {
  uint2 at = uint2(position.xy), from = at ^ across;
  uint seen;
  [loop] for (uint turn = 0; turn < 256; turn++) {
    InterlockedOr(flags[from.y * SIDE + from.x], 0, seen);
    if (seen == round) break;
  }
  DeviceMemoryBarrier();
  uint value = TEXEL(from);
#if WRITES
  // the half of the texture that nothing reads
  TEXEL(uint2(at.x, at.y + SIDE)) = value;
#endif
  InterlockedAdd(result[0], 1);
  if (seen == round) InterlockedAdd(result[1], 1);
  if (seen == round && value != round) InterlockedAdd(result[2], 1);
  return value + index;
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1};
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                   {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                   {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                   {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[0].DescriptorTable = {1, &range};
  params[1].Descriptor.ShaderRegister = 1;
  params[2].Descriptor.ShaderRegister = 2;
  params[3].Constants = {0, 0, 2};
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  if (!expect(rs, "root signature"))
    return verdict();
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                              D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R32_UINT,
                                        {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET},
      texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side * 2, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                   D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  for (UINT kind = 0; kind < Kinds; kind++)
    for (bool writes : {false, true}) {
      const std::vector<std::string> defines{"SIDE=" + std::to_string(side), "KIND=" + std::to_string(kind),
                                             "WRITES=" + std::to_string(writes)};
      const auto vs = compiler.compile(hlsl, "vs", "vs", defines), write = compiler.compile(hlsl, "write", "ps", defines),
                 read = compiler.compile(hlsl, "read", "ps", defines);
      if (!expect(!vs.empty() && !write.empty() && !read.empty(), "shaders did not compile"))
        return verdict();
      ComPtr<ID3D12PipelineState> pipelines[2];
      for (UINT i = 0; i < 2; i++) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(i ? read : write)};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = ~0u;
        desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT, desc.SampleDesc = {samples, 0};
        CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[i])));
      }
      // the texel of the pixel itself, of its neighbour and of one in another tile of the pixel's group
      for (UINT across : {0u, 1u, 15u}) {
        step("%s, a reader that %s, texel ^%u", kinds[kind], writes ? "also writes it" : "only reads it", across);
        ComPtr<ID3D12Resource> memory;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
        view.Buffer.NumElements = side * side * 2;
        if (kind == Texture) {
          CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &texture_desc,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&memory)));
        } else {
          memory = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, view.Buffer.NumElements * sizeof(UINT),
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        }
        auto flags = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, side * side * sizeof(UINT),
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
             result = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, Counts * sizeof(UINT),
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
             readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, Counts * sizeof(UINT),
                               D3D12_RESOURCE_STATE_COPY_DEST);
        if (!expect(memory && flags && result && readback, "resources could not be made"))
          return verdict();
        device->CreateUnorderedAccessView(memory.Get(), nullptr, kind == Texture ? nullptr : &view,
                                          views->GetCPUDescriptorHandleForHeapStart());
        CHECK(forget(readback.Get()));
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&list)));
        const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
        const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
        list->SetDescriptorHeaps(1, views.GetAddressOf());
        list->SetGraphicsRootSignature(rs.Get());
        list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
        list->SetGraphicsRootUnorderedAccessView(1, flags->GetGPUVirtualAddress());
        list->SetGraphicsRootUnorderedAccessView(2, result->GetGPUVirtualAddress());
        list->SetGraphicsRoot32BitConstant(3, across, 1);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (UINT round = 1; round <= rounds; round++) {
          list->SetGraphicsRoot32BitConstant(3, round, 0);
          for (auto &pipeline : pipelines) {
            list->SetPipelineState(pipeline.Get());
            list->DrawInstanced(3, 1, 0, 0);
          }
          const D3D12_RESOURCE_BARRIER all{D3D12_RESOURCE_BARRIER_TYPE_UAV};
          list->ResourceBarrier(1, &all);
        }
        transition(list.Get(), result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyResource(readback.Get(), result.Get());
        const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
        const UINT *got;
        if (!expect(ran == S_OK, "the device after the draws: %08lx", ran) ||
            FAILED(readback->Map(0, nullptr, (void **)&got)))
          return verdict();
        constexpr UINT runs = side * side * samples * rounds;
        expect(got[Runs] == runs, "%u runs of the reader, expected %u", got[Runs], runs);
        expect(got[Saw], "no run of the reader saw a flag");
        expect(!got[Old], "%u of %u runs that saw the flag read an old value", got[Old], got[Saw]);
        readback->Unmap(0, nullptr);
      }
    }
  return verdict();
}
