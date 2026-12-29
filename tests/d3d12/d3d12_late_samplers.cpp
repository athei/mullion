// contract: a draw or dispatch reads the samplers that are in a volatile table when its list is executed, however it
// was recorded. "If the DESCRIPTORS_VOLATILE flag is set, the descriptors in a descriptor heap pointed to by a root
// descriptor table can be changed by the application any time except when the command list / bundles that bind the
// descriptor table have been submitted and are in flight" (Microsoft Learn, Root Signature Version 1.1, Flags for
// descriptors and data), and "Root Signature 1.0 ... descriptors ... are assumed to be volatile"; a directly indexed
// heap has no other rule. one list is recorded before the device has any sampler and runs four times, its two samplers
// written anew before each run: plain ones, then a border color Metal lacks (D3D11.3 7.18.9.1), then a minimum filter
// (D3D11.3 5.9.4.5.6) on two queues one after the other, then a plain filter again. the filter's footprint is the
// shared edge of a 2x1 {0, 1} texture, which averages to 0.5 and reduces to 0. each way to bind a pipeline is a case:
// direct, bundled and indirect draws and dispatches, strips, cuts, tessellation, stream output, a statistics query, and
// a pass with more targets than the pipeline. the first run needs no emulation, and makes no Metal pipeline
// (WMTDiagTakeCalls); the second makes those that emulate the border, so the list's pipelines were without it
#include "d3d12_test.hpp"
#include "../../src/winemetal/winemetal.h"
#include <algorithm>
#include <functional>

static const char hlsl[] = R"hlsl(
Texture2D<float> t : register(t0);
#ifndef HEAP
SamplerState border : register(s0);
SamplerState filtered : register(s1);
#endif
cbuffer C : register(b0) { uint unused; };
RWStructuredBuffer<float2> o : register(u0);
float2 read() {
#ifdef HEAP
  SamplerState border = SamplerDescriptorHeap[0], filtered = SamplerDescriptorHeap[1];
#endif
  return float2(t.SampleLevel(border, float2(-1, 0.5), 0), t.SampleLevel(filtered, float2(0.5, 0.5), 0));
}
struct Point { float4 p : SV_Position; };
Point vs(uint id : SV_VertexID) {
  Point v;
  v.p = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
  return v;
}
// a strip's first triangle is a point, its second covers the target
Point vs_second(uint id : SV_VertexID) { return vs(max(id, 1) - 1); }
[maxvertexcount(3)] void gs(triangle Point corner[3], inout TriangleStream<Point> stream) {
  for (uint i = 0; i < 3; i++)
    stream.Append(corner[i]);
}
struct Factors { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
Factors factors() { Factors f; f.edges[0] = f.edges[1] = f.edges[2] = f.inside = 1; return f; }
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("factors")] Point hs(InputPatch<Point, 3> patch, uint i : SV_OutputControlPointID) { return patch[i]; }
[domain("tri")] Point ds(Factors f, float3 at : SV_DomainLocation, const OutputPatch<Point, 3> patch) {
  Point v;
  v.p = at.x * patch[0].p + at.y * patch[1].p + at.z * patch[2].p;
  return v;
}
float2 ps() : SV_Target { return read(); }
struct Two { float2 a : SV_Target0; float2 b : SV_Target1; };
Two ps2() { Two two; two.a = two.b = read(); return two; }
[numthreads(1, 1, 1)] void cs() { o[0] = read(); }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  // what the samplers of an earlier run needed is not known (d3d12_archive_samplers)
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "0");
  auto vs = compiler.compile(hlsl, "vs", "vs"), second = compiler.compile(hlsl, "vs_second", "vs"),
       gs = compiler.compile(hlsl, "gs", "gs"), hs = compiler.compile(hlsl, "hs", "hs"),
       ds = compiler.compile(hlsl, "ds", "ds"), ps = compiler.compile(hlsl, "ps", "ps"),
       ps2 = compiler.compile(hlsl, "ps2", "ps"), cs = compiler.compile(hlsl, "cs", "cs");
  // directly indexed sampler heaps are DXIL only
  auto heap_ps = compiler.dxc ? compiler.compile(hlsl, "ps", "ps_6_6", {"HEAP=1"}) : std::string();
  for (auto code : {&vs, &second, &gs, &hs, &ds, &ps, &ps2, &cs, compiler.dxc ? &heap_ps : &cs})
    if (!expect(!code->empty(), "HLSL did not compile"))
      return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  enum { Views, Samplers, Constant, Out };
  // version 1.0: both tables are volatile
  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2}};
  D3D12_ROOT_PARAMETER params[4] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}
  };
  params[Views].DescriptorTable = {1, &ranges[0]};
  params[Samplers].DescriptorTable = {1, &ranges[1]};
  params[Constant].Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {4, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  ComPtr<ID3D12RootSignature> heap_rs;
  if (compiler.dxc) {
    D3D12_DESCRIPTOR_RANGE1 view{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1};
    D3D12_ROOT_PARAMETER1 table{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
    table.DescriptorTable = {1, &view};
    heap_rs =
        root_signature1(device.Get(), {1, &table, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED});
  }
  if (!expect(rs && (heap_rs || !compiler.dxc), "root signatures were not created"))
    return verdict();

  const DXGI_FORMAT format = DXGI_FORMAT_R32G32_FLOAT;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC plain{};
  plain.pRootSignature = rs.Get();
  plain.VS = bytecode(vs);
  plain.PS = bytecode(ps);
  for (auto &target : plain.BlendState.RenderTarget)
    target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  plain.SampleMask = ~0u;
  plain.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  plain.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  plain.NumRenderTargets = 1;
  plain.RTVFormats[0] = format;
  plain.SampleDesc = {1, 0};
  std::vector<ComPtr<ID3D12PipelineState>> pipelines;
  auto pipeline = [&](auto change) {
    auto desc = plain;
    change(desc);
    pipelines.emplace_back();
    expect(
        SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines.back()))),
        "pipeline %zu was not created", pipelines.size()
    );
    return pipelines.back().Get();
  };
  using Desc = D3D12_GRAPHICS_PIPELINE_STATE_DESC;
  auto drawn = pipeline([](Desc &) {});
  auto two = pipeline([&](Desc &desc) {
    desc.PS = bytecode(ps2);
    desc.NumRenderTargets = 2;
    desc.RTVFormats[1] = format;
  });
  auto geometry = pipeline([&](Desc &desc) { desc.GS = bytecode(gs); });
  auto geometry_strip = pipeline([&](Desc &desc) {
    desc.VS = bytecode(second);
    desc.GS = bytecode(gs);
  });
  auto cut = pipeline([](Desc &desc) { desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF; });
  auto tessellated = pipeline([&](Desc &desc) {
    desc.HS = bytecode(hs);
    desc.DS = bytecode(ds);
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  });
  D3D12_SO_DECLARATION_ENTRY output{0, "SV_Position", 0, 0, 4, 0};
  UINT output_stride = 4 * sizeof(float);
  auto streamed = pipeline([&](Desc &desc) {
    desc.GS = bytecode(gs);
    desc.StreamOutput = {&output, 1, &output_stride, 1, 0};
  });
  auto heaped = compiler.dxc ? pipeline([&](Desc &desc) {
    desc.pRootSignature = heap_rs.Get();
    desc.PS = bytecode(heap_ps);
  })
                             : nullptr;
  ComPtr<ID3D12PipelineState> dispatched;
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{rs.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&dispatched)));

  // commands: a draw, a constant and a draw, a dispatch
  D3D12_INDIRECT_ARGUMENT_DESC arguments[3] = {{D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT}};
  arguments[0].Constant = {Constant, 0, 1};
  arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  arguments[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  ComPtr<ID3D12CommandSignature> draws, constant_draws, dispatches;
  D3D12_COMMAND_SIGNATURE_DESC signature{sizeof(D3D12_DRAW_ARGUMENTS), 1, &arguments[1]};
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&draws)));
  signature = {sizeof(UINT) + sizeof(D3D12_DRAW_ARGUMENTS), 2, arguments};
  CHECK(device->CreateCommandSignature(&signature, rs.Get(), IID_PPV_ARGS(&constant_draws)));
  signature = {sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &arguments[2]};
  CHECK(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&dispatches)));

  constexpr UINT kCases = 16;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      2,
      1,
      1,
      1,
      DXGI_FORMAT_R32_FLOAT,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_NONE
  },
      target_desc{
          D3D12_RESOURCE_DIMENSION_TEXTURE2D,     0, kCases, 1, 2, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
      };
  ComPtr<ID3D12Resource> texture, target;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)
  ));
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  ComPtr<ID3D12DescriptorHeap> views, samplers, rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  },
      samplers_desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&samplers_desc, IID_PPV_ARGS(&samplers)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  device->CreateShaderResourceView(texture.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
  D3D12_CPU_DESCRIPTOR_HANDLE rtv[2];
  for (UINT i = 0; i < 2; i++) {
    rtv[i] = rtvs->GetCPUDescriptorHandleForHeapStart();
    rtv[i].ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_RENDER_TARGET_VIEW_DESC slice{format, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
    slice.Texture2DArray = {0, i, 1};
    device->CreateRenderTargetView(target.Get(), &slice, rtv[i]);
  }

  // the texels, the indirect arguments, a strip's indices
  struct Upload {
    float texels[2] = {0, 1};
    char pitch[D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 2 * sizeof(float)];
    D3D12_DRAW_ARGUMENTS draw{3, 1, 0, 0};
    UINT constant = 0;
    D3D12_DRAW_ARGUMENTS constant_draw{3, 1, 0, 0};
    D3D12_DISPATCH_ARGUMENTS dispatch{1, 1, 1};
    UINT one = 1;
    UINT16 strip[3] = {0, 1, 2};
  };
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(Upload), D3D12_RESOURCE_STATE_GENERIC_READ);
  // the filled size of the streamed vertices, then the vertices; the dispatches' results, 256 bytes apart
  auto stream = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_STATE_STREAM_OUT);
  constexpr UINT kStride = 256;
  auto out = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, kCases * kStride, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT row;
  UINT64 row_bytes;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &row, nullptr, nullptr, &row_bytes);
  const UINT64 out_at = row.Footprint.RowPitch;
  auto readback =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, out_at + kCases * kStride, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && stream && out && readback, "buffers were not created"))
    return verdict();
  Upload *mapped;
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  *mapped = Upload{};
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12CommandQueue> queues[2];
  ComPtr<ID3D12CommandAllocator> allocator, bundle_allocator;
  ComPtr<ID3D12GraphicsCommandList> list, bundle;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  for (auto &queue : queues)
    CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundle_allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
      to{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  from.PlacedFootprint = {0, {DXGI_FORMAT_R32_FLOAT, 2, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  // the cases draw only strips with these two. a list waits here for what a compile thread makes for lists, which the
  // first run would count otherwise. no sampler is written yet, and the scissor is empty: no pixel reads one
  ID3D12DescriptorHeap *setup_heaps[] = {views.Get(), samplers.Get()};
  list->SetDescriptorHeaps(2, setup_heaps);
  list->SetGraphicsRootSignature(rs.Get());
  list->SetGraphicsRootDescriptorTable(Views, views->GetGPUDescriptorHandleForHeapStart());
  list->SetGraphicsRootDescriptorTable(Samplers, samplers->GetGPUDescriptorHandleForHeapStart());
  D3D12_VIEWPORT whole{0, 0, kCases, 1, 0, 1};
  D3D12_RECT nothing{};
  list->RSSetViewports(1, &whole);
  list->RSSetScissorRects(1, &nothing);
  list->OMSetRenderTargets(1, rtv, FALSE, nullptr);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  for (auto strips : {geometry_strip, cut}) {
    list->SetPipelineState(strips);
    list->DrawInstanced(3, 1, 0, 0);
  }
  CHECK(submit(device.Get(), queues[0].Get(), list.Get()));

  ComPtr<ID3D12QueryHeap> statistics;
  D3D12_QUERY_HEAP_DESC statistics_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
  CHECK(device->CreateQueryHeap(&statistics_desc, IID_PPV_ARGS(&statistics)));

  CHECK(
      device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle_allocator.Get(), drawn, IID_PPV_ARGS(&bundle))
  );
  bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  bundle->DrawInstanced(3, 1, 0, 0);
  CHECK(bundle->Close());

  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  auto l = list.Get();
  auto draw = [&](ID3D12PipelineState *with, D3D_PRIMITIVE_TOPOLOGY topology, UINT vertices = 3) {
    l->SetPipelineState(with);
    l->IASetPrimitiveTopology(topology);
    l->DrawInstanced(vertices, 1, 0, 0);
  };
  const auto kList = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, kStrip = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
  auto indirect = [&](ID3D12CommandSignature *commands, size_t at, bool counted) {
    l->IASetPrimitiveTopology(kList);
    l->ExecuteIndirect(
        commands, 1, upload.Get(), at, counted ? upload.Get() : nullptr, counted ? offsetof(Upload, one) : 0
    );
  };
  auto strip = [&] {
    D3D12_INDEX_BUFFER_VIEW view{
        upload->GetGPUVirtualAddress() + offsetof(Upload, strip), sizeof(Upload::strip), DXGI_FORMAT_R16_UINT
    };
    l->IASetIndexBuffer(&view);
    l->SetPipelineState(cut);
    l->IASetPrimitiveTopology(kStrip);
    l->DrawIndexedInstanced(3, 1, 0, 0, 0);
  };
  // draws go to the texel of their case
  UINT current = 0;
  auto place = [&](UINT texel) {
    D3D12_VIEWPORT viewport{float(texel), 0, 1, 1, 0, 1};
    D3D12_RECT scissor{LONG(texel), 0, LONG(texel + 1), 1};
    l->RSSetViewports(1, &viewport);
    l->RSSetScissorRects(1, &scissor);
  };
  struct Case {
    const char *name;
    bool compute;
    std::function<void()> record;
  };
  std::vector<Case> cases = {
      {"a draw", false, [&] { draw(drawn, kList); }},
      {"a bundle's draw", false, [&] { l->ExecuteBundle(bundle.Get()); }},
      {"an indirect draw", false,
       [&] {
         l->SetPipelineState(drawn);
         indirect(draws.Get(), offsetof(Upload, draw), false);
       }},
      {"a counted indirect draw", false,
       [&] {
         l->SetPipelineState(drawn);
         indirect(draws.Get(), offsetof(Upload, draw), true);
       }},
      {"an indirect draw with a constant", false,
       [&] {
         l->SetPipelineState(drawn);
         indirect(constant_draws.Get(), offsetof(Upload, constant), false);
       }},
      {"a geometry shader's list", false, [&] { draw(geometry, kList); }},
      {"a geometry shader's strip", false, [&] { draw(geometry_strip, kStrip, 4); }},
      {"a tessellated draw", false, [&] { draw(tessellated, D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST); }},
      {"an indexed strip with cuts", false, strip},
      {"a strip in a statistics query", false,
       [&] {
         l->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
         strip();
         l->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
       }},
      {"a draw with stream output", false,
       [&] {
         auto at = stream->GetGPUVirtualAddress();
         D3D12_STREAM_OUTPUT_BUFFER_VIEW view{at + 256, 2048, at};
         l->SOSetTargets(0, 1, &view);
         draw(streamed, kList);
         l->SOSetTargets(0, 1, nullptr);
       }},
      {"a draw in a pass of two targets", false,
       [&] {
         // the pass begins with a draw to the last texel, which no case has
         l->OMSetRenderTargets(2, rtv, FALSE, nullptr);
         place(kCases - 1);
         draw(two, kList);
         place(current);
         draw(drawn, kList);
       }},
      {"a dispatch", true, [&] { l->Dispatch(1, 1, 1); }},
      {"an indirect dispatch", true, [&] { indirect(dispatches.Get(), offsetof(Upload, dispatch), false); }},
  };
  if (compiler.dxc)
    cases.push_back({"a draw with a directly indexed heap", false, [&] {
                       l->SetGraphicsRootSignature(heap_rs.Get());
                       l->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
                       draw(heaped, kList);
                     }});
  if (!expect(cases.size() < kCases, "more cases than texels"))
    return verdict();

  ID3D12DescriptorHeap *heaps[] = {views.Get(), samplers.Get()};
  l->SetDescriptorHeaps(2, heaps);
  l->SetComputeRootSignature(rs.Get());
  l->SetComputeRootDescriptorTable(Views, views->GetGPUDescriptorHandleForHeapStart());
  l->SetComputeRootDescriptorTable(Samplers, samplers->GetGPUDescriptorHandleForHeapStart());
  // what a draw that is left out reads
  const float seed[4] = {-1, -1};
  l->ClearRenderTargetView(rtv[0], seed, 0, nullptr);
  for (UINT i = 0; i < cases.size(); i++) {
    step("record %s", cases[i].name);
    if (cases[i].compute) {
      l->SetPipelineState(dispatched.Get());
      l->SetComputeRootUnorderedAccessView(Out, out->GetGPUVirtualAddress() + i * kStride);
    } else {
      l->SetPipelineState(drawn);
      l->SetGraphicsRootSignature(rs.Get());
      l->SetGraphicsRootDescriptorTable(Views, views->GetGPUDescriptorHandleForHeapStart());
      l->SetGraphicsRootDescriptorTable(Samplers, samplers->GetGPUDescriptorHandleForHeapStart());
      place(i);
      l->OMSetRenderTargets(1, rtv, FALSE, nullptr);
    }
    current = i;
    cases[i].record();
  }
  transition(l, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(l, out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
      src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  dst.PlacedFootprint = row;
  l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  l->CopyBufferRegion(readback.Get(), out_at, out.Get(), 0, kCases * kStride);
  transition(l, target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  transition(l, out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  CHECK(l->Close());

  auto winemetal = GetModuleHandleA("mullionmetal.dll");
  ((decltype(&WMTDiagTimeCalls))GetProcAddress(winemetal, "WMTDiagTimeCalls"))();
  auto totals = (decltype(&WMTDiagTakeCalls))GetProcAddress(winemetal, "WMTDiagTakeCalls");
  // the Metal pipelines made since the last count
  auto made = [&] {
    static WMTDiagCall calls[WMTUnixCallCount];
    totals(calls, WMTUnixCallCount);
    uint64_t count = 0;
    for (auto &[number, ticks, name] : calls)
      if (name &&
          (!strcmp(name, "MTLDevice_newRenderPipelineState") || !strcmp(name, "MTLDevice_newMeshRenderPipelineState") ||
           !strcmp(name, "MTLDevice_newComputePipelineState")))
        count += number;
    return count;
  };

  const float color[4] = {0.25f, 0.5f, 0.75f, 0.125f};
  struct Run {
    const char *name;
    bool colored;
    D3D12_FILTER filter;
    float filtered;
    UINT queues;
  };
  const Run runs[] = {
      {"plain samplers", false, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 0.5f, 1},
      {"a border color", true, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 0.5f, 1},
      {"a minimum filter, on two queues", true, D3D12_FILTER_MINIMUM_MIN_MAG_LINEAR_MIP_POINT, 0, 2},
      {"a plain filter again", true, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 0.5f, 1},
  };
  ComPtr<ID3D12Fence> fence;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  UINT64 value = 0;
  made();
  for (auto &run : runs) {
    step("run the list with %s", run.name);
    D3D12_SAMPLER_DESC desc{
        D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER
    };
    if (run.colored)
      std::copy_n(color, 4, desc.BorderColor);
    desc.MaxLOD = D3D12_FLOAT32_MAX;
    auto slot = samplers->GetCPUDescriptorHandleForHeapStart();
    device->CreateSampler(&desc, slot);
    desc.Filter = run.filter;
    desc.AddressU = desc.AddressV = desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    slot.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    device->CreateSampler(&desc, slot);
    CHECK(forget(readback.Get()));
    ID3D12CommandList *lists[] = {l};
    for (UINT q = 0; q < run.queues; q++) {
      if (value)
        CHECK(queues[q]->Wait(fence.Get(), value));
      queues[q]->ExecuteCommandLists(1, lists);
      CHECK(queues[q]->Signal(fence.Get(), ++value));
    }
    CHECK(fence->SetEventOnCompletion(value, nullptr));
    CHECK(device->GetDeviceRemovedReason());
    auto count = made();
    if (&run == &runs[0])
      expect(!count, "%llu Metal pipelines made for plain samplers", (unsigned long long)count);
    else if (&run == &runs[1])
      expect(count, "no Metal pipeline made for the border color: the list's had what no sampler needed");
    char *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    for (UINT i = 0; i < cases.size(); i++) {
      auto read = (const float *)(cases[i].compute ? got + out_at + i * kStride : got + i * 2 * sizeof(float));
      float border = run.colored ? color[0] : 0;
      expect(
          read[0] == border && read[1] == run.filtered, "%s with %s: border %g, filtered %g, want %g and %g",
          cases[i].name, run.name, read[0], read[1], border, run.filtered
      );
    }
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
