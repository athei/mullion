// contract: a wave operation in a block that then leaves its loop computes over the lanes that leave in that iteration,
// not over all that were in the loop: wave intrinsics work on "active lanes", those executing the same point of the
// program (HLSL Shader Model 6.0, Terminology,
// https://learn.microsoft.com/windows/win32/direct3dhlsl/hlsl-shader-model-6-0-features-for-direct3d-12).
// DXC marks such a break, so that no compiler moves the block behind the loop. an operation behind the loop has all
// lanes again. helper lanes, which wave operations leave out by default, run their own loop and have to leave it.
#include "d3d12_test.hpp"
#include <vector>

static const char hlsl[] = R"hlsl(
RWStructuredBuffer<uint4> o : register(u0);
uint key(uint t) { return (t * t + t / 3) % KEYS; }
[numthreads(LANES, 1, 1)]
void cs(uint t : SV_GroupIndex) {
  uint v = key(t), sum = 0, count = 0;
  while (true) {
    if (v == WaveReadLaneFirst(v)) {
      sum = WaveActiveSum(v + 1);
      break;
    }
  }
  // both sides of a branch leave the loop, each with an operation of its own
  while (true) {
    if (v == WaveReadLaneFirst(v)) {
      if (t & 1) {
        count = WaveActiveCountBits(true);
        break;
      } else {
        count = 1000 + WaveActiveCountBits(true);
        break;
      }
    }
  }
  o[t] = uint4(v, sum, count, WaveActiveSum(v + 1));
}

float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
// the target has one pixel, so the other three lanes of its quad are helpers, and each leaves alone
float2 ps(float4 p : SV_Position) : SV_Target {
  uint v = (uint(p.x) & 1) + 2 * (uint(p.y) & 1), count = 0, i = 0;
  while (true) {
    if (v == i) {
      count = WaveActiveCountBits(true);
      break;
    }
    i++;
  }
  // the derivative needs the helper lanes' iterations
  return float2(count, ddx_fine(float(i)));
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler) || !compiler.dxc) {
    printf("skipped: wave operations are DXIL only\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options, sizeof(options)));
  if (!expect(options.WaveOps && options.WaveLaneCountMin == options.WaveLaneCountMax,
              "wave support %d, lanes %u to %u", options.WaveOps, options.WaveLaneCountMin, options.WaveLaneCountMax))
    return verdict();
  const UINT lanes = options.WaveLaneCountMin, keys = 5;
  step("compile the wave loops");
  const std::vector<std::string> defines = {"LANES=" + std::to_string(lanes), "KEYS=" + std::to_string(keys)};
  auto cs = compiler.compile(hlsl, "cs", "cs", defines), vs = compiler.compile(hlsl, "vs", "vs", defines),
       ps = compiler.compile(hlsl, "ps", "ps", defines);
  if (!expect(!cs.empty() && !vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();

  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto root = root_signature(device.Get(), {1, &param});
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{root.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> compute, draw;
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC draw_desc{};
  draw_desc.pRootSignature = root.Get();
  draw_desc.VS = bytecode(vs);
  draw_desc.PS = bytecode(ps);
  draw_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  draw_desc.SampleMask = ~0u;
  draw_desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  draw_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  draw_desc.NumRenderTargets = 1;
  draw_desc.RTVFormats[0] = DXGI_FORMAT_R32G32_FLOAT;
  draw_desc.SampleDesc = {1, 0};
  CHECK(device->CreateGraphicsPipelineState(&draw_desc, IID_PPV_ARGS(&draw)));

  const UINT64 bytes = lanes * 4 * sizeof(UINT);
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, 1, 1, DXGI_FORMAT_R32G32_FLOAT, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 target_bytes;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &target_bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST),
       pixel = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, target_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(out && readback && pixel, "buffers were not created"))
    return verdict();
  CHECK(forget(readback.Get()));
  CHECK(forget(pixel.Get()));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_heap, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), compute.Get(),
                                  IID_PPV_ARGS(&list)));
  step("run the wave loops");
  list->SetComputeRootSignature(root.Get());
  list->SetComputeRootUnorderedAccessView(0, out->GetGPUVirtualAddress());
  list->Dispatch(1, 1, 1);
  list->SetPipelineState(draw.Get());
  list->SetGraphicsRootSignature(root.Get());
  D3D12_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
  D3D12_RECT scissor{0, 0, 1, 1};
  const float unwritten[4] = {-1, -1, -1, -1};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->OMSetRenderTargets(1, &rtv, TRUE, nullptr);
  list->ClearRenderTargetView(rtv, unwritten, 0, nullptr);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), out.Get());
  D3D12_TEXTURE_COPY_LOCATION to{pixel.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprint}},
      from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  auto key = [](UINT t) { return (t * t + t / 3) % keys; };
  UINT (*o)[4];
  CHECK(readback->Map(0, nullptr, (void **)&o));
  UINT all = 0;
  for (UINT t = 0; t < lanes; t++)
    all += key(t) + 1;
  for (UINT t = 0; t < lanes; t++) {
    UINT sum = 0, count = 0;
    for (UINT u = 0; u < lanes; u++)
      if (key(u) == key(t))
        sum += key(u) + 1, count += (u & 1) == (t & 1);
    const UINT wants[4] = {key(t), sum, t & 1 ? count : 1000 + count, all};
    const char *names[4] = {"key", "sum of the lanes that leave", "lanes that leave by one side",
                            "sum behind the loop"};
    for (UINT k = 0; k < 4; k++)
      expect(o[t][k] == wants[k], "thread %u, %s: %u, expected %u", t, names[k], o[t][k], wants[k]);
  }
  readback->Unmap(0, nullptr);
  float *drawn;
  CHECK(pixel->Map(0, nullptr, (void **)&drawn));
  expect(drawn[0] == 1, "the pixel counts %g lanes, expected 1", drawn[0]);
  expect(drawn[1] == 1, "the helper lane beside the pixel left %g iterations after it, expected 1", drawn[1]);
  pixel->Unmap(0, nullptr);
  return verdict();
}
