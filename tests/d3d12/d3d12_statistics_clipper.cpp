// contract: CInvocations and CPrimitives count the primitives that reach the clipper. "If the pixel shader is NULL and
// DepthEnable and StencilEnable are both FALSE, rasterization is disabled and rasterizer-related counters, CInvocations
// and CPrimitives, will not update" (D3D11.3 16.9.1, and 15.2). the pipeline's description decides, whatever views are
// bound: "It is permissible for a pixel shader to have no declared outputs - this case is not treated as a NULL pixel
// shader" (16.9.1). stream output to D3D12_SO_NO_RASTERIZED_STREAM rasterizes nothing either: "GSPrimitives would
// naturally deviate from CInvocations, since CInvocations would not increment" (20.4.7). every triangle lies within
// the clip volume, so the clipper makes one of each. culling comes after it (the pipeline of figure 15.1): a culled
// triangle counts. source: https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
// each pipeline draws lists, strips with cuts, ExecuteIndirect's of both, and draws a predicate lets run or skips,
// in one render pass, each draw in a query of its own and all of them in one query as well
#include "d3d12_test.hpp"
#include <vector>

static const char hlsl[] = R"hlsl(
// the target's corners, in the order of a strip. no table of them: Metal's shader validation loses a shader's constants
// where its pipeline draws indirectly (docs/TESTING.md 6.1)
struct Vertex { float4 position : SV_Position; };
Vertex vs(uint id : SV_VertexID) {
  Vertex v; v.position = float4(id & 1 ? 1 : -1, id & 2 ? -1 : 1, 0.5, 1); return v;
}
// each triangle twice
[maxvertexcount(6)] void gs(triangle Vertex input[3], inout TriangleStream<Vertex> output) {
  for (uint copy = 0; copy < 2; copy++) {
    for (uint i = 0; i < 3; i++) output.Append(input[i]);
    output.RestartStrip();
  }
}
uint ps() : SV_Target { return 1; }
void ps_nothing() {}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  step("%s: compile", compiler.dxc ? "dxil" : "dxbc");
  auto vs = compiler.compile(hlsl, "vs", "vs"), gs = compiler.compile(hlsl, "gs", "gs");
  auto ps = compiler.compile(hlsl, "ps", "ps"), ps_nothing = compiler.compile(hlsl, "ps_nothing", "ps");
  if (vs.empty() || gs.empty() || ps.empty() || ps_nothing.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  static const struct {
    const char *name;
    const std::string *pixel;
    bool depth, stencil, stream_output, cull, clips;
  } pipelines[] = {
      {"a pixel shader", &ps, false, false, false, false, true},
      {"neither a pixel shader nor a depth test", nullptr, false, false, false, false, false},
      {"a depth test alone", nullptr, true, false, false, false, true},
      {"a stencil test alone", nullptr, false, true, false, false, true},
      {"a pixel shader without outputs", &ps_nothing, false, false, false, false, true},
      {"a pixel shader and every triangle culled", &ps, false, false, false, true, true},
      {"a depth test, and stream output to no rasterized stream", nullptr, true, false, true, false, false},
  };
  enum { List, Strip, IndirectLists, IndirectStrips, PredicateRuns, PredicateSkips, Draws };
  const char *draws[] = {
      "a list",
      "a strip with cuts",
      "ExecuteIndirect of a list",
      "ExecuteIndirect of a strip",
      "a predicate that lets it run",
      "a predicate that skips it"
  };
  // a strip of two triangles, a cut, and another
  static constexpr UINT16 indices[] = {0, 1, 2, 3, 0xffff, 0, 1, 2, 3};
  const UINT strip_primitives = 4, list_vertices = 6, list_primitives = 2, instances = 3;
  const UINT64 primitives[Draws] = {list_primitives * instances, strip_primitives * instances,
                                    list_primitives * instances, strip_primitives * instances,
                                    list_primitives * instances, 0};
  UINT64 all = 0;
  for (auto n : primitives)
    all += n;

  auto root = root_signature(device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1}, dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  const UINT size = 8;
  const DXGI_FORMAT depth_format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                              0,
                              size,
                              size,
                              1,
                              1,
                              DXGI_FORMAT_R32_UINT,
                              {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> color, depth;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&color)
  ));
  texture.Format = depth_format;
  texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&depth)
  ));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(color.Get(), nullptr, rtv);
  device->CreateDepthStencilView(depth.Get(), nullptr, dsv);

  // the arguments of both signatures, then the predicate: 64 bits that are not zero
  struct Upload {
    D3D12_DRAW_ARGUMENTS list;
    D3D12_DRAW_INDEXED_ARGUMENTS strip;
    UINT64 predicate;
    UINT16 indices[std::size(indices)];
  };
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(Upload), D3D12_RESOURCE_STATE_GENERIC_READ);
  Upload *in;
  CHECK(upload->Map(0, nullptr, (void **)&in));
  in->list = {list_vertices, instances, 0, 0};
  in->strip = {UINT(std::size(indices)), instances, 0, 0, 0};
  in->predicate = 1;
  memcpy(in->indices, indices, sizeof(indices));
  const auto address = upload->GetGPUVirtualAddress();
  D3D12_INDEX_BUFFER_VIEW index_view{address + offsetof(Upload, indices), sizeof(indices), DXGI_FORMAT_R16_UINT};
  ComPtr<ID3D12CommandSignature> list_signature, strip_signature;
  D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC signature{sizeof(D3D12_DRAW_ARGUMENTS), 1, &argument};
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&list_signature)));
  argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
  signature.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&strip_signature)));

  // a query of each draw of each pipeline, with and without the geometry shader, then one of a pipeline's draws
  const UINT per_pipeline = Draws + 1, queries = UINT(2 * std::size(pipelines)) * per_pipeline;
  D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, queries};
  ComPtr<ID3D12QueryHeap> statistics;
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&statistics)));
  auto results = buffer(
      device.Get(), D3D12_HEAP_TYPE_READBACK, queries * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
      D3D12_RESOURCE_STATE_COPY_DEST
  );
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  list->SetGraphicsRootSignature(root.Get());
  list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
  D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
  D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->IASetIndexBuffer(&index_view);
  std::vector<ComPtr<ID3D12PipelineState>> kept;
  const D3D12_SO_DECLARATION_ENTRY entry{0, "SV_Position", 0, 0, 4, 0};
  const UINT stride = 4 * sizeof(float);
  UINT query = 0;
  for (bool geometry : {false, true})
    for (auto &p : pipelines) {
      step("record %s%s", p.name, geometry ? ", geometry shader" : "");
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{root.Get(), bytecode(vs)};
      if (p.pixel)
        desc.PS = bytecode(*p.pixel);
      if (geometry)
        desc.GS = bytecode(gs);
      if (p.stream_output)
        desc.StreamOutput = {&entry, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
      desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      desc.SampleMask = ~0u;
      // every triangle is clockwise, a strip's second one too (8.13), and so faces the front
      desc.RasterizerState = {D3D12_FILL_MODE_SOLID, p.cull ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_NONE};
      desc.RasterizerState.DepthClipEnable = TRUE;
      const D3D12_DEPTH_STENCILOP_DESC keep{
          D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS
      };
      desc.DepthStencilState = {
          p.depth, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_ALWAYS, p.stencil, 0xff, 0xff, keep, keep
      };
      desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      desc.NumRenderTargets = 1;
      desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
      desc.DSVFormat = depth_format;
      desc.SampleDesc = {1, 0};
      ComPtr<ID3D12PipelineState> pso;
      CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
      kept.push_back(pso);
      list->SetPipelineState(pso.Get());
      const UINT whole = query + Draws;
      list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, whole);
      for (UINT draw = 0; draw < Draws; draw++, query++) {
        list->IASetPrimitiveTopology(
            draw == Strip || draw == IndirectStrips ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                                                    : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
        );
        list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, query);
        if (draw >= PredicateRuns)
          list->SetPredication(
              upload.Get(), offsetof(Upload, predicate),
              draw == PredicateRuns ? D3D12_PREDICATION_OP_EQUAL_ZERO : D3D12_PREDICATION_OP_NOT_EQUAL_ZERO
          );
        switch (draw) {
        case Strip:
          list->DrawIndexedInstanced(std::size(indices), instances, 0, 0, 0);
          break;
        case IndirectLists:
          list->ExecuteIndirect(list_signature.Get(), 1, upload.Get(), offsetof(Upload, list), nullptr, 0);
          break;
        case IndirectStrips:
          list->ExecuteIndirect(strip_signature.Get(), 1, upload.Get(), offsetof(Upload, strip), nullptr, 0);
          break;
        default:
          list->DrawInstanced(list_vertices, instances, 0, 0);
        }
        list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, query);
      }
      list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, query++);
    }
  list->ResolveQueryData(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, queries, results.Get(), 0);
  CHECK(forget(results.Get()));
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  const D3D12_QUERY_DATA_PIPELINE_STATISTICS *got;
  CHECK(results->Map(0, nullptr, (void **)&got));
  for (bool geometry : {false, true})
    for (auto &p : pipelines) {
      step("%s%s", p.name, geometry ? ", geometry shader" : "");
      for (UINT draw = 0; draw <= Draws; draw++, got++) {
        const UINT64 input = draw == Draws ? all : primitives[draw];
        const UINT64 clipped = p.clips ? input * (geometry ? 2 : 1) : 0;
        expect(
            got->IAPrimitives == input && got->CInvocations == clipped && got->CPrimitives == clipped,
            "%s: IA primitives %llu, clipper invocations %llu, primitives %llu, want %llu, %llu, %llu",
            draw == Draws ? "all draws" : draws[draw], got->IAPrimitives, got->CInvocations, got->CPrimitives, input,
            clipped, clipped
        );
      }
    }
  return verdict();
}
