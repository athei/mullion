// contract: a committed render target or depth buffer made without D3D12_HEAP_FLAG_CREATE_NOT_ZEROED starts zeroed ("By
// default, committed resources and heaps are almost always zeroed upon creation", D3D12_HEAP_FLAGS), whatever texture
// of the same description was released before it, and keeps what is written to it in the order the lists run in,
// whichever they are recorded in. each case makes, fills and releases a texture of the description, sees by one made
// with the flag that its memory is used again, and makes the texture:
// - one list writes it first, and a later one reads it: a resolve, a draw, a copy or a clear of all or a part of it,
//   some predicated, or nothing before a shader reads it;
// - a list recorded first runs second, after one that clears the texture: in one ExecuteCommandLists, in two, and on a
//   queue whose Wait is submitted before the Signal it is for;
// - a list runs twice, is reset without having run, or was given to a queue that ends behind a Wait;
// - two lists of one call each write a part of it, or one reads it and the next clears it;
// - a queue that ends behind its Wait never runs its lists, so their allocators can be reset without the error the
//   library logs for one whose lists have not completed;
// - the texture is a compressed one, a render target through a format of its blocks' size in its list of castable
//   formats, and is copied from before anything writes it.
// the textures are of more than a MiB each. not covered:
// - compute and copy queues, and a multisampled depth buffer;
// - calls the queue encodes together, where a later one uses the texture first.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_flags
// https://microsoft.github.io/DirectX-Specs/d3d/ResourceHeaps.html
// https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting
#include "d3d12_test.hpp"
#include <algorithm>
#include <fstream>
#include <functional>
#include <iterator>
#include <vector>

static constexpr UINT width = 640, height = 480, samples = 4;
static constexpr D3D12_RECT part{100, 60, 300, 200};
static constexpr UINT to_x = 40, to_y = 20;
static constexpr D3D12_RECT there{
    LONG(to_x), LONG(to_y), LONG(to_x) + part.right - part.left, LONG(to_y) + part.bottom - part.top
};

static const char hlsl[] = R"(
Texture2D<float4> source : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0.5, 1);
}
float4 ps() : SV_Target { return float4(0, 1, 0, 1); }
float4 ps_read(float4 position : SV_Position) : SV_Target { return source.Load(int3(position.xy, 0)); }
)";

// what a texel holds: zero, what the released texture held, what the case's list wrote, what another wrote before it
enum Value { Zero, Filled, Written, Before };
static constexpr float colors[4][4] = {{0, 0, 0, 0}, {1, 0, 1, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
static constexpr float depths[4] = {0, 1, 0.5f, 0.25f};
static constexpr UINT8 stencils[4] = {0, 0xff, 0x7f, 0x40};

struct Recording {
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList7> list;
  HRESULT
  begin() {
    HRESULT hr = allocator->Reset();
    return FAILED(hr) ? hr : list->Reset(allocator.Get(), nullptr);
  }
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  char temporary[MAX_PATH], directory[MAX_PATH];
  CHECK(
      GetTempPathA(sizeof(temporary), temporary) && temporary_directory(temporary, "reu", directory) &&
              SetEnvironmentVariableA("MULLION_LOG_PATH", directory)
          ? S_OK
          : E_FAIL
  );
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12Device10> device10;
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))) ||
      !options12.EnhancedBarriersSupported || FAILED(device.As(&device10)))
    printf("no enhanced barriers: their cases are left out\n");
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue, second_queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&second_queue)));
  // the first makes, fills and reads the textures
  Recording own, a, b;
  for (auto r : {&own, &a, &b}) {
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r->allocator)));
    CHECK(device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, r->allocator.Get(), nullptr, IID_PPV_ARGS(&r->list)
    ));
    CHECK(r->list->Close());
  }

  auto heap_of = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, D3D12_DESCRIPTOR_HEAP_FLAGS flags) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, flags};
    ComPtr<ID3D12DescriptorHeap> heap;
    device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
    return heap;
  };
  auto rtvs = heap_of(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
  auto dsvs = heap_of(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
  auto uavs = heap_of(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
  auto visible = heap_of(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
  const UINT view_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  // a subresource's view, which a list takes as it records a clear or OMSetRenderTargets
  auto rtv_of = [&](ID3D12Resource *texture, UINT mip = 0, UINT layer = 0) {
    auto desc = texture->GetDesc();
    D3D12_RENDER_TARGET_VIEW_DESC view{desc.Format, D3D12_RTV_DIMENSION_TEXTURE2D};
    view.Texture2D.MipSlice = mip;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
      view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
      view.Texture3D = {mip, layer, 1};
    } else if (desc.SampleDesc.Count > 1)
      view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    else if (desc.DepthOrArraySize > 1) {
      view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
      view.Texture2DArray = {mip, layer, 1};
    }
    auto handle = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(texture, &view, handle);
    return handle;
  };
  auto dsv_of = [&](ID3D12Resource *texture) {
    auto handle = dsvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateDepthStencilView(texture, nullptr, handle);
    return handle;
  };

  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1};
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
  parameter.DescriptorTable = {1, &range};
  auto root = root_signature(device.Get(), {1, &parameter});
  const auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
             ps_read = compiler.compile(hlsl, "ps_read", "ps");
  const auto rgba8 = DXGI_FORMAT_R8G8B8A8_UNORM, rgba32 = DXGI_FORMAT_R32G32B32A32_FLOAT,
             planes = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  auto pipeline = [&](const std::string *pixels, UINT count) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{root.Get(), bytecode(vs)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleDesc.Count = count;
    if (pixels) {
      desc.PS = bytecode(*pixels);
      desc.NumRenderTargets = 1;
      desc.RTVFormats[0] = rgba8;
    } else {
      desc.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_ALWAYS};
      desc.DSVFormat = planes;
    }
    ComPtr<ID3D12PipelineState> state;
    device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&state));
    return state;
  };
  auto one_sample = pipeline(&ps, 1), four_samples = pipeline(&ps, samples), reads = pipeline(&ps_read, 1),
       depth_alone = pipeline(nullptr, 1);
  if (!one_sample || !four_samples || !reads || !depth_alone) {
    printf("failed: no pipeline\n");
    return 1;
  }
  using List = ID3D12GraphicsCommandList7;
  // the whole of the bound target, with the color or depth of Written
  auto draw = [&](List *list, ID3D12PipelineState *state) {
    const D3D12_VIEWPORT viewport{0, 0, width, height, 0, 1};
    const D3D12_RECT scissor{0, 0, width, height};
    list->SetGraphicsRootSignature(root.Get());
    list->SetPipelineState(state);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto draw_to = [&](List *list, ID3D12Resource *t, UINT mip = 0, UINT layer = 0) {
    auto rtv = rtv_of(t, mip, layer);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    draw(list, one_sample.Get());
  };
  auto draw_depth = [&](List *list, ID3D12Resource *t) {
    auto dsv = dsv_of(t);
    list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
    draw(list, depth_alone.Get());
  };
  // clears every subresource and plane
  auto clear = [&](List *list, ID3D12Resource *t, Value value) {
    auto desc = t->GetDesc();
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
      list->ClearDepthStencilView(
          dsv_of(t), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, depths[value], stencils[value], 0, nullptr
      );
      return;
    }
    for (UINT mip = 0; mip < desc.MipLevels; mip++)
      for (UINT layer = 0; layer < desc.DepthOrArraySize; layer++)
        list->ClearRenderTargetView(rtv_of(t, mip, layer), colors[value], 0, nullptr);
  };

  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  auto target_desc = [](DXGI_FORMAT format, UINT count = 1, UINT16 mips = 1, UINT16 layers = 1) {
    return D3D12_RESOURCE_DESC{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        0,
        width,
        height,
        layers,
        mips,
        format,
        {count, 0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,
        format == planes ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
    };
  };
  auto make = [&](const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES state,
                  D3D12_HEAP_FLAGS flags = D3D12_HEAP_FLAG_NONE) {
    ComPtr<ID3D12Resource> texture;
    device->CreateCommittedResource(&heap, flags, &desc, state, nullptr, IID_PPV_ARGS(&texture));
    return texture;
  };
  const auto resolve = D3D12_RESOURCE_STATE_RESOLVE_DEST, resolved = D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
             copy = D3D12_RESOURCE_STATE_COPY_DEST, copied = D3D12_RESOURCE_STATE_COPY_SOURCE,
             target = D3D12_RESOURCE_STATE_RENDER_TARGET, uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             depth = D3D12_RESOURCE_STATE_DEPTH_WRITE, pixels = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
             common = D3D12_RESOURCE_STATE_COMMON;

  // textures that hold Written, to resolve and copy, and one a draw or a resolve shows a texture in
  auto from8 = make(target_desc(rgba8, samples), target), from32 = make(target_desc(rgba32, samples), target),
       plain = make(target_desc(rgba8), target), seen = make(target_desc(rgba8), target);
  auto small_desc = target_desc(rgba8, samples);
  small_desc.Width /= 2, small_desc.Height /= 2;
  auto small = make(small_desc, target);
  if (!from8 || !from32 || !plain || !seen || !small) {
    printf("failed: no source\n");
    return 1;
  }
  CHECK(own.begin());
  for (auto &from : {from8, from32, small, plain}) {
    clear(own.list.Get(), from.Get(), Written);
    transition(own.list.Get(), from.Get(), target, from == plain ? copied : resolved);
  }
  CHECK(submit(device.Get(), queue.Get(), own.list.Get()));
  const uint64_t zero = 0;
  auto predicate = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(zero), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *mapped;
  CHECK(predicate->Map(0, nullptr, &mapped));
  memcpy(mapped, &zero, sizeof(zero));
  predicate->Unmap(0, nullptr);

  // what a subresource (mips, then layers, then planes), or a slice of a volume, holds at a texel
  using Want = std::function<Value(UINT, UINT, UINT)>;
  auto all = [](Value value) -> Want { return [value](UINT, UINT, UINT) { return value; }; };
  auto rect = [](Value in, Value out) -> Want {
    return [in, out](UINT, UINT x, UINT y) {
      return x >= to_x && x < UINT(there.right) && y >= to_y && y < UINT(there.bottom) ? in : out;
    };
  };
  auto only = [](UINT which, Value value, Value rest) -> Want {
    return [=](UINT sub, UINT, UINT) { return sub == which ? value : rest; };
  };
  // reads all of a texture, which is in `state`, and counts the first texel that is not as wanted. false when it failed
  bool as_wanted = true;
  auto read = [&](const char *name, ID3D12Resource *texture, D3D12_RESOURCE_STATES state, const Want &want) {
    auto desc = texture->GetDesc();
    if (FAILED(own.begin()))
      return false;
    if (desc.SampleDesc.Count > 1) {
      if (state != resolved)
        transition(own.list.Get(), texture, state, resolved);
      transition(own.list.Get(), seen.Get(), target, resolve);
      own.list->ResolveSubresource(seen.Get(), 0, texture, 0, rgba8);
      transition(own.list.Get(), seen.Get(), resolve, target);
      texture = seen.Get(), state = target, desc = seen->GetDesc();
    }
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const UINT subs = desc.MipLevels * (volume ? 1 : desc.DepthOrArraySize) * (desc.Format == planes ? 2 : 1);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(subs);
    std::vector<UINT64> row_bytes(subs);
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, subs, 0, footprints.data(), nullptr, row_bytes.data(), &total);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!readback || FAILED(forget(readback.Get())))
      return false;
    if (state != copied)
      transition(own.list.Get(), texture, state, copied);
    for (UINT sub = 0; sub < subs; sub++) {
      D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      dst.PlacedFootprint = footprints[sub];
      D3D12_TEXTURE_COPY_LOCATION src{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      src.SubresourceIndex = sub;
      own.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (texture == seen.Get())
      transition(own.list.Get(), texture, copied, target);
    const UINT8 *bytes;
    if (FAILED(submit(device.Get(), queue.Get(), own.list.Get())) || FAILED(readback->Map(0, nullptr, (void **)&bytes)))
      return false;
    as_wanted = true;
    for (UINT sub = 0; sub < subs && as_wanted; sub++) {
      const auto &fp = footprints[sub];
      const UINT size = UINT(row_bytes[sub] / fp.Footprint.Width);
      for (UINT row = 0; row < fp.Footprint.Depth * fp.Footprint.Height && as_wanted; row++)
        for (UINT x = 0; x < fp.Footprint.Width && as_wanted; x++) {
          const UINT y = row % fp.Footprint.Height, slice = row / fp.Footprint.Height;
          const Value value = want(sub + slice, x, y);
          UINT8 texel[16];
          if (desc.Format == rgba32)
            memcpy(texel, colors[value], size);
          else if (desc.Format == rgba8)
            for (UINT i = 0; i < 4; i++)
              texel[i] = UINT8(colors[value][i] * 255);
          else if (!sub)
            memcpy(texel, &depths[value], size);
          else
            texel[0] = stencils[value];
          const UINT8 *got = bytes + fp.Offset + row * fp.Footprint.RowPitch + x * size;
          if (!(as_wanted = !memcmp(got, texel, size)) && name) {
            UINT32 word = 0;
            memcpy(&word, got, size < 4 ? size : 4);
            expect(
                false, "%s: subresource %u texel (%u,%u) begins with %08x, want what %s", name, sub + slice, x, y, word,
                value == Zero      ? "a new texture holds"
                : value == Written ? "the list wrote"
                                   : "the list before it wrote"
            );
          }
        }
    }
    readback->Unmap(0, nullptr);
    return true;
  };

  // writes a list's commands record
  auto resolves = [&](const ComPtr<ID3D12Resource> &from, DXGI_FORMAT format, UINT mip = 0) {
    return [=](List *list, ID3D12Resource *t) { list->ResolveSubresource(t, mip, from.Get(), 0, format); };
  };
  auto resolves_part = [&](const ComPtr<ID3D12Resource> &from, DXGI_FORMAT format) {
    return [=](List *list, ID3D12Resource *t) {
      D3D12_RECT from_rect = part;
      list->ResolveSubresourceRegion(t, 0, to_x, to_y, from.Get(), 0, &from_rect, format, D3D12_RESOLVE_MODE_AVERAGE);
    };
  };
  using Write = std::function<void(List *, ID3D12Resource *)>;
  auto predicated = [&](D3D12_PREDICATION_OP skips, Write write) {
    return [&, skips, write](List *list, ID3D12Resource *t) {
      list->SetPredication(predicate.Get(), 0, skips);
      write(list, t);
      list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    };
  };
  auto copies = [&](List *list, ID3D12Resource *t) { list->CopyResource(t, plain.Get()); };
  auto copies_part = [&](List *list, ID3D12Resource *t) {
    const D3D12_TEXTURE_COPY_LOCATION dst{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        src{plain.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_BOX box{UINT(part.left), UINT(part.top), 0, UINT(part.right), UINT(part.bottom), 1};
    list->CopyTextureRegion(&dst, to_x, to_y, 0, &src, &box);
  };
  // a render pass that draws to its target, which it begins and ends with these accesses
  auto pass = [&](List *list, ID3D12Resource *t, ID3D12PipelineState *state,
                  D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE begins, const D3D12_RENDER_PASS_ENDING_ACCESS &ends) {
    D3D12_RENDER_PASS_RENDER_TARGET_DESC desc{rtv_of(t), {begins}, ends};
    list->BeginRenderPass(1, &desc, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    draw(list, state);
    list->EndRenderPass();
  };
  auto clears_uav = [&](List *list, ID3D12Resource *t) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{rgba8, D3D12_UAV_DIMENSION_TEXTURE2D};
    for (auto &h : {uavs, visible})
      device->CreateUnorderedAccessView(t, nullptr, &view, h->GetCPUDescriptorHandleForHeapStart());
    ID3D12DescriptorHeap *heaps[] = {visible.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->ClearUnorderedAccessViewFloat(
        visible->GetGPUDescriptorHandleForHeapStart(), uavs->GetCPUDescriptorHandleForHeapStart(), t, colors[Written],
        1, &there
    );
  };
  // draws what a shader reads of it to `seen`
  auto shows = [&](List *list, ID3D12Resource *t) {
    auto cpu = visible->GetCPUDescriptorHandleForHeapStart();
    auto gpu = visible->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += view_step, gpu.ptr += view_step;
    device->CreateShaderResourceView(t, nullptr, cpu);
    ID3D12DescriptorHeap *heaps[] = {visible.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(root.Get());
    list->SetGraphicsRootDescriptorTable(0, gpu);
    auto rtv = rtv_of(seen.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    draw(list, reads.Get());
  };
  auto barrier = [](List *list, ID3D12Resource *t, D3D12_BARRIER_LAYOUT before, D3D12_BARRIER_LAYOUT after) {
    D3D12_TEXTURE_BARRIER texture{
        D3D12_BARRIER_SYNC_ALL,
        D3D12_BARRIER_SYNC_ALL,
        D3D12_BARRIER_ACCESS_COMMON,
        D3D12_BARRIER_ACCESS_COMMON,
        before,
        after,
        t,
        {0xffffffffu}
    };
    D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_TEXTURE, 1};
    group.pTextureBarriers = &texture;
    list->Barrier(1, &group);
  };
  auto uav_desc = target_desc(rgba8);
  uav_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  auto volume_desc = target_desc(rgba8, 1, 1, 2);
  volume_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  // the predicate's value is 0
  const auto skip = D3D12_PREDICATION_OP_EQUAL_ZERO, keep = D3D12_PREDICATION_OP_NOT_EQUAL_ZERO;
  const auto in_target = D3D12_BARRIER_LAYOUT_RENDER_TARGET, in_uav = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
             in_pixels = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, in_copied = D3D12_BARRIER_LAYOUT_COPY_SOURCE,
             in_none = D3D12_BARRIER_LAYOUT_UNDEFINED;

  struct Case {
    const char *name;
    D3D12_RESOURCE_DESC desc;
    // the state it is made in, and the one the lists leave it in
    D3D12_RESOURCE_STATES made, left;
    Write write;
    Want want;
    // it is read in `seen`, where the list showed it
    bool shown = false;
    // made in this layout, by CreateCommittedResource3
    bool enhanced = false;
    D3D12_BARRIER_LAYOUT layout = D3D12_BARRIER_LAYOUT_UNDEFINED;
  };
  // the library may reuse a released texture's memory once each queue is done with the work it had, which can be a
  // moment after the fence of that work: a list given to the queue later ends later
  auto given_back = [&] {
    for (auto &idle : {queue, second_queue})
      if (FAILED(own.begin()) || FAILED(submit(device.Get(), idle.Get(), own.list.Get())))
        return false;
    return true;
  };
  // fills a texture's memory and releases it, sees that the next texture of its description has it, and makes the
  // case's. memory that waited for seconds is the system's again, so a slow machine has some tries
  auto prepare = [&](const Case &c) {
    ComPtr<ID3D12Resource> texture;
    const auto writes = c.desc.Format == planes ? depth : target;
    bool reused = false;
    for (UINT tries = 0; tries < 5 && !reused; tries++)
      for (bool again : {false, true}) {
        auto filled = make(c.desc, writes, again ? D3D12_HEAP_FLAG_CREATE_NOT_ZEROED : D3D12_HEAP_FLAG_NONE);
        if (!filled)
          return texture;
        if (again) {
          if (!read(nullptr, filled.Get(), writes, all(Filled)))
            return texture;
          reused = as_wanted;
        } else {
          if (FAILED(own.begin()))
            return texture;
          clear(own.list.Get(), filled.Get(), Filled);
          if (FAILED(submit(device.Get(), queue.Get(), own.list.Get())))
            return texture;
        }
        filled.Reset();
        if (!given_back())
          return texture;
      }
    expect(reused, "%s: a released texture's memory was not used again, so the case shows nothing", c.name);
    if (c.enhanced) {
      D3D12_RESOURCE_DESC1 desc{};
      memcpy(&desc, &c.desc, sizeof(c.desc));
      device10->CreateCommittedResource3(
          &heap, D3D12_HEAP_FLAG_NONE, &desc, c.layout, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&texture)
      );
    } else
      texture = make(c.desc, c.made);
    return texture;
  };
  auto check = [&](const Case &c, const char *name, ID3D12Resource *texture) {
    return c.shown ? read(name, seen.Get(), target, c.want) : read(name, texture, c.left, c.want);
  };

  std::vector<Case> cases = {
      {"a resolve, RGBA8", target_desc(rgba8), resolve, resolve, resolves(from8, rgba8), all(Written)},
      {"a resolve, RGBA32F", target_desc(rgba32), resolve, resolve, resolves(from32, rgba32), all(Written)},
      {"a resolve of a rectangle, RGBA8", target_desc(rgba8), resolve, resolve, resolves_part(from8, rgba8),
       rect(Written, Zero)},
      {"a resolve of a rectangle, RGBA32F", target_desc(rgba32), resolve, resolve, resolves_part(from32, rgba32),
       rect(Written, Zero)},
      {"a resolve of a smaller texture", target_desc(rgba8), resolve, resolve,
       [&](List *list, ID3D12Resource *t) {
         list->ResolveSubresourceRegion(t, 0, 0, 0, small.Get(), 0, nullptr, rgba8, D3D12_RESOLVE_MODE_AVERAGE);
       },
       [](UINT, UINT x, UINT y) { return x < width / 2 && y < height / 2 ? Written : Zero; }},
      {"a resolve to the second mip", target_desc(rgba8, 1, 2), resolve, resolve, resolves(small, rgba8, 1),
       only(1, Written, Zero)},
      {"a decompression in place", target_desc(rgba8), resolve, resolve,
       [&](List *list, ID3D12Resource *t) {
         list->ResolveSubresourceRegion(t, 0, 0, 0, t, 0, nullptr, rgba8, D3D12_RESOLVE_MODE_DECOMPRESS);
       },
       all(Zero)},
      {"a resolve a render pass ends with", target_desc(rgba8), resolve, resolve,
       [&](List *list, ID3D12Resource *t) {
         const D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS sub{};
         D3D12_RENDER_PASS_ENDING_ACCESS ends{D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE};
         ends.Resolve = {from8.Get(), t, 1, &sub, rgba8, D3D12_RESOLVE_MODE_AVERAGE, TRUE};
         transition(list, from8.Get(), resolved, target);
         pass(list, from8.Get(), four_samples.Get(), D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE, ends);
         transition(list, from8.Get(), target, resolved);
       },
       all(Written)},
      {"a clear of a rectangle", target_desc(rgba8), target, target,
       [&](List *list, ID3D12Resource *t) { list->ClearRenderTargetView(rtv_of(t), colors[Written], 1, &there); },
       rect(Written, Zero)},
      {"a clear of the first mip", target_desc(rgba8, 1, 2), target, target,
       [&](List *list, ID3D12Resource *t) { list->ClearRenderTargetView(rtv_of(t), colors[Written], 0, nullptr); },
       only(0, Written, Zero)},
      {"a clear of the depth alone", target_desc(planes), depth, depth,
       [&](List *list, ID3D12Resource *t) {
         list->ClearDepthStencilView(dsv_of(t), D3D12_CLEAR_FLAG_DEPTH, depths[Written], 0, 0, nullptr);
       },
       only(0, Written, Zero)},
      {"a draw to the first mip", target_desc(rgba8, 1, 2), target, target,
       [&](List *list, ID3D12Resource *t) { draw_to(list, t); }, only(0, Written, Zero)},
      {"a draw to the first mip after one to another target", target_desc(rgba8, 1, 2), target, target,
       [&](List *list, ID3D12Resource *t) {
         draw_to(list, seen.Get());
         draw_to(list, t);
       },
       only(0, Written, Zero)},
      {"a draw to the second layer", target_desc(rgba8, 1, 1, 2), target, target,
       [&](List *list, ID3D12Resource *t) { draw_to(list, t, 0, 1); }, only(1, Written, Zero)},
      {"a draw to the second slice of a volume", volume_desc, target, target,
       [&](List *list, ID3D12Resource *t) { draw_to(list, t, 0, 1); }, only(1, Written, Zero)},
      {"a draw to the depth alone", target_desc(planes), depth, depth, draw_depth, only(0, Written, Zero)},
      {"a draw in a render pass that discards", target_desc(rgba8), target, target,
       [&](List *list, ID3D12Resource *t) {
         pass(
             list, t, one_sample.Get(), D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD,
             {D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE}
         );
       },
       all(Written)},
      {"an unordered access clear", uav_desc, uav, uav, clears_uav, rect(Written, Zero)},
      {"a copy a predicate keeps", target_desc(rgba8), copy, copy, predicated(keep, copies), all(Written)},
      {"a skipped copy", target_desc(rgba8), copy, copy, predicated(skip, copies), all(Zero)},
      {"a copy of a rectangle", target_desc(rgba8), copy, copy, copies_part, rect(Written, Zero)},
      {"a skipped copy of a rectangle", target_desc(rgba8), copy, copy, predicated(skip, copies_part), all(Zero)},
      {"a resolve a predicate keeps", target_desc(rgba8), resolve, resolve, predicated(keep, resolves(from8, rgba8)),
       all(Written)},
      {"a skipped resolve", target_desc(rgba8), resolve, resolve, predicated(skip, resolves(from8, rgba8)), all(Zero)},
      {"a multisampled target nothing wrote", target_desc(rgba8, samples), target, resolved,
       [&](List *list, ID3D12Resource *t) { transition(list, t, target, resolved); }, all(Zero)},
      {"a shader's read after a barrier", target_desc(rgba8), target, pixels,
       [&](List *list, ID3D12Resource *t) {
         transition(list, t, target, pixels);
         shows(list, t);
       },
       all(Zero), true},
      {"a shader's read in the state it is made in", target_desc(rgba8), pixels, pixels, shows, all(Zero), true},
      {"a shader's read from COMMON", target_desc(rgba8), common, common, shows, all(Zero), true},
  };
  if (device10) {
    cases.push_back(
        {"an unordered access clear after an enhanced barrier", uav_desc, common, copied,
         [&](List *list, ID3D12Resource *t) {
           barrier(list, t, in_target, in_uav);
           clears_uav(list, t);
           barrier(list, t, in_uav, in_copied);
         },
         rect(Written, Zero), false, true, in_target}
    );
    cases.push_back(
        {"an unordered access clear in the first layout", uav_desc, common, copied,
         [&](List *list, ID3D12Resource *t) {
           clears_uav(list, t);
           barrier(list, t, in_uav, in_copied);
         },
         rect(Written, Zero), false, true, in_uav}
    );
    for (auto layout : {in_target, in_none})
      cases.push_back(
          {layout == in_target ? "a shader's read after an enhanced barrier"
                               : "a shader's read after an enhanced barrier from no layout",
           target_desc(rgba8), common, common,
           [&, layout](List *list, ID3D12Resource *t) {
             barrier(list, t, layout, in_pixels);
             shows(list, t);
           },
           all(Zero), true, true, layout}
      );
    cases.push_back(
        {"a shader's read in the first layout", target_desc(rgba8), common, common, shows, all(Zero), true, true,
         in_pixels}
    );
  }
  for (auto &c : cases) {
    step("%s", c.name);
    auto texture = prepare(c);
    CHECK(texture ? S_OK : E_FAIL);
    CHECK(a.begin());
    c.write(a.list.Get(), texture.Get());
    // the read is in a list of its own: its barrier comes after what this one leaves
    CHECK(submit(device.Get(), queue.Get(), a.list.Get()));
    CHECK(check(c, c.name, texture.Get()) ? S_OK : E_FAIL);
  }

  // `write` is recorded first and runs after a list that clears all of the texture to Before and leaves it in the state
  // `made`, which `write` finds it in
  std::vector<Case> orders = {
      {"a barrier to unordered access", uav_desc, target, uav,
       [&](List *list, ID3D12Resource *t) { transition(list, t, target, uav); }, all(Before)},
      {"a barrier and a shader's read", target_desc(rgba8), target, pixels,
       [&](List *list, ID3D12Resource *t) {
         transition(list, t, target, pixels);
         shows(list, t);
       },
       all(Before), true},
      {"a resolve of a rectangle", target_desc(rgba8), resolve, resolve, resolves_part(from8, rgba8),
       rect(Written, Before)},
      {"a resolve from it", target_desc(rgba8, samples), resolved, resolved,
       [&](List *list, ID3D12Resource *t) {
         transition(list, seen.Get(), target, resolve);
         list->ResolveSubresource(seen.Get(), 0, t, 0, rgba8);
         transition(list, seen.Get(), resolve, target);
       },
       all(Before), true},
      {"a draw to the first mip", target_desc(rgba8, 1, 2), target, target,
       [&](List *list, ID3D12Resource *t) { draw_to(list, t); }, only(0, Written, Before)},
      {"a draw to the second layer", target_desc(rgba8, 1, 1, 2), target, target,
       [&](List *list, ID3D12Resource *t) { draw_to(list, t, 0, 1); }, only(1, Written, Before)},
      {"a draw to the depth alone", target_desc(planes), depth, depth, draw_depth, only(0, Written, Before)},
      {"a skipped copy", target_desc(rgba8), copy, copy, predicated(skip, copies), all(Before)},
      {"a copy of a rectangle", target_desc(rgba8), copy, copy, copies_part, rect(Written, Before)},
  };
  if (device10)
    orders.push_back(
        {"an enhanced barrier and a shader's read", target_desc(rgba8), common, common,
         [&](List *list, ID3D12Resource *t) {
           barrier(list, t, in_target, in_pixels);
           shows(list, t);
         },
         all(Before), true, true, in_target}
    );
  // a wait that ends the test, which a queue that never runs its work would hold up for good
  auto wait = [&](ID3D12Fence *fence, UINT64 value) {
    auto event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    const bool reached =
        SUCCEEDED(fence->SetEventOnCompletion(value, event)) && WaitForSingleObject(event, 20000) == WAIT_OBJECT_0;
    if (!reached) {
      printf("failed: the queues did not run their work in 20 s\n");
      fflush(stdout);
      TerminateProcess(GetCurrentProcess(), 1);
    }
    CloseHandle(event);
  };
  ComPtr<ID3D12Fence> turns, done;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&turns)));
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
  UINT64 turn = 0;
  const char *const ways[] = {"in one call", "in two calls", "on a queue that waits"};
  for (auto &c : orders)
    for (UINT way = 0; way < 3; way++) {
      const auto name = std::string(c.name) + ", recorded first and run second, " + ways[way];
      step("%s", name.c_str());
      const auto writes = c.desc.Format == planes ? depth : target;
      auto made = c;
      made.made = writes;
      auto texture = prepare(made);
      CHECK(texture ? S_OK : E_FAIL);
      CHECK(b.begin());
      c.write(b.list.Get(), texture.Get());
      CHECK(b.list->Close());
      CHECK(a.begin());
      clear(a.list.Get(), texture.Get(), Before);
      if (!c.enhanced && c.made != writes)
        transition(a.list.Get(), texture.Get(), writes, c.made);
      CHECK(a.list->Close());
      ID3D12CommandList *lists[] = {a.list.Get(), b.list.Get()};
      auto last = queue.Get();
      turn++;
      if (way == 0)
        queue->ExecuteCommandLists(2, lists);
      else if (way == 1) {
        queue->ExecuteCommandLists(1, lists);
        queue->ExecuteCommandLists(1, lists + 1);
      } else {
        last = second_queue.Get();
        CHECK(last->Wait(turns.Get(), turn));
        last->ExecuteCommandLists(1, lists + 1);
        // time for a queue that goes ahead of its Wait to do so
        Sleep(20);
        queue->ExecuteCommandLists(1, lists);
        CHECK(queue->Signal(turns.Get(), turn));
      }
      CHECK(last->Signal(done.Get(), turn));
      wait(done.Get(), turn);
      CHECK(check(c, name.c_str(), texture.Get()) ? S_OK : E_FAIL);
    }

  struct Lists {
    const char *name;
    D3D12_RESOURCE_DESC desc;
    std::function<HRESULT(ID3D12Resource *)> run;
    Want want;
    bool shown = false;
  };
  auto run = [&](ID3D12CommandQueue *on, std::vector<ID3D12CommandList *> lists) {
    on->ExecuteCommandLists(UINT(lists.size()), lists.data());
    HRESULT hr = on->Signal(done.Get(), ++turn);
    if (SUCCEEDED(hr))
      wait(done.Get(), turn);
    return hr;
  };
  const std::vector<Lists> several = {
      {"a list that runs twice", target_desc(rgba8, 1, 2),
       [&](ID3D12Resource *t) {
         HRESULT hr = b.begin();
         draw_to(b.list.Get(), t);
         if (FAILED(hr) || FAILED(hr = b.list->Close()) || FAILED(hr = run(queue.Get(), {b.list.Get()})) ||
             FAILED(hr = a.begin()))
           return hr;
         clear(a.list.Get(), t, Before);
         return FAILED(hr = a.list->Close()) || FAILED(hr = run(queue.Get(), {a.list.Get()}))
                    ? hr
                    : run(queue.Get(), {b.list.Get()});
       },
       only(0, Written, Before)},
      {"a list that is reset without having run", target_desc(rgba8),
       [&](ID3D12Resource *t) {
         HRESULT hr = b.begin();
         clear(b.list.Get(), t, Written);
         return FAILED(hr) || FAILED(hr = b.list->Close()) || FAILED(hr = b.begin()) ? hr : b.list->Close();
       },
       all(Zero)},
      {"a list on a queue that ends behind its Wait", target_desc(rgba8),
       [&](ID3D12Resource *t) {
         // released after the queue: a released fence ends its waits
         ComPtr<ID3D12Fence> never;
         ComPtr<ID3D12CommandQueue> ends;
         HRESULT hr = b.begin();
         clear(b.list.Get(), t, Written);
         if (FAILED(hr) || FAILED(hr = b.list->Close()) || FAILED(hr = a.begin()) || FAILED(hr = a.list->Close()) ||
             FAILED(hr = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&ends))) ||
             FAILED(hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&never))) ||
             FAILED(hr = ends->Wait(never.Get(), 1)))
           return hr;
         // the queue is at the first list when it ends, and has yet to look at the second
         ID3D12CommandList *lists[] = {b.list.Get(), a.list.Get()};
         ends->ExecuteCommandLists(1, lists);
         hr = ends->Signal(never.Get(), 2);
         ends->ExecuteCommandLists(1, lists + 1);
         Sleep(20);
         ends.Reset();
         return FAILED(hr) || FAILED(hr = a.begin()) ? hr : a.list->Close();
       },
       all(Zero)},
      {"a list that reads it before one of the same call clears it", target_desc(rgba8),
       [&](ID3D12Resource *t) {
         HRESULT hr = a.begin();
         if (FAILED(hr) || FAILED(hr = b.begin()))
           return hr;
         transition(a.list.Get(), t, target, pixels);
         shows(a.list.Get(), t);
         transition(a.list.Get(), t, pixels, target);
         clear(b.list.Get(), t, Before);
         return FAILED(hr = a.list->Close()) || FAILED(hr = b.list->Close())
                    ? hr
                    : run(queue.Get(), {a.list.Get(), b.list.Get()});
       },
       all(Zero), true},
      {"two lists of a call that each draw to a mip", target_desc(rgba8, 1, 3),
       [&](ID3D12Resource *t) {
         HRESULT hr = a.begin();
         if (FAILED(hr) || FAILED(hr = b.begin()))
           return hr;
         draw_to(a.list.Get(), t);
         draw_to(b.list.Get(), t, 1);
         return FAILED(hr = a.list->Close()) || FAILED(hr = b.list->Close())
                    ? hr
                    : run(queue.Get(), {a.list.Get(), b.list.Get()});
       },
       [](UINT sub, UINT, UINT) { return sub < 2 ? Written : Zero; }},
  };
  for (auto &l : several) {
    step("%s", l.name);
    const Case c{l.name, l.desc, target, target, nullptr, l.want, l.shown};
    auto texture = prepare(c);
    CHECK(texture ? S_OK : E_FAIL);
    CHECK(l.run(texture.Get()));
    CHECK(check(c, l.name, texture.Get()) ? S_OK : E_FAIL);
  }

  if (device10 && options12.RelaxedFormatCastingSupported) {
    step("a copy from a compressed texture whose blocks are a render target");
    constexpr UINT size = 2048, pitch = size / 4 * 8, bytes = pitch * (size / 4);
    const D3D12_RESOURCE_DESC1 desc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        0,
        size,
        size,
        1,
        1,
        DXGI_FORMAT_BC1_UNORM,
        {1, 0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
    };
    auto compressed = [&](D3D12_HEAP_FLAGS flags) {
      DXGI_FORMAT blocks = DXGI_FORMAT_R32G32_UINT;
      ComPtr<ID3D12Resource> texture;
      device10->CreateCommittedResource3(
          &heap, flags, &desc, D3D12_BARRIER_LAYOUT_COPY_DEST, nullptr, nullptr, 1, &blocks, IID_PPV_ARGS(&texture)
      );
      return texture;
    };
    auto filling = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(filling && readback ? S_OK : E_FAIL);
    CHECK(filling->Map(0, nullptr, &mapped));
    memset(mapped, 0x5a, bytes);
    filling->Unmap(0, nullptr);
    auto copied_with = [&](ID3D12Resource *memory, ID3D12Resource *texture, bool to_texture) {
      D3D12_TEXTURE_COPY_LOCATION linear{memory, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
          tiled{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      linear.PlacedFootprint = {0, {desc.Format, size, size, 1, pitch}};
      if (to_texture)
        own.list->CopyTextureRegion(&tiled, 0, 0, 0, &linear, nullptr);
      else
        own.list->CopyTextureRegion(&linear, 0, 0, 0, &tiled, nullptr);
      return submit(device.Get(), queue.Get(), own.list.Get());
    };
    // how many bytes of a new texture are not `value`
    auto others = [&](ID3D12Resource *texture, UINT8 value, UINT &count) {
      HRESULT hr = own.begin();
      if (FAILED(hr) || FAILED(hr = forget(readback.Get())))
        return hr;
      barrier(own.list.Get(), texture, D3D12_BARRIER_LAYOUT_COPY_DEST, in_copied);
      const UINT8 *got;
      if (FAILED(hr = copied_with(readback.Get(), texture, false)) ||
          FAILED(hr = readback->Map(0, nullptr, (void **)&got)))
        return hr;
      count = UINT(bytes - std::count(got, got + bytes, value));
      readback->Unmap(0, nullptr);
      return S_OK;
    };
    UINT wrong = 1;
    for (UINT tries = 0; tries < 5 && wrong; tries++) {
      auto filled = compressed(D3D12_HEAP_FLAG_CREATE_NOT_ZEROED);
      CHECK(filled ? own.begin() : E_FAIL);
      CHECK(copied_with(filling.Get(), filled.Get(), true));
      filled.Reset();
      CHECK(given_back() ? S_OK : E_FAIL);
      auto again = compressed(D3D12_HEAP_FLAG_CREATE_NOT_ZEROED);
      CHECK(again ? others(again.Get(), 0x5a, wrong) : E_FAIL);
      again.Reset();
      CHECK(given_back() ? S_OK : E_FAIL);
    }
    expect(!wrong, "a released texture's memory was not used again, so the case shows nothing");
    auto texture = compressed(D3D12_HEAP_FLAG_NONE);
    CHECK(texture ? others(texture.Get(), 0, wrong) : E_FAIL);
    expect(!wrong, "%u bytes of a new texture are not zero", wrong);
  } else
    printf("no relaxed format casting: the compressed texture's case is left out\n");

  step("the library's log");
  const auto path = std::string(directory) + "\\d3d12_reused_targets_d3d12.log";
  std::ifstream log(path);
  const std::string lines{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
  expect(!lines.empty(), "no log at %s", path.c_str());
  const auto error = lines.find("Reset while");
  expect(
      error == lines.npos, "an allocator was reset too early: %s",
      error == lines.npos ? "" : lines.substr(error, lines.find('\n', error) - error).c_str()
  );
  return verdict();
}
