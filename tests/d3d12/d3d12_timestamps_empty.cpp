// contract: a timestamp is the GPU clock "at the instant that the GPU is finished with all the preceding workload"
// (D3D11.3 functional specification, 20.4.3), also where that work turns out to be none: an indirect dispatch or draw
// whose arguments, or whose count, are zero, and a dispatch of no groups. Metal writes no timestamp in a compute
// encoder that dispatched nothing since the one before, and what is read then is the clock of an earlier submission,
// so the list runs several times: each time its timestamps are in order and between the clocks around it.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#20.4.3%20TIMESTAMP
#include "d3d12_test.hpp"
#include <functional>

static const char hlsl[] = R"hlsl(
RWStructuredBuffer<uint> output : register(u0);
[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) { output[id.x] = id.x; }
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
float4 ps() : SV_Target { return 1; }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cs = compiler.compile(hlsl, "cs", "cs"), vs = compiler.compile(hlsl, "vs", "vs"),
       ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!cs.empty() && !vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto roots = root_signature(device.Get(), {1, &parameter});
  if (!expect(roots, "no root signature"))
    return verdict();
  ComPtr<ID3D12PipelineState> compute, graphics;
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{roots.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&graphics)));
  constexpr UINT side = 64;
  const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, desc.RTVFormats[0], {1, 0},
                                         D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                        IID_PPV_ARGS(&target)));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  // the arguments of every indirect command, and its count, are zeros: a new buffer's contents
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto output = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto results = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(zeros && output && results, "no buffers"))
    return verdict();
  ComPtr<ID3D12CommandSignature> dispatches, draws;
  D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
  D3D12_COMMAND_SIGNATURE_DESC signature{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &argument};
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&dispatches)));
  argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  signature.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&draws)));

  auto dispatch = [&] {
    list->SetPipelineState(compute.Get());
    list->Dispatch(1, 1, 1);
  };
  const std::pair<const char *, std::function<void()>> cases[] = {
      {"an indirect dispatch of no groups",
       [&] { list->ExecuteIndirect(dispatches.Get(), 1, zeros.Get(), 0, nullptr, 0); }},
      {"an indirect dispatch whose count is zero",
       [&] { list->ExecuteIndirect(dispatches.Get(), 1, zeros.Get(), 0, zeros.Get(), 1024); }},
      {"a dispatch of no groups", [&] { list->Dispatch(0, 1, 1); }},
      {"an indirect draw of no vertices",
       [&] {
         list->SetPipelineState(graphics.Get());
         list->ExecuteIndirect(draws.Get(), 1, zeros.Get(), 0, nullptr, 0);
       }},
      {"a draw of no instances",
       [&] {
         list->SetPipelineState(graphics.Get());
         list->DrawInstanced(3, 0, 0, 0);
       }},
  };
  constexpr UINT stamps = 5;
  ComPtr<ID3D12QueryHeap> heap;
  const D3D12_QUERY_HEAP_DESC heap_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, stamps};
  CHECK(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  for (auto &[name, empty] : cases)
    for (UINT round = 0; round < 8; round++) {
      step("%s, submission %u", name, round);
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      list->SetComputeRootSignature(roots.Get());
      list->SetGraphicsRootSignature(roots.Get());
      list->SetComputeRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
      list->SetGraphicsRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
      const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      UINT i = 0;
      auto stamp = [&] { list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i++); };
      // alone in its pass, which the copy ends, and then after work of its own kind
      list->SetPipelineState(compute.Get());
      empty();
      stamp();
      list->CopyBufferRegion(results.Get(), 128, zeros.Get(), 0, 64);
      stamp();
      dispatch();
      stamp();
      empty();
      stamp();
      empty();
      stamp();
      list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, stamps, results.Get(), 0);
      CHECK(forget(results.Get()));
      UINT64 before, after, cpu, *t;
      CHECK(queue->GetClockCalibration(&before, &cpu));
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      CHECK(queue->GetClockCalibration(&after, &cpu));
      CHECK(results->Map(0, nullptr, (void **)&t));
      bool good = t[0] >= before && t[stamps - 1] <= after;
      for (UINT k = 1; k < stamps; k++)
        good &= t[k] >= t[k - 1];
      expect(good, "timestamps %llu, %llu, %llu, %llu, %llu, between %llu and %llu", t[0], t[1], t[2], t[3], t[4], before,
             after);
      results->Unmap(0, nullptr);
    }
  return verdict();
}
