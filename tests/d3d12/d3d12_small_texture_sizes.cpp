// contract: a texture small enough to be placed at 4KB ("Textures with UNKNOWN layout without MSAA and without
// render-target nor depth-stencil flags may be created with 4KB Alignment", Microsoft Learn, D3D12_RESOURCE_DESC,
// Alignment) takes no more memory than its texels' bytes, twice those with mip levels, at 4KB alignment, and no more
// than those rounded up to 64KB at the default alignment: the bounds of vkd3d-proton's
// test_suballocate_small_textures_size, "tuned so native implementations pass". a 64KB texture placed by the default
// alignment thus takes 64KB, not 128KB. the test bounds arrays of up to 16 slices; a larger one is placed and read
// without a bound on its size. textures of each size are placed back to back in a heap that ends where the
// last does ("The HeapOffset must be a multiple of the resource's alignment", CreatePlacedResource), and each then
// holds what was copied into it once all were written, so none lies over another or past the heap.
#include "d3d12_test.hpp"
#include <limits>

int
main(int, char **) {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  struct Case {
    DXGI_FORMAT format;
    UINT64 width;
    UINT height;
    UINT16 layers;
    UINT16 levels;
    UINT bytes; // per texel
  };
  // single slices of 64KB, the bounds' edge, and less, with and without mip levels; arrays only at the default
  // alignment, where native drivers and Metal both pad a slice to an alignment of their own. the last texture of each
  // heap is one a texture made larger than its allocation would not fit after. the arrays of 16 and 64 slices of 64KB
  // lie on either side of the most memory Mullion makes a small texture uncompressed for (2MB)
  const Case cases[] = {
      {DXGI_FORMAT_R8G8_UNORM, 256, 128, 1, 1, 2},        {DXGI_FORMAT_R8G8B8A8_UNORM, 128, 128, 1, 1, 4},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, 128, 64, 1, 1, 8}, {DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 64, 1, 7, 16},
      {DXGI_FORMAT_R8G8_UINT, 128, 128, 1, 1, 2},         {DXGI_FORMAT_R8_UNORM, 256, 256, 1, 9, 1},
      {DXGI_FORMAT_R16G16_FLOAT, 128, 128, 3, 8, 4},      {DXGI_FORMAT_R8G8B8A8_UNORM, 128, 128, 16, 1, 4},
      {DXGI_FORMAT_R8G8B8A8_UNORM, 128, 128, 64, 1, 4},   {DXGI_FORMAT_R8G8_UNORM, 256, 128, 2, 1, 2},
  };
  const UINT count = UINT(std::size(cases));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  for (UINT64 alignment :
       {UINT64(D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT), UINT64(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)}) {
    const bool small = alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    step("the allocation of each texture at %llu bytes alignment", alignment);
    D3D12_RESOURCE_DESC descs[count];
    UINT64 offsets[count], end = 0;
    UINT placed = 0;
    for (UINT i = 0; i < count; i++) {
      auto &c = cases[i];
      if (small && c.layers > 1)
        continue;
      auto &desc = descs[placed];
      const UINT64 asked = small ? alignment : 0;
      desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, asked, c.width, c.height, c.layers, c.levels, c.format, {1, 0}};
      UINT64 bound = c.width * c.height * c.bytes * c.layers * (c.levels > 1 ? 2 : 1);
      if (!small)
        bound = (bound + alignment - 1) / alignment * alignment;
      auto info = device->GetResourceAllocationInfo(0, 1, &desc);
      if (!expect(
              info.SizeInBytes != std::numeric_limits<UINT64>::max() && info.Alignment == alignment &&
                  info.SizeInBytes && !(info.SizeInBytes % info.Alignment),
              "texture %u: %llu bytes at alignment %llu, want a multiple of %llu at %llu", i, info.SizeInBytes,
              info.Alignment, alignment, alignment
          ))
        return verdict();
      expect(
          c.layers > 16 || info.SizeInBytes <= bound,
          "texture %u (format %u, %llux%u, %u layers, %u levels): %llu bytes, want %llu at most", i, c.format, c.width,
          c.height, c.layers, c.levels, info.SizeInBytes, bound
      );
      offsets[placed++] = end;
      end += info.SizeInBytes;
    }

    step("the textures placed back to back at %llu bytes alignment", alignment);
    // the heap ends where the last texture does: one larger than its allocation is refused
    D3D12_HEAP_DESC heap_desc{
        end,
        {D3D12_HEAP_TYPE_DEFAULT},
        D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
        D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
    };
    ComPtr<ID3D12Heap> heap;
    CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));
    ComPtr<ID3D12Resource> textures[count];
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints[count];
    std::vector<UINT> rows[count];
    std::vector<UINT64> row_bytes[count];
    UINT64 bytes = 0;
    for (UINT i = 0; i < placed; i++) {
      HRESULT hr = device->CreatePlacedResource(
          heap.Get(), offsets[i], &descs[i], D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&textures[i])
      );
      if (!expect(hr == S_OK, "texture %u at %llu of %llu: %08lx", i, offsets[i], heap_desc.SizeInBytes, hr))
        return verdict();
      UINT subresources = descs[i].MipLevels * descs[i].DepthOrArraySize;
      footprints[i].resize(subresources);
      rows[i].resize(subresources);
      row_bytes[i].resize(subresources);
      UINT64 total;
      device->GetCopyableFootprints(
          &descs[i], 0, subresources, bytes, footprints[i].data(), rows[i].data(), row_bytes[i].data(), &total
      );
      bytes = (bytes + total + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT *
              D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    }

    step("each texture written, then each read, at %llu bytes alignment", alignment);
    // byte `at` of row `row` of subresource `s` of texture `i`: no two rows alike
    auto byte = [](UINT i, UINT s, UINT64 row, UINT64 at) {
      return UINT8(i * 37 + s * 101 + row * 13 + at * 7 + (at >> 8) + 1);
    };
    auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!expect(upload && readback, "buffers of %llu bytes", bytes))
      return verdict();
    UINT8 *data;
    CHECK(upload->Map(0, nullptr, (void **)&data));
    for (UINT i = 0; i < placed; i++)
      for (UINT s = 0; s < footprints[i].size(); s++)
        for (UINT64 row = 0; row < rows[i][s]; row++)
          for (UINT64 at = 0; at < row_bytes[i][s]; at++)
            data[footprints[i][s].Offset + row * footprints[i][s].Footprint.RowPitch + at] = byte(i, s, row, at);
    upload->Unmap(0, nullptr);
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    for (UINT i = 0; i < placed; i++)
      for (UINT s = 0; s < footprints[i].size(); s++) {
        D3D12_TEXTURE_COPY_LOCATION to{
            textures[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = s}
        },
            from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprints[i][s]}};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      }
    for (UINT i = 0; i < placed; i++) {
      transition(list.Get(), textures[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
      for (UINT s = 0; s < footprints[i].size(); s++) {
        D3D12_TEXTURE_COPY_LOCATION from{
            textures[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = s}
        },
            to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprints[i][s]}};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      }
    }
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    CHECK(readback->Map(0, nullptr, (void **)&data));
    for (UINT i = 0; i < placed; i++) {
      UINT64 wrong = 0;
      UINT first_s = 0;
      UINT64 first_row = 0, first_at = 0;
      for (UINT s = 0; s < footprints[i].size(); s++)
        for (UINT64 row = 0; row < rows[i][s]; row++)
          for (UINT64 at = 0; at < row_bytes[i][s]; at++)
            if (data[footprints[i][s].Offset + row * footprints[i][s].Footprint.RowPitch + at] != byte(i, s, row, at) &&
                !wrong++)
              first_s = s, first_row = row, first_at = at;
      expect(
          !wrong,
          "texture %u at %llu: %llu bytes are not what was copied into it, the first in subresource %u, row %llu at %llu",
          i, offsets[i], wrong, first_s, first_row, first_at
      );
    }
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
