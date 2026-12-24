// contract: a pipeline statistics query counts the application draws recorded between its BeginQuery and its EndQuery,
// and no others, however the draws are batched: a burst of more than a thousand, ranges that overlap, a draw after
// EndQuery in the same pass, a pass a visibility query splits in two, and draws a predicate turns off. "only the
// difference between two independant statistic requests will provide meaningful information"; "A triangle list
// without indexing has valid VSInvocations only 12" for four triangles (D3D11.3 20.4.7): each submitted vertex runs
// once. A predicated draw whose predicate enables predication is not executed, so it counts nothing
// (D3D12_PREDICATION_OP_EQUAL_ZERO "Enables predication if all 64-bits are zero"). each command an ExecuteIndirect
// runs is a draw like another, of the commands the count buffer lets run where there is one, on every execution of the
// list: "GSInvocations", "Number of times a geometry shader was invoked", "GSPrimitives", "Number of primitives output
// by a geometry shader" (20.4.7), which reach the clipper in place of its inputs.
// sources: https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_predication_op
#include "d3d12_test.hpp"
#include <array>
#include <cstddef>

static const char hlsl[] = R"hlsl(
// two triangles that cover the target. no table of corners: Metal's shader validation loses a shader's constants where
// its pipeline draws indirectly (docs/TESTING.md 6.1)
float4 vs(uint id : SV_VertexID) : SV_Position {
  uint corner = id % 6;
  return float4(corner == 1 || corner >= 4 ? 1 : -1, corner < 2 || corner == 4 ? 1 : -1, 0.5, 1);
}
struct Vertex { float4 position : SV_Position; };
// each triangle twice
[maxvertexcount(6)] void gs(triangle Vertex input[3], inout TriangleStream<Vertex> output) {
  for (uint copy = 0; copy < 2; copy++) {
    for (uint i = 0; i < 3; i++) output.Append(input[i]);
    output.RestartStrip();
  }
}
uint ps() : SV_Target { return 1; }
)hlsl";

// the counts of ExecuteIndirect's draws. `desc` draws without a geometry shader into `rtv`
static int
indirect_draws(const Compiler &compiler, ID3D12Device *device, ID3D12CommandQueue *queue,
               D3D12_GRAPHICS_PIPELINE_STATE_DESC desc, D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT width, UINT height) {
  auto gs = compiler.compile(hlsl, "gs", "gs");
  if (!expect(!gs.empty(), "HLSL did not compile"))
    return verdict();
  desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
  ComPtr<ID3D12PipelineState> pipelines[2];
  for (bool geometry : {false, true}) {
    if (geometry)
      desc.GS = bytecode(gs);
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[geometry])));
  }
  enum { List, IndexedList, Strip, Kinds };
  static const char *const kinds[] = {"a list", "an indexed list", "a strip with a cut"};
  // how many commands may run, and how many the count buffer lets run
  enum { Two, OneOfTwo, NoneOfTwo, One, Calls };
  static const char *const calls[] = {"two commands", "one of two commands", "none of two commands", "one command"};
  struct Upload {
    D3D12_DRAW_ARGUMENTS list[2];
    D3D12_DRAW_INDEXED_ARGUMENTS indexed[2], strip[2];
    UINT counts[2];
    UINT16 indices[9];
  };
  // the indices are two quads, each a strip of two triangles. the two commands of a call differ, so that neither stands
  // in for the other
  static constexpr Upload arguments{
      {{6, 3, 0, 0}, {3, 1, 0, 0}},
      {{3, 5, 0, 0, 0}, {3, 2, 5, 0, 0}},
      {{9, 3, 0, 0, 0}, {4, 1, 0, 0, 0}},
      {1, 0},
      {0, 1, 2, 5, 0xffff, 0, 1, 2, 5}
  };
  static constexpr UINT64 primitives[Kinds][2] = {{2 * 3, 1}, {5, 2}, {4 * 3, 2}};
  auto upload = buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(Upload), D3D12_RESOURCE_STATE_GENERIC_READ);
  const UINT queries = 2 * Kinds * Calls;
  auto results = buffer(device, D3D12_HEAP_TYPE_READBACK, queries * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
                        D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && results, "buffers could not be made"))
    return verdict();
  void *mapped;
  CHECK(upload->Map(0, nullptr, &mapped));
  memcpy(mapped, &arguments, sizeof(arguments));
  upload->Unmap(0, nullptr);
  const D3D12_INDEX_BUFFER_VIEW view{upload->GetGPUVirtualAddress() + offsetof(Upload, indices),
                                     sizeof(Upload::indices), DXGI_FORMAT_R16_UINT};
  ComPtr<ID3D12CommandSignature> draw, draw_indexed;
  D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC signature{sizeof(D3D12_DRAW_ARGUMENTS), 1, &argument};
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&draw)));
  argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
  signature.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&draw_indexed)));
  D3D12_QUERY_HEAP_DESC heap_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, queries};
  ComPtr<ID3D12QueryHeap> heap;
  CHECK(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  // the second recording gets the allocator's memory again, and has the draws without a geometry shader first, not last
  for (UINT recording = 0; recording < 2; recording++) {
    step("recording %u of ExecuteIndirect's draws", recording);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->SetGraphicsRootSignature(desc.pRootSignature);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetIndexBuffer(&view);
    for (bool geometry : {!recording, !!recording}) {
      list->SetPipelineState(pipelines[geometry].Get());
      for (UINT kind = 0; kind < Kinds; kind++) {
        list->IASetPrimitiveTopology(kind == Strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                                                   : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const UINT64 offsets[] = {offsetof(Upload, list), offsetof(Upload, indexed), offsetof(Upload, strip)};
        for (UINT call = 0; call < Calls; call++) {
          const UINT query = (geometry * Kinds + kind) * Calls + call;
          const bool counted = call == OneOfTwo || call == NoneOfTwo;
          list->BeginQuery(heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, query);
          list->ExecuteIndirect(kind == List ? draw.Get() : draw_indexed.Get(), call == One ? 1 : 2, upload.Get(),
                                offsets[kind], counted ? upload.Get() : nullptr,
                                counted ? offsetof(Upload, counts) + (call == NoneOfTwo) * sizeof(UINT) : 0);
          list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, query);
        }
      }
    }
    list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, queries, results.Get(), 0);
    CHECK(list->Close());
    for (UINT run = 0; run < 2; run++) {
      step("recording %u, execution %u: the counts of ExecuteIndirect's draws", recording, run);
      CHECK(forget(results.Get()));
      CHECK(execute(device, queue, list.Get()));
      const D3D12_QUERY_DATA_PIPELINE_STATISTICS *got;
      CHECK(results->Map(0, nullptr, (void **)&got));
      for (bool geometry : {false, true})
        for (UINT kind = 0; kind < Kinds; kind++)
          for (UINT call = 0; call < Calls; call++, got++) {
            const UINT64 input = call == NoneOfTwo ? 0
                                                   : primitives[kind][0] + (call == Two ? primitives[kind][1] : 0),
                         output = geometry ? 2 * input : 0, clipped = geometry ? output : input;
            const auto name = geometry ? "with a geometry shader" : "without a geometry shader";
            expect(got->IAPrimitives == input && got->CInvocations == clipped && got->CPrimitives == clipped,
                   "%s of %s, %s: IA primitives %llu, clipper invocations %llu, primitives %llu, want %llu, %llu, %llu",
                   calls[call], kinds[kind], name, got->IAPrimitives, got->CInvocations, got->CPrimitives, input,
                   clipped, clipped);
            expect(got->GSPrimitives == output && (!geometry || got->GSInvocations == input),
                   "%s of %s, %s: GS invocations %llu, primitives %llu, want %llu, %llu", calls[call], kinds[kind],
                   name, got->GSInvocations, got->GSPrimitives, geometry ? input : 0, output);
            // a cut is no vertex, and vertices an index names again need no second invocation (20.4.7)
            expect(kind == Strip || got->IAVertices == 3 * input, "%s of %s, %s: IA vertices %llu, want %llu",
                   calls[call], kinds[kind], name, got->IAVertices, 3 * input);
            expect(kind != List || got->VSInvocations == 3 * input, "%s of %s, %s: VS invocations %llu, want %llu",
                   calls[call], kinds[kind], name, got->VSInvocations, 3 * input);
          }
      results->Unmap(0, nullptr);
    }
  }
  return 0;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  step("%s: compile VS and PS", compiler.dxc ? "dxil" : "dxbc");
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (vs.empty() || ps.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  // one statistics query per case below; each counts whole quads of two triangles and six vertices
  enum { Burst, Overlap, Outer, Early, Late, Unqueried, Predicated, Split, Queries };
  const UINT burst = 1100, overlap_begin = 100, overlap_end = 600, vertices = 6, triangles = 2;
  D3D12_QUERY_HEAP_DESC stats_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, Queries};
  D3D12_QUERY_HEAP_DESC visibility_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  ComPtr<ID3D12QueryHeap> stats, visibility;
  CHECK(device->CreateQueryHeap(&stats_desc, IID_PPV_ARGS(&stats)));
  CHECK(device->CreateQueryHeap(&visibility_desc, IID_PPV_ARGS(&visibility)));
  const UINT64 stride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  auto results = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, Queries * stride, D3D12_RESOURCE_STATE_COPY_DEST);
  // the predicate: 64 bits, zero on the first execution and one on the second
  auto predicate = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(UINT64), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(results && predicate, "buffers could not be made"))
    return verdict();
  UINT64 *predicate_value;
  CHECK(predicate->Map(0, nullptr, (void **)&predicate_value));
  auto root = root_signature(device.Get(), {});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{root.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
  const UINT width = 8, height = 8;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, DXGI_FORMAT_R32_UINT,
                              {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
  D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
  list->SetGraphicsRootSignature(root.Get());
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  auto begin = [&](UINT q) { list->BeginQuery(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q); };
  auto end = [&](UINT q) { list->EndQuery(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q); };
  auto draw = [&](UINT n = 1) {
    for (UINT i = 0; i < n; i++)
      list->DrawInstanced(vertices, 1, 0, 0);
  };
  step("record a burst with an overlapping range, a draw outside every query and a split pass");
  begin(Burst);
  for (UINT i = 0; i < burst; i++) {
    if (i == overlap_begin)
      begin(Overlap);
    if (i == overlap_end)
      end(Overlap);
    draw();
  }
  end(Burst);
  begin(Outer);
  draw(2);
  begin(Early);
  draw(3);
  end(Early);
  draw(5); // inside Outer only: Early must not grow
  end(Outer);
  draw(7); // in no query: Late, begun afterwards, must not see it
  begin(Late);
  draw(11);
  end(Late);
  draw(13); // after Late ended, still the same pass: it adds nothing to Late
  begin(Unqueried);
  end(Unqueried); // an empty query counts zero while draws run on either side
  draw(17);
  begin(Predicated);
  list->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  draw(3);
  list->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
  draw(2);
  list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  draw(1);
  end(Predicated);
  begin(Split);
  draw(2);
  list->BeginQuery(visibility.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0);
  draw(3);
  list->EndQuery(visibility.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0);
  draw(4);
  end(Split);
  list->ResolveQueryData(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, Queries, results.Get(), 0);
  CHECK(list->Close());

  // draws each query must count on the first execution (predicate 0: EQUAL_ZERO skips, NOT_EQUAL_ZERO runs) and on the
  // second (predicate 1: the other way round); the same list is executed twice, so nothing may carry over
  const std::array<std::array<UINT64, Queries>, 2> draws{{
      {burst, overlap_end - overlap_begin, 2 + 3 + 5, 3, 11, 0, 2 + 1, 2 + 3 + 4},
      {burst, overlap_end - overlap_begin, 2 + 3 + 5, 3, 11, 0, 3 + 1, 2 + 3 + 4},
  }};
  for (UINT run = 0; run < 2; run++) {
    step("execution %u: the counts of every query", run);
    *predicate_value = run;
    CHECK(forget(results.Get()));
    CHECK(execute(device.Get(), queue.Get(), list.Get()));
    const unsigned char *bytes;
    CHECK(results->Map(0, nullptr, (void **)&bytes));
    for (UINT q = 0; q < Queries; q++) {
      D3D12_QUERY_DATA_PIPELINE_STATISTICS got;
      memcpy(&got, bytes + q * stride, sizeof(got));
      const UINT64 n = draws[run][q];
      expect(got.IAPrimitives == triangles * n && got.IAVertices == vertices * n && got.VSInvocations == vertices * n &&
                 got.CPrimitives == triangles * n,
             "run %u, query %u: IA primitives %llu, IA vertices %llu, VS %llu, clip primitives %llu, want %llu draws", run,
             q, got.IAPrimitives, got.IAVertices, got.VSInvocations, got.CPrimitives, n);
    }
    results->Unmap(0, nullptr);
  }
  if (int failed = indirect_draws(compiler, device.Get(), queue.Get(), desc, rtv, width, height))
    return failed;
  return verdict();
}
