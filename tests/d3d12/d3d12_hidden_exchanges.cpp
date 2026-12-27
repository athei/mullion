// contract: a pixel shader that writes memory runs for each pixel its primitive covers, also where a later opaque draw
// or a nearer one drawn before hides it: the output merger tests the depth after the shader (D3D11.3 17.10), and what a
// draw writes to a UAV does not depend on the draws after it. source: D3D11_3_FunctionalSpec.htm, which D3D12 keeps for
// these rules. one with [earlydepthstencil] does not run where the test fails (16.12.1), so behind a nearer draw it
// writes nothing. the shader writes with nothing but compare-exchanges on a buffer:
// - one, two: one word of the pixel's own goes from 0 to 1, or two do
// - add: the same, and an add in a branch that no pixel takes
// - discard: the same, and a discard in such a branch
// - early: the same with [earlydepthstencil]
// - count: all runs of a row count in one word, in a loop that loads the word again before each exchange. at 1 sample
//   alone, as the GPU reset in one that ran per sample at 4
#include "d3d12_test.hpp"

enum Form { One, Two, Add, Discard, Early, Count, Forms };
enum Place { Alone, UnderLater, UnderLaterTarget, BehindNearer, Places };
static const char *const forms[] = {"one", "two", "add", "discard", "early", "count"};
static const char *const places[] = {"alone", "under a later draw", "under a later draw behind another target's",
                                     "behind a nearer draw"};
static constexpr UINT side = 64, pixels = side * side, words = 2 * pixels, turns = 1024;

static const char hlsl[] = R"hlsl(
cbuffer Draw : register(b0) { float depth; };
RWByteAddressBuffer words : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), depth, 1);
}
float4 plain() : SV_Target { return 1; }
#if FORM == 4
[earlydepthstencil]
#endif
float4 ps(float4 position : SV_Position
#if SAMPLES > 1
  , uint index : SV_SampleIndex
#endif
) : SV_Target {
  const uint2 at = uint2(position.xy);
  const uint pixel = at.y * SIDE + at.x;
  uint old;
#if FORM == 5
  bool done = false;
  for (uint turn = 0; turn < TURNS && !done; turn++) {
    const uint seen = words.Load(at.y * 4);
    words.InterlockedCompareExchange(at.y * 4, seen, seen + 1, old);
    done = old == seen;
  }
#else
  words.InterlockedCompareExchange(pixel * 4, 0, 1, old);
#endif
#if FORM == 1
  words.InterlockedCompareExchange((SIDE * SIDE + pixel) * 4, 0, 1, old);
#elif FORM == 2
  if (position.x < 0)
    words.InterlockedAdd(pixel * 4, 1);
#elif FORM == 3
  if (position.x < 0)
    discard;
#endif
#if SAMPLES > 1
  return float(old + index);
#else
  return float(old);
#endif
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
  const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0};
  ComPtr<ID3D12RootSignature> signatures[2];
  for (int table = 0; table < 2; table++) {
    D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
    params[0].Constants = {0, 0, 1};
    if (table) {
      params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      params[1].DescriptorTable = {1, &range};
    }
    signatures[table] = root_signature(device.Get(), {UINT(std::size(params)), params});
  }
  ComPtr<ID3D12DescriptorHeap> views, rtvs, dsvs;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                              D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2}, dsvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsvs_desc, IID_PPV_ARGS(&dsvs)));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv[2] = {rtvs->GetCPUDescriptorHandleForHeapStart()};
  rtv[1].ptr = rtv[0].ptr + device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  for (UINT samples : {1u, 4u}) {
    ComPtr<ID3D12Resource> targets[2], depth;
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                             {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    for (int i = 0; i < 2; i++) {
      CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            nullptr, IID_PPV_ARGS(&targets[i])));
      device->CreateRenderTargetView(targets[i].Get(), nullptr, rtv[i]);
    }
    desc.Format = DXGI_FORMAT_D32_FLOAT, desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                          IID_PPV_ARGS(&depth)));
    device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
    for (int form = 0; form < (samples > 1 ? Count : Forms); form++) {
      const std::vector<std::string> defines{"FORM=" + std::to_string(form), "SAMPLES=" + std::to_string(samples),
                                             "SIDE=" + std::to_string(side), "TURNS=" + std::to_string(turns)};
      const auto vs = compiler.compile(hlsl, "vs", "vs", defines), ps = compiler.compile(hlsl, "ps", "ps", defines),
                 plain = compiler.compile(hlsl, "plain", "ps", defines);
      if (!expect(!vs.empty() && !ps.empty() && !plain.empty(), "shaders did not compile"))
        return verdict();
      for (int table = 0; table < 2; table++) {
        // each writes the word and the depth only where the depth test is on
        ComPtr<ID3D12PipelineState> writing[2], hiding[2];
        for (int tested = 0; tested < 2; tested++) {
          D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{signatures[table].Get(), bytecode(vs), bytecode(ps)};
          pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
          pso.SampleMask = ~0u;
          pso.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
          pso.DepthStencilState.DepthEnable = tested;
          pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
          pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
          pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
          pso.NumRenderTargets = 1, pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
          pso.DSVFormat = tested ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
          pso.SampleDesc = {samples, 0};
          CHECK(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&writing[tested])));
          pso.PS = bytecode(plain);
          CHECK(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&hiding[tested])));
        }
        for (int place = 0; place < Places; place++) {
          step("%s, %s, %s, %u samples", forms[form], table ? "table" : "root", places[place], samples);
          // committed resources start with zeros
          constexpr UINT bytes = words * sizeof(UINT);
          auto memory = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
               readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
          if (!expect(memory && readback, "buffers could not be made"))
            return verdict();
          CHECK(forget(readback.Get()));
          D3D12_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
          view.Buffer.NumElements = words, view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
          device->CreateUnorderedAccessView(memory.Get(), nullptr, &view, views->GetCPUDescriptorHandleForHeapStart());
          ComPtr<ID3D12CommandAllocator> allocator;
          ComPtr<ID3D12GraphicsCommandList> list;
          CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
          CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&list)));
          const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
          const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
          const float black[4]{};
          const bool tested = place == BehindNearer;
          list->SetDescriptorHeaps(1, views.GetAddressOf());
          list->SetGraphicsRootSignature(signatures[table].Get());
          if (table)
            list->SetGraphicsRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
          else
            list->SetGraphicsRootUnorderedAccessView(1, memory->GetGPUVirtualAddress());
          list->RSSetViewports(1, &viewport);
          list->RSSetScissorRects(1, &scissor);
          list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          list->OMSetRenderTargets(1, &rtv[0], FALSE, tested ? &dsv : nullptr);
          list->ClearRenderTargetView(rtv[0], black, 0, nullptr);
          if (tested)
            list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
          auto draw = [&](ID3D12PipelineState *pipeline, float at) {
            list->SetPipelineState(pipeline);
            list->SetGraphicsRoot32BitConstants(0, 1, &at, 0);
            list->DrawInstanced(3, 1, 0, 0);
          };
          if (tested)
            draw(hiding[1].Get(), 0.25f);
          draw(writing[tested].Get(), 0.5f);
          if (place == UnderLaterTarget) {
            list->OMSetRenderTargets(1, &rtv[1], FALSE, nullptr);
            draw(hiding[0].Get(), 0.5f);
            list->OMSetRenderTargets(1, &rtv[0], FALSE, nullptr);
          }
          if (place == UnderLater || place == UnderLaterTarget)
            draw(hiding[0].Get(), 0.5f);
          transition(list.Get(), memory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
          list->CopyResource(readback.Get(), memory.Get());
          const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
          const UINT *got;
          if (!expect(ran == S_OK, "the device after the draws: %08lx", ran) ||
              FAILED(readback->Map(0, nullptr, (void **)&got)))
            return verdict();
          const UINT used = form == Count ? side : form == Two ? words : pixels,
                     want = form == Count ? side : form == Early && place == BehindNearer ? 0 : 1;
          UINT wrong = 0, last = 0;
          for (UINT i = 0; i < used; i++)
            if (got[i] != want)
              wrong++, last = got[i];
          expect(!wrong, "%u of %u words are wrong, the last one holds %u, want %u", wrong, used, last, want);
          readback->Unmap(0, nullptr);
        }
      }
    }
  }
  return verdict();
}
