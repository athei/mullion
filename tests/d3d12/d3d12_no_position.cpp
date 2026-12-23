// contract: a pipeline without a pixel shader, whose depth and stencil tests are off, rasterizes nothing
// ("Rasterization is disabled when the following are all true: Pixel Shader is set to NULL, DepthEnable is set to
// FALSE, StencilEnable is set to FALSE", D3D11.3 15.2), so the last stage before the rasterizer needs no SV_Position,
// and may output nothing at all. its draws still run their shaders: a vertex shader without outputs, drawn as triangles
// and as triangles with adjacency, one with an output of another kind, one with a clip distance alone, one whose output
// is streamed out with its stream rasterized, and a geometry, a domain and a mesh shader without a position each write
// a buffer. each is drawn with a render target and a depth buffer bound and with none, by a pipeline that names their
// formats and by one that names none, alone and in a pipeline statistics query, whose VSInvocations are the vertices
// ("valid VSInvocations only 12" for a list of four triangles, 20.4.7). an ordinary draw follows each in its list, and
// writes its half of the target or, without one, every pixel of its viewport.
// not checked:
// - CInvocations and CPrimitives, which stay as they are without a rasterizer (16.9.1): the library counts the
//   primitives of every draw there, one with a position too;
// - such a pipeline with a pixel shader or a depth or stencil test, which is undefined ("doesn't include a position and
//   rasterization is enabled, behavior is undefined, just as with any shader that feeds the rasterizer without a
//   position", 13.5);
// - whether the vertices only next to a triangle with adjacency are run.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
#include "d3d12_test.hpp"
#include <algorithm>
#include <functional>
#include <utility>
#include <vector>

static const char hlsl[] = R"hlsl(
RWStructuredBuffer<uint> ran : register(u0);
struct Value { uint value : VALUE; };
void vs_nothing(uint id : SV_VertexID) { ran[id] = 1000 + id; }
Value vs_value(uint id : SV_VertexID) {
  ran[id] = 1000 + id;
  Value o;
  o.value = 3 * id;
  return o;
}
float vs_clip(uint id : SV_VertexID) : SV_ClipDistance {
  ran[id] = 1000 + id;
  return 1;
}
[maxvertexcount(1)]
void gs_value(triangle Value v[3], uint id : SV_PrimitiveID, inout PointStream<Value> s) {
  ran[16 + id] = 2000 + v[1].value;
  s.Append(v[2]);
}
struct Factors { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
Factors factors() {
  Factors f;
  f.edges[0] = f.edges[1] = f.edges[2] = f.edges[3] = f.inside[0] = f.inside[1] = 1;
  return f;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("factors")] Value hs(InputPatch<Value, 4> patch, uint i : SV_OutputControlPointID) {
  Value o;
  o.value = patch[i].value + 1;
  return o;
}
[domain("quad")] void ds_nothing(Factors f, float2 uv : SV_DomainLocation, const OutputPatch<Value, 4> patch) {
  ran[16 + uint(uv.x + 2 * uv.y + 0.5)] = 3000 + patch[1].value;
}
float4 vs_cover(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
uint ps_target() : SV_Target { return 7; }
void ps_buffer(float4 at : SV_Position) { ran[uint(at.y) * 8 + uint(at.x)] = 5000; }
)hlsl";

static const char mesh_hlsl[] = R"hlsl(
RWStructuredBuffer<uint> ran : register(u0);
struct Value { uint value : VALUE; };
[numthreads(1, 1, 1)] [outputtopology("triangle")]
void ms_value(uint3 group : SV_GroupID, out vertices Value v[3], out indices uint3 t[1]) {
  SetMeshOutputCounts(3, 1);
  v[0].value = v[1].value = v[2].value = group.x;
  t[0] = uint3(0, 1, 2);
  ran[group.x] = 4000 + group.x;
}
)hlsl";

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T> struct alignas(void *) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T data{};
};

// the words a draw's shaders write, and what they hold before
static constexpr UINT words = 64, before = 0x55555555, cleared = 3000, side = 8;
static constexpr auto color_format = DXGI_FORMAT_R32_UINT, depth_format = DXGI_FORMAT_D32_FLOAT;

struct Kind {
  const char *name;
  ComPtr<ID3D12PipelineState> pipelines[2]; // without formats and with them
  D3D12_PRIMITIVE_TOPOLOGY topology;
  UINT count;                               // vertices, or a mesh shader's groups
  std::vector<std::pair<UINT, UINT>> wants; // a word and its value
  bool streams = false, mesh = false, counted = false;
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  step("compile");
  std::string vs_nothing = compiler.compile(hlsl, "vs_nothing", "vs"),
              vs_value = compiler.compile(hlsl, "vs_value", "vs"), vs_clip = compiler.compile(hlsl, "vs_clip", "vs"),
              gs_value = compiler.compile(hlsl, "gs_value", "gs"), hs = compiler.compile(hlsl, "hs", "hs"),
              ds_nothing = compiler.compile(hlsl, "ds_nothing", "ds"),
              vs_cover = compiler.compile(hlsl, "vs_cover", "vs"),
              ps_target = compiler.compile(hlsl, "ps_target", "ps"),
              ps_buffer = compiler.compile(hlsl, "ps_buffer", "ps");
  for (auto code : {&vs_nothing, &vs_value, &vs_clip, &gs_value, &hs, &ds_nothing, &vs_cover, &ps_target, &ps_buffer})
    if (!expect(!code->empty(), "HLSL did not compile"))
      return verdict();
  ComPtr<ID3D12Device2> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER uav{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto root = root_signature(device.Get(), {1, &uav, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  if (!expect(!!root, "root signature"))
    return verdict();

  D3D12_GRAPHICS_PIPELINE_STATE_DESC base{root.Get()};
  base.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  base.SampleMask = ~0u;
  base.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  base.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  base.SampleDesc = {1, 0};
  auto name_formats = [](auto &desc) {
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = color_format;
    desc.DSVFormat = depth_format;
  };
  auto pipeline = [&](const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc) {
    ComPtr<ID3D12PipelineState> made;
    HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made));
    expect(SUCCEEDED(hr), "the pipeline is not made: %08lx", hr);
    return made;
  };
  std::vector<Kind> kinds;
  auto add = [&](Kind kind, const std::function<void(D3D12_GRAPHICS_PIPELINE_STATE_DESC &)> &describe) {
    step("%s: pipelines", kind.name);
    for (bool formats : {false, true}) {
      auto desc = base;
      describe(desc);
      if (formats)
        name_formats(desc);
      kind.pipelines[formats] = pipeline(desc);
    }
    kinds.push_back(std::move(kind));
  };
  auto vertices = [](UINT count, UINT step = 1) {
    std::vector<std::pair<UINT, UINT>> wants;
    for (UINT i = 0; i < count; i += step)
      wants.push_back({i, 1000 + i});
    return wants;
  };
  auto with = [](std::vector<std::pair<UINT, UINT>> wants, std::vector<std::pair<UINT, UINT>> more) {
    wants.insert(wants.end(), more.begin(), more.end());
    return wants;
  };
  const auto triangles = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  add({"a vertex shader without outputs", {}, triangles, 9, vertices(9), false, false, true},
      [&](auto &desc) { desc.VS = bytecode(vs_nothing); });
  add({"a vertex shader without outputs, with adjacency",
       {},
       D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ,
       12,
       vertices(12, 2)},
      [&](auto &desc) { desc.VS = bytecode(vs_nothing); });
  add({"a vertex shader without a position", {}, triangles, 9, vertices(9), false, false, true},
      [&](auto &desc) { desc.VS = bytecode(vs_value); });
  add({"a vertex shader with a clip distance and no position", {}, triangles, 9, vertices(9), false, false, true},
      [&](auto &desc) { desc.VS = bytecode(vs_clip); });
  const D3D12_SO_DECLARATION_ENTRY entry{0, "VALUE", 0, 0, 1, 0};
  const UINT stride = sizeof(UINT);
  add({"a vertex shader without a position, streamed out", {}, triangles, 9, vertices(9), true}, [&](auto &desc) {
    desc.VS = bytecode(vs_value);
    desc.StreamOutput = {&entry, 1, &stride, 1, 0};
  });
  add({"a geometry shader without a position",
       {},
       triangles,
       9,
       with(vertices(9), {{16, 2003}, {17, 2012}, {18, 2021}})},
      [&](auto &desc) {
        desc.VS = bytecode(vs_value);
        desc.GS = bytecode(gs_value);
      });
  add({"a domain shader without outputs",
       {},
       D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST,
       4,
       with(vertices(4), {{16, 3004}, {17, 3004}, {18, 3004}, {19, 3004}})},
      [&](auto &desc) {
        desc.VS = bytecode(vs_value);
        desc.HS = bytecode(hs);
        desc.DS = bytecode(ds_nothing);
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
      });
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7));
  std::string ms_value;
  if (compiler.dxc && options7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
    Kind kind{"a mesh shader without a position", {}, triangles, 3, {{0, 4000}, {1, 4001}, {2, 4002}}, false, true};
    step("%s: pipelines", kind.name);
    ms_value = compiler.compile(mesh_hlsl, "ms_value", "ms_6_5");
    if (!expect(!ms_value.empty(), "HLSL did not compile"))
      return verdict();
    for (bool formats : {false, true}) {
      struct {
        Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> root;
        Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
        Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
        // the default turns the depth test on
        Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
        Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> colors;
        Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depth_stencil;
      } stream;
      stream.root.data = root.Get();
      stream.ms.data = bytecode(ms_value);
      stream.raster.data = base.RasterizerState;
      if (formats)
        stream.colors.data = {{color_format}, 1}, stream.depth_stencil.data = depth_format;
      const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
      HRESULT hr = device->CreatePipelineState(&desc, IID_PPV_ARGS(&kind.pipelines[formats]));
      expect(SUCCEEDED(hr), "the pipeline is not made: %08lx", hr);
    }
    kinds.push_back(std::move(kind));
  }
  step("the ordinary pipelines");
  auto desc = base;
  desc.VS = bytecode(vs_cover);
  desc.PS = bytecode(ps_buffer);
  auto to_buffer = pipeline(desc);
  desc.PS = bytecode(ps_target);
  name_formats(desc);
  auto to_target = pipeline(desc);
  if (!to_buffer || !to_target)
    return verdict();

  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  auto texture = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    side, side, 1, 1, format, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
    ComPtr<ID3D12Resource> made;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&made));
    return made;
  };
  auto color = texture(color_format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET),
       depth = texture(depth_format, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  // a slot of words for the kind's draw with targets, for the one without and for the ordinary draw without targets,
  // then one for what each of the kind's draws streams out and one for their filled sizes. the readback has the
  // statistics and the target after them
  const UINT64 slot = words * sizeof(UINT), half_bytes = 3 * slot, bytes = 2 * half_bytes;
  auto ran = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, half_bytes, D3D12_RESOURCE_STATE_COMMON,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto streamed = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, half_bytes, D3D12_RESOURCE_STATE_COMMON);
  auto start = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  const UINT64 row = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, statistics_at = bytes, target_at = bytes + 512;
  auto readback =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, target_at + row * side, D3D12_RESOURCE_STATE_COPY_DEST);
  const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1},
      dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 2};
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  ComPtr<ID3D12QueryHeap> queries;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries)));
  if (!expect(color && depth && ran && streamed && start && readback, "the resources are made"))
    return verdict();
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(color.Get(), nullptr, rtv);
  device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
  UINT *mapped;
  CHECK(start->Map(0, nullptr, (void **)&mapped));
  std::fill_n(mapped, 5 * words, before);
  std::fill_n(mapped + 5 * words, words, 0);
  start->Unmap(0, nullptr);
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

  for (auto &kind : kinds)
    for (bool formats : {false, true})
      for (bool counting : {false, true}) {
        step("%s, %s formats%s", kind.name, formats ? "with" : "without", counting ? ", in a query" : "");
        if (!kind.pipelines[formats])
          continue;
        // of its own: a list that fails leaves nothing behind for the next
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList6> list;
        CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        CHECK(
            device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))
        );
        CHECK(forget(readback.Get()));
        list->CopyBufferRegion(ran.Get(), 0, start.Get(), 0, half_bytes);
        list->CopyBufferRegion(streamed.Get(), 0, start.Get(), half_bytes, half_bytes);
        transition(list.Get(), ran.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(list.Get(), streamed.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);
        list->SetGraphicsRootSignature(root.Get());
        const D3D12_VIEWPORT viewport{0, 0, side, side, 0, 1};
        const D3D12_RECT whole{0, 0, side, side}, half{0, 0, side / 2, side};
        list->RSSetViewports(1, &viewport);
        const float clear[4] = {float(cleared)};
        list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        for (UINT way = 0; way < 2; way++) {
          const bool bound = way == 0;
          list->OMSetRenderTargets(bound, bound ? &rtv : nullptr, FALSE, bound ? &dsv : nullptr);
          list->RSSetScissorRects(1, &whole);
          list->SetPipelineState(kind.pipelines[formats].Get());
          list->IASetPrimitiveTopology(kind.topology);
          list->SetGraphicsRootUnorderedAccessView(0, ran->GetGPUVirtualAddress() + way * slot);
          if (counting)
            list->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, way);
          const auto out = streamed->GetGPUVirtualAddress();
          const D3D12_STREAM_OUTPUT_BUFFER_VIEW view{out + way * slot, slot, out + 2 * slot + way * sizeof(UINT64)};
          if (kind.streams)
            list->SOSetTargets(0, 1, &view);
          if (kind.mesh)
            list->DispatchMesh(kind.count, 1, 1);
          else
            list->DrawInstanced(kind.count, 1, 0, 0);
          if (counting)
            list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, way);
          list->IASetPrimitiveTopology(triangles);
          list->RSSetScissorRects(1, bound ? &half : &whole);
          list->SetPipelineState(bound ? to_target.Get() : to_buffer.Get());
          list->SetGraphicsRootUnorderedAccessView(0, ran->GetGPUVirtualAddress() + 2 * slot);
          list->DrawInstanced(3, 1, 0, 0);
        }
        transition(list.Get(), ran.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(list.Get(), streamed.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0, ran.Get(), 0, half_bytes);
        list->CopyBufferRegion(readback.Get(), half_bytes, streamed.Get(), 0, half_bytes);
        if (counting)
          list->ResolveQueryData(
              queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 2, readback.Get(), statistics_at
          );
        transition(list.Get(), color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
            from{color.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.PlacedFootprint = {target_at, {color_format, side, side, 1, UINT(row)}};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        transition(list.Get(), color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition(list.Get(), ran.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        transition(list.Get(), streamed.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        HRESULT hr = submit(device.Get(), queue.Get(), list.Get());
        if (!expect(SUCCEEDED(hr), "the list failed: %08lx", hr))
          continue;

        const UINT8 *read;
        CHECK(readback->Map(0, nullptr, (void **)&read));
        auto word = [&](UINT64 at, UINT i) {
          UINT value;
          memcpy(&value, read + at + i * sizeof(UINT), sizeof(value));
          return value;
        };
        for (UINT way = 0; way < 2; way++) {
          const char *targets = way == 0 ? "with targets" : "without targets";
          for (auto [i, want] : kind.wants)
            if (const UINT got = word(way * slot, i); got != want) {
              expect(false, "%s: word %u is %u, want %u", targets, i, got, want);
              break;
            }
          for (UINT i = 0; kind.streams && i <= kind.count; i++) {
            const UINT got = word(half_bytes + way * slot, i), want = i < kind.count ? 3 * i : before;
            if (!expect(got == want, "%s: %u streamed out at %u, want %u", targets, got, i, want))
              break;
          }
          D3D12_QUERY_DATA_PIPELINE_STATISTICS counts;
          memcpy(&counts, read + statistics_at + way * sizeof(counts), sizeof(counts));
          if (counting && kind.counted)
            expect(
                counts.VSInvocations == kind.count, "%s: %llu vertex shader invocations, want %u", targets,
                (unsigned long long)counts.VSInvocations, kind.count
            );
        }
        UINT wrong = 0, first = 0;
        for (UINT i = 0; i < side * side; i++)
          if (word(2 * slot, i) != 5000 && !wrong++)
            first = i;
        expect(!wrong, "%u pixels without a target were not drawn, the first %u,%u", wrong, first % side, first / side);
        wrong = 0;
        for (UINT i = 0; i < side * side; i++)
          if (word(target_at + i / side * row, i % side) != (i % side < side / 2 ? 7 : cleared) && !wrong++)
            first = i;
        expect(!wrong, "%u pixels of the target are wrong, the first %u,%u", wrong, first % side, first / side);
        readback->Unmap(0, nullptr);
      }
  return verdict();
}
