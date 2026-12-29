// contract: a reserved texture with every tile mapped keeps what is copied into each of its mips, the packed ones
// too, and a shader reads the same from it as from a committed texture with the same contents. a tile that is not
// mapped reads 0 (D3D12_TILED_RESOURCES_TIER_2). Metal (macOS 27.3, placement sparse tier 2) writes some mips of a
// sparse block compressed texture elsewhere than a shader reads them, where a side is some blocks more than a power of
// two: CONTROL Resonant's window interiors, 2048x1080 BC6H and BC7, glowed magenta and yellow. where the wrong place
// lies in the tail the copy back is right and only the shader reads something else (BC1 256x2052), and the mip can be
// one before the tail (BC3 2060x4096). a texture of a single block with more than one mip reads 0 (BC1 4x4). Mullion
// makes such a texture an ordinary one (MTLD3D12Device::SparseTailHolds), and no other: the shapes that stay sparse
// read 0 from a tile that is unmapped, which an ordinary one does not. each shape maps all its tiles, standard and
// packed, takes a copy into every mip, each mip its own bytes, and is compared by a shader and copied out whole. the
// packed tiles are then mapped to other heap tiles and filled again, as a game streaming the texture does
#include "d3d12_test.hpp"
#include <algorithm>
#include <vector>

static const char hlsl[] = R"hlsl(
Texture2D<float4> reserved : register(t0);
Texture2D<float4> committed : register(t1);
RWByteAddressBuffer wrong : register(u0);
cbuffer Mip : register(b0) { uint mip, width, height, unmapped; };
[numthreads(8, 8, 1)] void cs(uint3 p : SV_DispatchThreadID) {
  if (p.x >= width || p.y >= height) return;
  float4 got = reserved.Load(int3(p.xy, mip));
  // some block compressed formats have no alpha, which then reads 1 from a tile that is not mapped too
  bool differs = unmapped ? any(got.rgb != 0) : any(asuint(got) != asuint(committed.Load(int3(p.xy, mip))));
  if (differs) wrong.InterlockedAdd(4 * mip, 1);
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cs = compiler.compile(hlsl, "cs", "cs");
  if (cs.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
  if (options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_2) {
    printf("skipped: tiled resources tier %d\n", options.TiledResourcesTier);
    return 77;
  }
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2};
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}
  };
  params[0].DescriptorTable = {1, &range};
  params[2].Constants = {0, 0, 4};
  auto root = root_signature(device.Get(), {3, params});
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{root.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)));
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  ComPtr<ID3D12DescriptorHeap> views;
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  const UINT64 counts_bytes = D3D12_REQ_MIP_LEVELS * sizeof(UINT);
  auto counts = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, counts_bytes, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, counts_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto counts_back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, counts_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  UINT *wrong_texels;
  void *zero;
  CHECK(zeros->Map(0, nullptr, &zero));
  memset(zero, 0, counts_bytes);
  CHECK(counts_back->Map(0, nullptr, (void **)&wrong_texels));
  auto run = [&]() {
    HRESULT hr = submit(device.Get(), queue.Get(), list.Get());
    return FAILED(hr) || FAILED(hr = allocator->Reset()) ? hr : list->Reset(allocator.Get(), nullptr);
  };

  static const struct {
    DXGI_FORMAT format;
    UINT width, height, mips;
    bool sparse;
    const char *name;
  } shapes[] = {
      // the shapes Metal misplaces mips of, all their mips (0) or as many as named
      {DXGI_FORMAT_BC6H_UF16, 2048, 1080, 0, false, "BC6H 2048x1080"},
      {DXGI_FORMAT_BC7_UNORM, 1920, 1080, 0, false, "BC7 1920x1080"},
      {DXGI_FORMAT_BC7_UNORM_SRGB, 2048, 1056, 0, false, "BC7_SRGB 2048x1056"},
      {DXGI_FORMAT_BC6H_UF16, 1024, 540, 0, false, "BC6H 1024x540"},
      {DXGI_FORMAT_BC1_UNORM, 2048, 1080, 0, false, "BC1 2048x1080"},
      {DXGI_FORMAT_BC1_UNORM, 260, 260, 0, false, "BC1 260x260"},
      {DXGI_FORMAT_BC7_UNORM, 260, 260, 0, false, "BC7 260x260"},
      {DXGI_FORMAT_BC1_UNORM, 256, 2052, 0, false, "BC1 256x2052"},
      {DXGI_FORMAT_BC7_UNORM, 256, 2052, 0, false, "BC7 256x2052"},
      {DXGI_FORMAT_BC3_UNORM, 2060, 4096, 5, false, "BC3 2060x4096 to the last mip before the tail"},
      // a single block with more than one mip, which is not resident
      {DXGI_FORMAT_BC1_UNORM, 4, 4, 2, false, "BC1 4x4 with 2 mips"},
      {DXGI_FORMAT_BC7_UNORM, 4, 4, 2, false, "BC7 4x4 with 2 mips"},
      {DXGI_FORMAT_BC1_UNORM, 4, 4, 0, false, "BC1 4x4"},
      // and ones it keeps, which stay sparse
      {DXGI_FORMAT_BC7_UNORM, 2048, 1024, 0, true, "BC7 2048x1024"},
      {DXGI_FORMAT_BC1_UNORM, 1024, 1024, 0, true, "BC1 1024x1024"},
      {DXGI_FORMAT_BC7_UNORM, 1024, 1024, 0, true, "BC7 1024x1024"},
      {DXGI_FORMAT_BC3_UNORM, 2060, 4096, 4, true, "BC3 2060x4096 without that mip"},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, 2048, 1080, 0, true, "RGBA16F 2048x1080"},
  };
  const UINT64 tile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
  unsigned failures = 0;
  for (auto &shape : shapes) {
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                             0,
                             shape.width,
                             shape.height,
                             1,
                             UINT16(shape.mips),
                             shape.format,
                             {1, 0},
                             D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE};
    ComPtr<ID3D12Resource> texture, committed;
    CHECK(device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)));
    desc = texture->GetDesc();
    UINT total = 0;
    D3D12_PACKED_MIP_INFO packed{};
    D3D12_TILE_SHAPE tile_shape{};
    device->GetResourceTiling(texture.Get(), &total, &packed, &tile_shape, nullptr, 0, nullptr);
    if (!packed.NumPackedMips && !shape.mips) {
      printf("%s: no packed mips, which this tests\n", shape.name);
      failures++;
      continue;
    }
    // every tile, then the packed ones again at heap tiles of their own
    ComPtr<ID3D12Heap> heap;
    D3D12_HEAP_DESC heap_desc{(total + packed.NumTilesForPackedMips) * tile, {D3D12_HEAP_TYPE_DEFAULT}, 0,
                              D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES};
    CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));
    D3D12_TILED_RESOURCE_COORDINATE origin{};
    D3D12_TILE_REGION_SIZE region{total};
    UINT offset = 0;
    queue->UpdateTileMappings(texture.Get(), 1, &origin, &region, heap.Get(), 1, nullptr, &offset, &total,
                              D3D12_TILE_MAPPING_FLAG_NONE);

    UINT mips = desc.MipLevels;
    D3D12_HEAP_PROPERTIES memory{D3D12_HEAP_TYPE_DEFAULT};
    auto committed_desc = desc;
    committed_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    CHECK(device->CreateCommittedResource(
        &memory, D3D12_HEAP_FLAG_NONE, &committed_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&committed)
    ));
    auto view = views->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(texture.Get(), nullptr, view);
    view.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device->CreateShaderResourceView(committed.Get(), nullptr, view);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(mips);
    std::vector<UINT> rows(mips);
    std::vector<UINT64> row_bytes(mips);
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, mips, 0, footprints.data(), rows.data(), row_bytes.data(), &bytes);
    auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    unsigned char *in, *out;
    CHECK(upload->Map(0, nullptr, (void **)&in));
    CHECK(readback->Map(0, nullptr, (void **)&out));

    // records a shader's count of the texels of `mip` up to `width` x `height` that differ from the committed
    // texture's, or, of an unmapped tile's, from 0
    auto compare = [&](UINT mip, UINT width, UINT height, bool unmapped) {
      const UINT constants[] = {mip, width, height, unmapped};
      list->SetComputeRoot32BitConstants(2, 4, constants, 0);
      list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    };
    auto begin_compare = [&]() {
      list->CopyBufferRegion(counts.Get(), 0, zeros.Get(), 0, counts_bytes);
      transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      ID3D12DescriptorHeap *heaps[] = {views.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(root.Get());
      list->SetPipelineState(pso.Get());
      list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
      list->SetComputeRootUnorderedAccessView(1, counts->GetGPUVirtualAddress());
    };
    auto end_compare = [&]() {
      transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyBufferRegion(counts_back.Get(), 0, counts.Get(), 0, counts_bytes);
      transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    };

    // fills every mip, each byte its mip's and its place's, `round` apart from the last fill; then compares them in a
    // shader and copies all out
    auto fill_and_check = [&](unsigned round, const char *when) {
      auto value = [&](UINT mip, UINT row, UINT64 i) {
        return (unsigned char)(0x11 * (mip + 1) + 7 * round + row * 29 + i * 13);
      };
      for (UINT mip = 0; mip < mips; mip++)
        for (UINT row = 0; row < rows[mip]; row++)
          for (UINT64 i = 0; i < row_bytes[mip]; i++)
            in[footprints[mip].Offset + row * footprints[mip].Footprint.RowPitch + i] = value(mip, row, i);
      for (UINT mip = 0; mip < mips; mip++) {
        D3D12_TEXTURE_COPY_LOCATION to{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.SubresourceIndex = mip;
        D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = footprints[mip];
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        to.pResource = committed.Get();
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      }
      const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
      transition(list.Get(), committed.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
      begin_compare();
      for (UINT mip = 0; mip < mips; mip++)
        compare(mip, std::max(shape.width >> mip, 1u), std::max(shape.height >> mip, 1u), false);
      end_compare();
      transition(list.Get(), committed.Get(), read, D3D12_RESOURCE_STATE_COPY_DEST);
      transition(list.Get(), texture.Get(), read, D3D12_RESOURCE_STATE_COPY_SOURCE);
      for (UINT mip = 0; mip < mips; mip++) {
        D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = footprints[mip];
        D3D12_TEXTURE_COPY_LOCATION from{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = mip;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      }
      transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      CHECK(run());
      for (UINT mip = 0; mip < mips; mip++) {
        UINT64 wrong = 0, first = 0;
        unsigned char want = 0;
        for (UINT row = 0; row < rows[mip]; row++)
          for (UINT64 i = 0; i < row_bytes[mip]; i++) {
            auto at = footprints[mip].Offset + row * footprints[mip].Footprint.RowPitch + i;
            if (out[at] != value(mip, row, i) && !wrong++)
              first = at, want = value(mip, row, i);
          }
        if (wrong) {
          failures++;
          printf(
              "%s, %s: mip %u (%s) has %llu of %llu bytes wrong, first %#x, want %#x\n", shape.name, when, mip,
              mip < packed.NumStandardMips ? "standard" : "packed", (unsigned long long)wrong,
              (unsigned long long)(rows[mip] * row_bytes[mip]), out[first], want
          );
        }
        if (wrong_texels[mip]) {
          failures++;
          printf(
              "%s, %s: a shader reads %u texels of mip %u (%s) otherwise than from a committed texture\n", shape.name,
              when, wrong_texels[mip], mip, mip < packed.NumStandardMips ? "standard" : "packed"
          );
        }
      }
      return 0;
    };
    if (fill_and_check(0, "every tile mapped"))
      return 1;
    // the packed tiles moved to other heap tiles: their contents are undefined until filled again
    if (packed.NumPackedMips) {
      D3D12_TILED_RESOURCE_COORDINATE tail{0, 0, 0, packed.NumStandardMips};
      D3D12_TILE_REGION_SIZE tail_region{packed.NumTilesForPackedMips};
      UINT tail_offset = total, tail_count = packed.NumTilesForPackedMips;
      queue->UpdateTileMappings(
          texture.Get(), 1, &tail, &tail_region, heap.Get(), 1, nullptr, &tail_offset, &tail_count,
          D3D12_TILE_MAPPING_FLAG_NONE
      );
      if (fill_and_check(1, "packed tiles remapped"))
        return 1;
    }
    if (shape.sparse && packed.NumStandardMips) {
      D3D12_TILE_REGION_SIZE one{1};
      const D3D12_TILE_RANGE_FLAGS none = D3D12_TILE_RANGE_FLAG_NULL;
      const UINT one_tile = 1;
      queue->UpdateTileMappings(
          texture.Get(), 1, &origin, &one, nullptr, 1, &none, nullptr, &one_tile, D3D12_TILE_MAPPING_FLAG_NONE
      );
      transition(
          list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
      );
      begin_compare();
      compare(
          0, std::min(tile_shape.WidthInTexels, shape.width), std::min(tile_shape.HeightInTexels, shape.height), true
      );
      end_compare();
      CHECK(run());
      if (wrong_texels[0]) {
        failures++;
        printf("%s: %u texels of an unmapped tile are not 0: the texture is not sparse\n", shape.name, wrong_texels[0]);
      }
    }
    printf("%s: %u mips, %u standard, %u packed in %u tiles\n", shape.name, mips, packed.NumStandardMips,
           packed.NumPackedMips, packed.NumTilesForPackedMips);
  }
  printf("%s: %u wrong mips\n", failures ? "failed" : "passed", failures);
  return failures != 0;
}
