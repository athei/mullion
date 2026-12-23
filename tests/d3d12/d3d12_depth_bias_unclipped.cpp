// contract: D3D11.3 15.10 and 15.6 (../depth_bias_unclipped.hpp): with depth clip off a D24 target takes DepthBias in
// its own unit after every stage that can be last before the rasterizer, whatever w is, and after the viewports or
// depth clip change between draws. the mesh shader's draw needs dxil. each draw covers a column pair of its own.
#include "d3d12_test.hpp"
#include "../depth_bias_unclipped.hpp"

using namespace depth_bias_unclipped;

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T>
struct alignas(void *) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T data{};
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), far_vs = compiler.compile(hlsl, "vs", "vs", {far_w}),
       cull_vs = compiler.compile(hlsl, "vs_cull", "vs"), patch_vs = compiler.compile(hlsl, "vs_patch", "vs"),
       hs = compiler.compile(hlsl, "hs", "hs"), ds = compiler.compile(hlsl, "ds", "ds"),
       ms = compiler.dxc ? compiler.compile(hlsl, "ms", "ms_6_5", {"MESH=1"}) : std::string();
  if (vs.empty() || far_vs.empty() || cull_vs.empty() || patch_vs.empty() || hs.empty() || ds.empty() ||
      (compiler.dxc && ms.empty())) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device2> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options)));
  const bool mesh = compiler.dxc && options.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
  auto rs = root_signature(device.Get(), {});
  CHECK(rs ? S_OK : E_FAIL);

  const DXGI_FORMAT format = DXGI_FORMAT_D24_UNORM_S8_UINT;
  D3D12_RASTERIZER_DESC raster{D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  raster.DepthBias = bias;
  D3D12_DEPTH_STENCIL_DESC depth_state{TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_ALWAYS};
  ComPtr<ID3D12PipelineState> pipelines[size_t(Stage::Count)][2];
  for (int clip = 0; clip < 2; clip++) {
    raster.DepthClipEnable = clip;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get()};
    desc.SampleMask = ~0u;
    desc.RasterizerState = raster;
    desc.DepthStencilState = depth_state;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.DSVFormat = format;
    desc.SampleDesc = {1, 0};
    for (auto [stage, code] : {std::pair{Stage::Vertex, &vs}, {Stage::FarVertex, &far_vs}, {Stage::Culled, &cull_vs}}) {
      desc.VS = bytecode(*code);
      CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[size_t(stage)][clip])));
    }
    desc.VS = bytecode(patch_vs);
    desc.HS = bytecode(hs);
    desc.DS = bytecode(ds);
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[size_t(Stage::Domain)][clip])));
    if (!mesh)
      continue;
    struct {
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> rs;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> format;
    } stream;
    stream.rs.data = rs.Get();
    stream.ms.data = bytecode(ms);
    stream.raster.data = raster;
    stream.depth.data = depth_state;
    stream.format.data = format;
    D3D12_PIPELINE_STATE_STREAM_DESC stream_desc{sizeof(stream), &stream};
    CHECK(device->CreatePipelineState(&stream_desc, IID_PPV_ARGS(&pipelines[size_t(Stage::Mesh)][clip])));
  }

  const UINT pair = 2, width = std::size(draws) * pair, height = 2;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC depth_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, format, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
  ComPtr<ID3D12Resource> depth;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&depth)
  ));
  ComPtr<ID3D12DescriptorHeap> dsvs;
  D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 row_bytes, bytes;
  device->GetCopyableFootprints(&depth_desc, 0, 1, 0, &footprint, nullptr, &row_bytes, &bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(readback ? S_OK : E_FAIL);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12GraphicsCommandList6> list6;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list.As(&list6));
  list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
  list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
  list->SetGraphicsRootSignature(rs.Get());
  for (UINT d = 0; d < std::size(draws); d++) {
    const auto &draw = draws[d];
    if (draw.stage == Stage::Mesh && !mesh)
      continue;
    D3D12_VIEWPORT viewports[2];
    D3D12_RECT scissors[2];
    for (UINT v = 0; v < draw.viewports; v++) {
      viewports[v] = {0, 0, float(width), float(height), draw.ranges[v].low, draw.ranges[v].high};
      scissors[v] = {LONG(d * pair), 0, LONG((d + 1) * pair), LONG(height)};
    }
    list->RSSetViewports(draw.viewports, viewports);
    list->RSSetScissorRects(draw.viewports, scissors);
    list->SetPipelineState(pipelines[size_t(draw.stage)][draw.clip].Get());
    list->IASetPrimitiveTopology(
        draw.stage == Stage::Domain ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
        : draw.strip                ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                                    : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
    );
    if (draw.stage == Stage::Mesh)
      list6->DispatchMesh(1, 1, 1);
    else
      list->DrawInstanced(3, 1, 0, 0);
  }
  transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION from{depth.Get()}, to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  to.PlacedFootprint = footprint;
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const UINT8 *data;
  CHECK(readback->Map(0, nullptr, (void **)&data));
  const UINT texel = UINT(row_bytes / width);
  for (UINT d = 0; d < std::size(draws); d++) {
    if (!draws[d].checked || (draws[d].stage == Stage::Mesh && !mesh))
      continue;
    const double want = expected(draws[d]);
    for (UINT y = 0; y < height; y++)
      for (UINT x = d * pair; x < (d + 1) * pair; x++) {
        UINT32 got = 0;
        memcpy(&got, data + y * footprint.Footprint.RowPitch + x * texel, 3);
        expect(matches(got, want), "%s: depth %u,%u is %u, want %.2f", draws[d].what, x, y, got, want);
      }
  }
  readback->Unmap(0, nullptr);
  return verdict();
}
