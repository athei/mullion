// contract: a committed render target or depth stencil texture made without D3D12_HEAP_FLAG_CREATE_NOT_ZEROED starts
// zeroed ("By default, committed resources and heaps are almost always zeroed upon creation", D3D12_HEAP_FLAGS), and a
// clear writes the subresources and planes it names and nothing else (ClearDepthStencilView: "D3D12_CLEAR_FLAGS ...
// which parts of the buffer to clear"; ClearRenderTargetView of a view of one mip). so after a clear of part of such a
// texture, the part cleared holds the clear's value and the rest holds zero, whatever texture of the same description
// was released before it. each case first makes, fills and releases a texture of the description, then makes it again
// and clears part of it:
// - a D32_FLOAT_S8X24_UINT depth stencil texture, its depth alone and then its stencil alone;
// - an R8G8B8A8_UNORM render target of two mips, the first mip alone.
// the textures are of more than a MiB each.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_flags
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-cleardepthstencilview
#include "d3d12_test.hpp"
#include <functional>
#include <vector>

static constexpr UINT width = 640, height = 480;

int
main() {
  ComPtr<ID3D12Device> device;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  const UINT rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  auto rtv = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{rtvs->GetCPUDescriptorHandleForHeapStart().ptr + i * rtv_step};
  };
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};

  const D3D12_RESOURCE_DESC depth_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      width,
      height,
      1,
      1,
      DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
  };
  const D3D12_RESOURCE_DESC color_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      width,
      height,
      1,
      2,
      DXGI_FORMAT_R8G8B8A8_UNORM,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  const float color_a[4] = {1, 0, 1, 1}, color_b[4] = {0, 1, 0, 1};

  // the case: the texture's description, the state it is made in, the clears that fill the first texture, those of
  // the second, and what each subresource of the second holds after them (as the 4 or 1 bytes of each texel)
  struct Case {
    const char *name;
    const D3D12_RESOURCE_DESC *desc;
    D3D12_RESOURCE_STATES state;
    std::function<void(ID3D12Resource *)> fill, clear;
    std::vector<uint32_t> want;
  };
  auto dsv_of = [&](ID3D12Resource *texture) { device->CreateDepthStencilView(texture, nullptr, dsv); };
  auto rtv_of = [&](ID3D12Resource *texture, UINT mip) {
    D3D12_RENDER_TARGET_VIEW_DESC view{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
    view.Texture2D.MipSlice = mip;
    device->CreateRenderTargetView(texture, &view, rtv(mip));
  };
  const float half = 0.5f;
  const uint32_t one_bits = 0x3f800000u, green = 0xff00ff00u;
  Case cases[] = {
      {"depth alone",
       &depth_desc,
       D3D12_RESOURCE_STATE_DEPTH_WRITE,
       [&](ID3D12Resource *t) {
         dsv_of(t);
         list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, half, 0x5a, 0, nullptr);
       },
       [&](ID3D12Resource *t) {
         dsv_of(t);
         list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
       },
       {one_bits, 0}},
      {"stencil alone",
       &depth_desc,
       D3D12_RESOURCE_STATE_DEPTH_WRITE,
       [&](ID3D12Resource *t) {
         dsv_of(t);
         list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, half, 0x5a, 0, nullptr);
       },
       [&](ID3D12Resource *t) {
         dsv_of(t);
         list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_STENCIL, 0, 0x33, 0, nullptr);
       },
       {0, 0x33}},
      {"the first mip alone",
       &color_desc,
       D3D12_RESOURCE_STATE_RENDER_TARGET,
       [&](ID3D12Resource *t) {
         for (UINT mip = 0; mip < 2; mip++) {
           rtv_of(t, mip);
           list->ClearRenderTargetView(rtv(mip), color_a, 0, nullptr);
         }
       },
       [&](ID3D12Resource *t) {
         rtv_of(t, 0);
         list->ClearRenderTargetView(rtv(0), color_b, 0, nullptr);
       },
       {green, 0}},
  };

  for (auto &c : cases) {
    step("%s: fill and release a texture", c.name);
    {
      ComPtr<ID3D12Resource> first;
      CHECK(
          device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, c.desc, c.state, nullptr, IID_PPV_ARGS(&first))
      );
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      c.fill(first.Get());
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
    }
    step("%s: make it again and clear part of it", c.name);
    ComPtr<ID3D12Resource> texture;
    CHECK(
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, c.desc, c.state, nullptr, IID_PPV_ARGS(&texture))
    );
    const UINT subs = (UINT)c.want.size();
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(subs);
    std::vector<UINT> rows(subs);
    std::vector<UINT64> row_sizes(subs);
    UINT64 total = 0;
    device->GetCopyableFootprints(c.desc, 0, subs, 0, footprints.data(), rows.data(), row_sizes.data(), &total);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    c.clear(texture.Get());
    transition(list.Get(), texture.Get(), c.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT sub = 0; sub < subs; sub++) {
      D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      dst.PlacedFootprint = footprints[sub];
      D3D12_TEXTURE_COPY_LOCATION src{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      src.SubresourceIndex = sub;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    const uint8_t *bytes;
    CHECK(readback->Map(0, nullptr, (void **)&bytes));
    for (UINT sub = 0; sub < subs; sub++) {
      const auto &fp = footprints[sub];
      const UINT texel = UINT(row_sizes[sub] / fp.Footprint.Width);
      bool ok = true;
      for (UINT y = 0; y < fp.Footprint.Height && ok; y++)
        for (UINT x = 0; x < fp.Footprint.Width && ok; x++) {
          uint32_t got = 0;
          memcpy(&got, bytes + fp.Offset + y * fp.Footprint.RowPitch + x * texel, texel);
          ok = expect(
              got == c.want[sub], "%s: subresource %u texel (%u,%u) is %08x, want %08x", c.name, sub, x, y, got,
              c.want[sub]
          );
        }
    }
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
