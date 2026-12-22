// contract: ID3D12Device::CreateHeap, Remarks: "a reserved resource doesn't hold a reference for each mapping made to a
// heap", and "before releasing the final reference on the heap, your application must ensure that the GPU will no
// longer read or write to this heap". so a heap that tiles are mapped to is released like any other, its last Release
// gives 0, and everything that leaves those tiles alone goes on: a texture's tiles in another heap are written and read
// by CopyTiles, dispatches and draws, also through a cast of a compressed texture; the released heap's tiles take a new
// heap, where a second texture mapped to it reads what is written, or NULL, where they read zero; and the texture is
// released after the heap. a buffer's tiles do the same. the released heap is most of the resource, and nothing writes
// into buffers made after it, which take the memory there is.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createheap
#include "d3d12_test.hpp"

// the texture has 32x32 tiles of 128x128 texels of 32 bits, whose last row of tiles is in the heap that stays; the
// compressed one 16x32 tiles of 128x64 blocks, whose last row stays
static const char hlsl[] = R"hlsl(
#define SIDE 4096
#define LIVE 3968
#define BLOCKS 2048
#define LIVE_BLOCK 1984
cbuffer Constants : register(b0) { uint k; };
Texture2D<uint> t : register(t0);
RWTexture2D<uint> u : register(u0);
RWTexture2D<uint2> blocks : register(u1);
RWStructuredBuffer<uint> o : register(u2);
uint texel(uint2 p) { return k ^ (p.y * SIDE + p.x); }
[numthreads(8, 8, 1)] void store(uint2 p : SV_DispatchThreadID) { p.y += LIVE; u[p] = texel(p); }
[numthreads(8, 8, 1)] void load(uint2 p : SV_DispatchThreadID) { o[p.y * SIDE + p.x] = t.Load(int3(p.x, p.y + LIVE, 0)); }
[numthreads(8, 8, 1)] void store_blocks(uint2 p : SV_DispatchThreadID) {
  p.y += LIVE_BLOCK;
  blocks[p] = uint2(k ^ (p.y * BLOCKS + p.x), p.x);
}
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(float2(id & 1, id >> 1) * 4 - 1, 0, 1); }
uint draw_store(float4 p : SV_Position) : SV_Target { return texel(uint2(p.xy)); }
uint draw_load(float4 p : SV_Position) : SV_Target { return t.Load(int3(p.x, p.y + LIVE, 0)); }
)hlsl";

constexpr UINT kSide = 4096, kTexels = kSide * kSide, kLive = 3968, kLiveRows = kSide - kLive;
constexpr UINT kTileSide = 128, kTilesAcross = kSide / kTileSide, kTiles = kTilesAcross * kTilesAcross;
constexpr UINT kGone = kTiles - kTilesAcross;
constexpr UINT kBlocks = 2048, kLiveBlock = 1984, kLiveBlockRows = kBlocks - kLiveBlock;
constexpr UINT kBlockTiles = 512, kBlockGone = kBlockTiles - 16;
constexpr UINT64 kTileBytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES, kBytes = UINT64(kTexels) * sizeof(UINT);

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  ComPtr<ID3D12Device> base;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&base)));
  ComPtr<ID3D12Device10> device;
  CHECK(base.As(&device));
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12));
  if (options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_2) {
    printf("skipped: tiled resources tier %d\n", options.TiledResourcesTier);
    return 77;
  }
  D3D12_DESCRIPTOR_RANGE ranges[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1}
  };
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}
  };
  params[0].Constants = {0, 0, 1};
  params[1].DescriptorTable = {2, ranges};
  params[2].Descriptor.ShaderRegister = 2;
  auto rs = root_signature(device.Get(), {3, params});
  if (!expect(bool(rs), "root signature creation failed"))
    return verdict();
  auto kernel = [&](const char *entry) {
    ComPtr<ID3D12PipelineState> pso;
    auto code = compiler.compile(hlsl, entry, "cs");
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(code)};
    device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
    return pso;
  };
  auto vs = compiler.compile(hlsl, "vs", "vs");
  auto draws = [&](const char *entry) {
    ComPtr<ID3D12PipelineState> pso;
    auto ps = compiler.compile(hlsl, entry, "ps");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc = {1, 0};
    device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
    return pso;
  };
  auto store = kernel("store"), load = kernel("load"), store_blocks = kernel("store_blocks");
  auto draw_store = draws("draw_store"), draw_load = draws("draw_load");
  if (!expect(store && load && store_blocks && draw_store && draw_load, "a pipeline was not made"))
    return verdict();

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, kBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, kBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto elsewhere = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, kTileBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  const UINT64 live_bytes = UINT64(kSide) * kLiveRows * sizeof(UINT);
  auto loaded = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, live_bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  UINT *in, *out;
  CHECK(upload->Map(0, nullptr, (void **)&in));
  CHECK(readback->Map(0, nullptr, (void **)&out));

  D3D12_RESOURCE_DESC desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      kSide,
      kSide,
      1,
      1,
      DXGI_FORMAT_R32_UINT,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  };
  ComPtr<ID3D12Resource> tex, target;
  CHECK(device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex)));
  auto target_desc = desc;
  target_desc.Height = kLiveRows;
  target_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  CHECK(device->CreateCommittedResource(
      &props, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  D3D12_DESCRIPTOR_HEAP_DESC rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  auto view = [&](UINT i) {
    auto handle = views->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return handle;
  };
  auto rtv = [&](UINT i) {
    auto handle = rtvs->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return handle;
  };
  device->CreateShaderResourceView(tex.Get(), nullptr, view(0));
  device->CreateUnorderedAccessView(tex.Get(), nullptr, nullptr, view(1));
  D3D12_UNORDERED_ACCESS_VIEW_DESC blocks_view{DXGI_FORMAT_R32G32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D};
  device->CreateUnorderedAccessView(nullptr, nullptr, &blocks_view, view(2));
  device->CreateRenderTargetView(tex.Get(), nullptr, rtv(0));
  device->CreateRenderTargetView(target.Get(), nullptr, rtv(1));

  auto run = [&] {
    HRESULT hr = submit(device.Get(), queue.Get(), list.Get());
    return FAILED(hr) || FAILED(hr = allocator->Reset()) ? hr : list->Reset(allocator.Get(), nullptr);
  };
  auto bind = [&](ID3D12PipelineState *pso, UINT pattern) {
    ID3D12DescriptorHeap *heaps[] = {views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetPipelineState(pso);
    list->SetComputeRootSignature(rs.Get());
    list->SetGraphicsRootSignature(rs.Get());
    list->SetComputeRoot32BitConstant(0, pattern, 0);
    list->SetGraphicsRoot32BitConstant(0, pattern, 0);
    list->SetComputeRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRootUnorderedAccessView(2, loaded->GetGPUVirtualAddress());
  };
  auto draw = [&](ID3D12PipelineState *pso, UINT pattern, UINT to, UINT first_row) {
    bind(pso, pattern);
    auto handle = rtv(to);
    list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0, float(first_row), float(kSide), float(kLiveRows), 0, 1};
    D3D12_RECT rect{0, LONG(first_row), LONG(kSide), LONG(first_row + kLiveRows)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto make_heap = [&](UINT tiles, D3D12_HEAP_FLAGS flags, ComPtr<ID3D12Heap> &heap) {
    D3D12_HEAP_DESC heap_desc{tiles * kTileBytes, {D3D12_HEAP_TYPE_DEFAULT}, 0, flags};
    return device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap));
  };
  // `count` tiles from `first`, which starts a row of `across` tiles, at the start of `heap` or at NULL. a buffer's
  // tiles are one row, of any length: `across` 0
  auto map = [&](ID3D12Resource *resource, UINT first, UINT across, UINT count, ID3D12Heap *heap) {
    const D3D12_TILED_RESOURCE_COORDINATE at{across ? 0 : first, across ? first / across : 0};
    const D3D12_TILE_REGION_SIZE size{count};
    const D3D12_TILE_RANGE_FLAGS flag = heap ? D3D12_TILE_RANGE_FLAG_NONE : D3D12_TILE_RANGE_FLAG_NULL;
    const UINT start = 0;
    queue->UpdateTileMappings(resource, 1, &at, &size, heap, 1, &flag, &start, &count, D3D12_TILE_MAPPING_FLAG_NONE);
  };
  // the last reference to a heap the GPU is done with, work elsewhere after it, in several command buffers, and buffers
  // that take the memory there is, each with 0xeeeeeeee
  ComPtr<ID3D12Resource> taken[8];
  auto release = [&](ComPtr<ID3D12Heap> &heap, const char *when) {
    const ULONG left = heap.Detach()->Release();
    expect(!left, "%s: the heap has %lu references left", when, left);
    for (UINT i = 0; i < kTexels; i++)
      in[i] = 0xeeeeeeee;
    for (UINT i = 0; i < 4; i++) {
      list->CopyBufferRegion(elsewhere.Get(), 0, upload.Get(), 0, kTileBytes);
      if (!expect(SUCCEEDED(run()), "%s: work after the release failed", when))
        return;
    }
    for (auto &other : taken) {
      other = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, kBytes, D3D12_RESOURCE_STATE_COPY_DEST);
      if (!expect(bool(other), "%s: no memory for other heaps", when))
        return;
      list->CopyBufferRegion(other.Get(), 0, upload.Get(), 0, kBytes);
    }
    expect(SUCCEEDED(run()), "%s: filling other heaps failed", when);
  };
  auto untouched = [&](const char *when) {
    UINT wrong = 0;
    for (auto &other : taken) {
      transition(list.Get(), other.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyBufferRegion(readback.Get(), 0, other.Get(), 0, kBytes);
      if (!expect(SUCCEEDED(run()), "%s: reading other heaps failed", when))
        return;
      for (UINT i = 0; i < kTexels; i++)
        wrong += out[i] != 0xeeeeeeee;
      other = nullptr;
    }
    expect(!wrong, "%s: %u words of other heaps written", when, wrong);
  };
  auto texel = [](UINT pattern, UINT i) { return pattern ^ i; };
  D3D12_TEXTURE_COPY_LOCATION whole{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, rows{};
  rows.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  rows.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, kSide, kSide, 1, kSide * sizeof(UINT)};
  auto is_buffer = [](ID3D12Resource *resource) {
    return resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
  };
  // a buffer's words are numbered as the texture's texels are
  auto fill = [&](ID3D12Resource *resource, UINT pattern) {
    for (UINT i = 0; i < kTexels; i++)
      in[i] = texel(pattern, i);
    if (is_buffer(resource))
      return list->CopyBufferRegion(resource, 0, upload.Get(), 0, kBytes);
    rows.pResource = upload.Get();
    const D3D12_TEXTURE_COPY_LOCATION to{resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&to, 0, 0, 0, &rows, nullptr);
  };
  // the whole of `resource`: `gone` in the tiles of the released heap (0 for zeros), `live` in the others
  auto holds = [&](ID3D12Resource *resource, UINT gone, UINT live, const char *when) {
    memset(out, 0x77, kBytes);
    transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    rows.pResource = readback.Get();
    const D3D12_TEXTURE_COPY_LOCATION from{resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    if (is_buffer(resource))
      list->CopyBufferRegion(readback.Get(), 0, resource, 0, kBytes);
    else
      list->CopyTextureRegion(&rows, 0, 0, 0, &from, nullptr);
    transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!expect(SUCCEEDED(run()), "%s: the copy failed", when))
      return;
    UINT wrong = 0, at = 0;
    for (UINT i = 0; i < kTexels; i++) {
      const UINT pattern = i / kSide < kLive ? gone : live;
      if (out[i] != (pattern ? texel(pattern, i) : 0) && !wrong++)
        at = i;
    }
    expect(!wrong, "%s: %u words wrong, the first (%u,%u): %#x", when, wrong, at % kSide, at / kSide, out[at]);
  };

  ComPtr<ID3D12Heap> gone, live;
  const auto targets = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
  step("a texture mapped to two heaps");
  CHECK(make_heap(kGone, targets, gone));
  CHECK(make_heap(kTilesAcross, targets, live));
  map(tex.Get(), 0, kTilesAcross, kGone, gone.Get());
  map(tex.Get(), kGone, kTilesAcross, kTilesAcross, live.Get());
  fill(tex.Get(), 0x11000000);
  holds(tex.Get(), 0x11000000, 0x11000000, "mapped to two heaps");
  release(gone, "a heap released while mapped");

  // every way in, then every way out, of the tiles that stay
  const D3D12_TILED_RESOURCE_COORDINATE live_at{0, kLive / kTileSide};
  const D3D12_TILE_REGION_SIZE live_size{kTilesAcross};
  const char *ways[] = {"CopyTiles", "a dispatch", "a draw"};
  UINT pattern = 0x20000000;
  for (UINT way_in = 0; way_in < 3; way_in++) {
    step(ways[way_in]);
    pattern += 0x01000000;
    if (way_in == 0) {
      // a tile's texels lie in rows, the tiles one after another
      for (UINT i = 0; i < kSide * kLiveRows; i++) {
        const UINT x = i % kSide, y = i / kSide;
        in[x / kTileSide * kTileSide * kTileSide + y * kTileSide + x % kTileSide] = texel(pattern, i + kLive * kSide);
      }
      list->CopyTiles(
          tex.Get(), &live_at, &live_size, upload.Get(), 0,
          D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE
      );
    } else {
      const auto state = way_in == 1 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
      transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, state);
      if (way_in == 1) {
        bind(store.Get(), pattern);
        list->Dispatch(kSide / 8, kLiveRows / 8, 1);
      } else
        draw(draw_store.Get(), pattern, 0, kLive);
      transition(list.Get(), tex.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (!expect(SUCCEEDED(run()), "%s: the write failed", ways[way_in]))
      return verdict();
    for (UINT way_out = 0; way_out < 3; way_out++) {
      memset(out, 0x77, live_bytes);
      const auto state = way_out == 0   ? D3D12_RESOURCE_STATE_COPY_SOURCE
                         : way_out == 1 ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                        : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
      transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, state);
      if (way_out == 0)
        list->CopyTiles(
            tex.Get(), &live_at, &live_size, readback.Get(), 0,
            D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER
        );
      else if (way_out == 1) {
        bind(load.Get(), 0);
        list->Dispatch(kSide / 8, kLiveRows / 8, 1);
        transition(list.Get(), loaded.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0, loaded.Get(), 0, live_bytes);
        transition(list.Get(), loaded.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      } else {
        draw(draw_load.Get(), 0, 1, 0);
        transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to = rows;
        to.pResource = readback.Get();
        to.PlacedFootprint.Footprint.Height = kLiveRows;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      }
      transition(list.Get(), tex.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
      if (!expect(SUCCEEDED(run()), "%s, read by %s: the read failed", ways[way_in], ways[way_out]))
        return verdict();
      UINT wrong = 0, first = 0;
      for (UINT i = 0; i < kSide * kLiveRows; i++) {
        const UINT x = i % kSide, y = i / kSide;
        const UINT at = way_out ? i : x / kTileSide * kTileSide * kTileSide + y * kTileSide + x % kTileSide;
        if (out[at] != texel(pattern, i + kLive * kSide) && !wrong++)
          first = i;
      }
      expect(!wrong, "%s, read by %s: %u texels wrong, the first %u", ways[way_in], ways[way_out], wrong, first);
    }
  }

  untouched("the tiles that stay written and read");

  // `resource` has tiles at the released heap: they take a new heap, then NULL, and it is released after a heap it maps
  auto remap = [&](ComPtr<ID3D12Resource> &resource, UINT across, D3D12_HEAP_FLAGS flags) {
    step("the released heap's tiles mapped to a new heap");
    CHECK(make_heap(kGone, flags, gone));
    map(resource.Get(), 0, across, kGone, gone.Get());
    fill(resource.Get(), 0x31000000);
    holds(resource.Get(), 0x31000000, 0x31000000, "mapped to a new heap");
    // resources of one description lay a heap's tiles out alike
    const auto same = resource->GetDesc();
    ComPtr<ID3D12Resource> second;
    CHECK(device->CreateReservedResource(&same, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&second)));
    map(second.Get(), 0, across, kGone, gone.Get());
    D3D12_RESOURCE_BARRIER aliasing{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
    aliasing.Aliasing = {resource.Get(), second.Get()};
    list->ResourceBarrier(1, &aliasing);
    holds(second.Get(), 0x31000000, 0, "a second resource mapped to the new heap");
    second = nullptr;
    release(gone, "a second heap released while mapped");

    step("the released heap's tiles mapped to NULL");
    map(resource.Get(), 0, across, kGone, nullptr);
    holds(resource.Get(), 0, 0x31000000, "mapped to NULL");
    fill(resource.Get(), 0x32000000);
    holds(resource.Get(), 0, 0x32000000, "written while mapped to NULL");
    untouched("written while mapped to NULL");

    step("a resource released after the heap it maps");
    CHECK(make_heap(kGone, flags, gone));
    map(resource.Get(), 0, across, kGone, gone.Get());
    fill(resource.Get(), 0x33000000);
    holds(resource.Get(), 0x33000000, 0x33000000, "mapped to a third heap");
    release(gone, "a heap released before its resource");
    resource = nullptr;
    live = nullptr;
    for (UINT i = 0; i < 4; i++) {
      list->CopyBufferRegion(elsewhere.Get(), 0, upload.Get(), 0, kTileBytes);
      CHECK(run());
    }
    untouched("a resource released after its heap");
    return 0;
  };
  if (remap(tex, kTilesAcross, targets))
    return 1;

  step("a buffer mapped to two heaps");
  auto buffer_desc = upload->GetDesc();
  ComPtr<ID3D12Resource> words;
  CHECK(device->CreateReservedResource(&buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&words)));
  CHECK(make_heap(kGone, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, gone));
  CHECK(make_heap(kTilesAcross, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, live));
  map(words.Get(), 0, 0, kGone, gone.Get());
  map(words.Get(), kGone, 0, kTilesAcross, live.Get());
  fill(words.Get(), 0x12000000);
  holds(words.Get(), 0x12000000, 0x12000000, "a buffer mapped to two heaps");
  release(gone, "a buffer's heap released while mapped");

  step("a buffer's tiles that stay");
  for (UINT i = 0; i < kSide * kLiveRows; i++)
    in[i] = texel(0x22000000, i + kLive * kSide);
  list->CopyBufferRegion(words.Get(), kGone * kTileBytes, upload.Get(), 0, live_bytes);
  transition(list.Get(), words.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(readback.Get(), 0, words.Get(), kGone * kTileBytes, live_bytes);
  transition(list.Get(), words.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(run());
  UINT stale = 0;
  for (UINT i = 0; i < kSide * kLiveRows; i++)
    stale += out[i] != texel(0x22000000, i + kLive * kSide);
  expect(!stale, "a buffer's tiles that stay: %u words wrong", stale);
  untouched("a buffer's tiles that stay written and read");
  if (remap(words, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS))
    return 1;

  // a cast's writes reach the compressed texture in copies of Mullion's own, of whole mips
  if (options12.RelaxedFormatCastingSupported) {
    step("a compressed texture written through a cast");
    desc.Width = desc.Height = kBlocks * 4;
    desc.Format = DXGI_FORMAT_BC1_UNORM;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    DXGI_FORMAT cast = DXGI_FORMAT_R32G32_UINT;
    CHECK(device->CreateReservedResource2(
        &desc, D3D12_BARRIER_LAYOUT_COPY_DEST, nullptr, nullptr, 1, &cast, IID_PPV_ARGS(&tex)
    ));
    const auto textures = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    CHECK(make_heap(kBlockGone, textures, gone));
    CHECK(make_heap(kBlockTiles - kBlockGone, textures, live));
    map(tex.Get(), 0, 16, kBlockGone, gone.Get());
    map(tex.Get(), kBlockGone, 16, kBlockTiles - kBlockGone, live.Get());
    whole.pResource = tex.Get();
    rows.PlacedFootprint.Footprint = {DXGI_FORMAT_BC1_UNORM, kBlocks * 4, kBlocks * 4, 1, kBlocks * 8};
    rows.pResource = upload.Get();
    memset(in, 0, kBytes / 2);
    list->CopyTextureRegion(&whole, 0, 0, 0, &rows, nullptr);
    CHECK(run());
    release(gone, "a compressed texture's heap released while mapped");
    device->CreateUnorderedAccessView(tex.Get(), nullptr, &blocks_view, view(2));
    transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bind(store_blocks.Get(), 0x41000000);
    list->Dispatch(kBlocks / 8, kLiveBlockRows / 8, 1);
    transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    CHECK(run());
    const D3D12_BOX box{0, kLiveBlock * 4, 0, kBlocks * 4, kBlocks * 4, 1};
    memset(out, 0x77, kBytes);
    rows.pResource = readback.Get();
    rows.PlacedFootprint.Footprint.Height = kLiveBlockRows * 4;
    list->CopyTextureRegion(&rows, 0, 0, 0, &whole, &box);
    CHECK(run());
    UINT wrong = 0, first = 0;
    for (UINT i = 0; i < kBlocks * kLiveBlockRows; i++)
      if ((out[2 * i] != texel(0x41000000, i + kLiveBlock * kBlocks) || out[2 * i + 1] != i % kBlocks) && !wrong++)
        first = i;
    expect(
        !wrong, "a compressed texture written through a cast: %u blocks wrong, the first %u: %#x %#x", wrong, first,
        out[2 * first], out[2 * first + 1]
    );
    tex = nullptr;
    CHECK(run());
    untouched("a compressed texture written through a cast");
  }
  CHECK(device->GetDeviceRemovedReason());
  return verdict();
}
