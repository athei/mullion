// contract: a pixel shader with [earlydepthstencil] runs after the depth and stencil tests, once for each pixel with a
// sample that passes, and its stores to textures and typed buffers are there at every sample count (D3D11.3 16.12.1).
// an occlusion query counts the samples that pass those tests, also the ones of pixels the shader discards. a store
// past a view's size, slices or elements, or through a null view, changes nothing (22.4.9), also where the resource
// goes on.
//
// Metal drops the writes at more than one sample, and only R32 integer texels have an atomic store in place of one
// (docs/workarounds.md): what another format loses in a pipeline that tests, or whose shader discards, is not checked.
#include "d3d12_test.hpp"
#include <vector>

static const char hlsl[] = R"hlsl(
RWTexture2D<uint> texels : register(u0);
RWTexture2D<uint2> pairs : register(u1);
RWTexture2D<unorm float4> colors : register(u2);
RWBuffer<uint> elements : register(u3);
RWBuffer<uint2> pair_elements : register(u4);
RWByteAddressBuffer raw : register(u5);
RWTexture2DArray<uint> some_slices : register(u6);
RWTexture2D<uint> no_texture : register(u7);
RWBuffer<uint> no_buffer : register(u8);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
float4 draw(uint2 at) {
  uint index = at.y * WIDTH + at.x;
  texels[at] = index + 1;
  pairs[at] = uint2(index + 1, ~index);
  colors[at] = float4(1, 0, 1, 1);
  elements[index] = index + 1;
  pair_elements[index] = uint2(index + 1, ~index);
  raw.Store(index * 4, index + 1);
  some_slices[uint3(at, 0)] = index + 1;
  texels[at + uint2(WIDTH, 0)] = OUTSIDE;
  texels[at + uint2(0, HEIGHT)] = OUTSIDE;
  elements[index + WIDTH * HEIGHT] = OUTSIDE;
  some_slices[uint3(at + uint2(WIDTH, 0), 0)] = OUTSIDE;
  some_slices[uint3(at + uint2(0, HEIGHT), 0)] = OUTSIDE;
  some_slices[uint3(at, 2)] = OUTSIDE;
  no_texture[at] = OUTSIDE;
  no_buffer[index] = OUTSIDE;
  return 1;
}
[earlydepthstencil] float4 all(float4 pos : SV_Position) : SV_Target {
  return draw(uint2(pos.xy));
}
[earlydepthstencil] float4 half_kept(float4 pos : SV_Position) : SV_Target {
  if (uint(pos.y) & 1)
    discard;
  return draw(uint2(pos.xy));
}
// a loop that reads what the shader stores, and takes the same turns whatever it reads
[earlydepthstencil] float4 reads(float4 pos : SV_Position) : SV_Target {
  float4 color = draw(uint2(pos.xy));
  [loop] for (uint i = 0; i < 3; i++)
    color += texels[uint2(pos.xy) ^ i];
  return color;
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  // a row of the smaller texels is 256 bytes, the pitch a copy takes. each kind has room for the larger ones
  constexpr UINT width = 64, height = 16, pixels = width * height, kinds = 6, textures = 3;
  constexpr UINT64 part = pixels * 2 * sizeof(UINT);
  struct {
    const char *name;
    DXGI_FORMAT format;
    UINT words;
    bool atomic;
  } constexpr stores[kinds] = {
      {"R32_UINT texture", DXGI_FORMAT_R32_UINT, 1, true},
      {"R32G32_UINT texture", DXGI_FORMAT_R32G32_UINT, 2, false},
      {"R8G8B8A8_UNORM texture", DXGI_FORMAT_R8G8B8A8_UNORM, 1, false},
      {"R32_UINT buffer", DXGI_FORMAT_R32_UINT, 1, true},
      {"R32G32_UINT buffer", DXGI_FORMAT_R32G32_UINT, 2, false},
      {"raw buffer", DXGI_FORMAT_R32_UINT, 1, true},
  };
  // a texture of two mips and four slices: the shader has mip 1 of the middle two slices, as large as the others
  constexpr UINT mips = 2, slices = 4, subresources = mips * slices, viewed = 1 + 1 * mips;
  constexpr UINT64 larger = pixels * 4 * sizeof(UINT), some = kinds * part, count_at = some + subresources * larger;
  std::vector<std::string> defines = {
      "WIDTH=" + std::to_string(width), "HEIGHT=" + std::to_string(height), "OUTSIDE=0xdead"
  };
  auto vs = compiler.compile(hlsl, "vs", "vs", defines);
  std::string ps[3] = {compiler.compile(hlsl, "all", "ps", defines), compiler.compile(hlsl, "half_kept", "ps", defines),
                       compiler.compile(hlsl, "reads", "ps", defines)};
  if (!expect(!vs.empty() && !ps[0].empty() && !ps[1].empty() && !ps[2].empty(), "HLSL compiles"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  const D3D12_DESCRIPTOR_RANGE ranges[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kinds - 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, kinds, 0, kinds - 1}
  };
  D3D12_ROOT_PARAMETER params[2]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, params[0].DescriptorTable = {2, ranges};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, params[1].Descriptor.ShaderRegister = kinds - 1;
  auto rs = root_signature(device.Get(), {2, params});
  if (!expect(!!rs, "the root signature is made"))
    return verdict();

  const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  auto texture = [&](DXGI_FORMAT format, UINT samples, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, format, {samples, 0},
                                   D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> made;
    device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&made));
    return made;
  };
  const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> stored[kinds];
  bool made = true;
  for (UINT i = 0; i < kinds; i++) {
    stored[i] = i < textures
                    ? texture(stores[i].format, 1, uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    : buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, part, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, uav);
    made &= !!stored[i];
  }
  const D3D12_RESOURCE_DESC sliced_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width * 2, height * 2, slices, mips, DXGI_FORMAT_R32_UINT, {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN, uav
  };
  ComPtr<ID3D12Resource> sliced;
  device->CreateCommittedResource(
      &props, D3D12_HEAP_FLAG_NONE, &sliced_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&sliced)
  );
  auto readback = buffer(
      device.Get(), D3D12_HEAP_TYPE_READBACK, count_at + sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST
  );
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, larger, D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(made && sliced && readback && zeros, "the resources are made"))
    return verdict();
  void *mapped;
  CHECK(zeros->Map(0, nullptr, &mapped));
  memset(mapped, 0, larger);
  zeros->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> views, rtvs, dsvs;
  const D3D12_DESCRIPTOR_HEAP_DESC view_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kinds + 2,
                                             D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1}, dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  CHECK(device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  auto view = views->GetCPUDescriptorHandleForHeapStart();
  const UINT step_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  for (UINT i = 0; i < kinds - 1; i++, view.ptr += step_size) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{stores[i].format, D3D12_UAV_DIMENSION_BUFFER};
    desc.Buffer.NumElements = pixels;
    device->CreateUnorderedAccessView(stored[i].Get(), nullptr, i < textures ? nullptr : &desc, view);
  }
  D3D12_UNORDERED_ACCESS_VIEW_DESC other{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2DARRAY};
  other.Texture2DArray = {1, 1, 2};
  device->CreateUnorderedAccessView(sliced.Get(), nullptr, &other, view);
  view.ptr += step_size;
  other = {DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D};
  device->CreateUnorderedAccessView(nullptr, nullptr, &other, view);
  view.ptr += step_size;
  other = {DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
  other.Buffer.NumElements = pixels;
  device->CreateUnorderedAccessView(nullptr, nullptr, &other, view);
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();

  ComPtr<ID3D12QueryHeap> occlusion;
  const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&occlusion)));
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  enum { no_buffer, test_off, test_on, no_target, tests };
  const char *test_names[tests] = {"no depth buffer", "the depth test off", "a depth test", "no targets"};
  for (UINT samples = 1; samples <= 8; samples *= 2) {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{DXGI_FORMAT_R8G8B8A8_UNORM, samples};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)));
    if (!levels.NumQualityLevels)
      continue;
    auto target = texture(
        DXGI_FORMAT_R8G8B8A8_UNORM, samples, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET
    );
    auto depth = texture(
        DXGI_FORMAT_D32_FLOAT, samples, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE
    );
    if (!expect(target && depth, "the targets of %u samples are made", samples))
      return verdict();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    device->CreateDepthStencilView(depth.Get(), nullptr, dsv);

    for (UINT test = 0; test < tests; test++)
      for (UINT shader = 0; shader < std::size(ps); shader++) {
        const bool discards = shader == 1;
        // 2 is no forced sample count (D3D12_RASTERIZER_DESC)
        if (test == no_target && samples == 2)
          continue;
        step("%u samples, %s%s", samples, test_names[test],
             discards      ? ", every second row discarded"
             : shader == 2 ? ", a loop that reads"
                           : "");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rs.Get();
        desc.VS = bytecode(vs);
        desc.PS = bytecode(ps[shader]);
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
        desc.SampleMask = ~0u;
        desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState = {test == test_on, D3D12_DEPTH_WRITE_MASK_ZERO, D3D12_COMPARISON_FUNC_LESS};
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.DSVFormat = test == no_buffer ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc = {samples, 0};
        if (test == no_target) {
          desc.NumRenderTargets = 0;
          desc.RTVFormats[0] = desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
          desc.SampleDesc.Count = 1;
          desc.RasterizerState.ForcedSampleCount = samples;
        }
        ComPtr<ID3D12PipelineState> pipeline;
        CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));

        CHECK(forget(readback.Get()));
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator.Get(), nullptr));
        auto rows = [&](UINT kind, UINT64 offset) {
          return D3D12_PLACED_SUBRESOURCE_FOOTPRINT{
              offset, {stores[kind].format, width, height, 1, width * stores[kind].words * UINT(sizeof(UINT))}
          };
        };
        auto copy_sliced = [&](ID3D12Resource *memory, bool out, D3D12_RESOURCE_STATES state) {
          transition(list.Get(), sliced.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, state);
          for (UINT sub = 0; sub < subresources; sub++) {
            const UINT scale = sub % mips ? 1 : 2;
            D3D12_TEXTURE_COPY_LOCATION texel{sliced.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                word{memory, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            texel.SubresourceIndex = sub;
            word.PlacedFootprint = {
                out ? some + sub * larger : 0,
                {DXGI_FORMAT_R32_UINT, width * scale, height * scale, 1, width * scale * UINT(sizeof(UINT))}
            };
            list->CopyTextureRegion(out ? &word : &texel, 0, 0, 0, out ? &texel : &word, nullptr);
          }
          transition(list.Get(), sliced.Get(), state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        copy_sliced(zeros.Get(), false, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT i = 0; i < kinds; i++) {
          transition(
              list.Get(), stored[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST
          );
          if (i < textures) {
            D3D12_TEXTURE_COPY_LOCATION to{stored[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                from{zeros.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            from.PlacedFootprint = rows(i, 0);
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          } else {
            list->CopyBufferRegion(stored[i].Get(), 0, zeros.Get(), 0, part);
          }
          transition(
              list.Get(), stored[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS
          );
        }
        // the draw is at 0.5: the left half passes
        const D3D12_RECT right{width / 2, 0, width, height}, scissor{0, 0, width, height};
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 1, &right);
        list->OMSetRenderTargets(
            test == no_target ? 0 : 1, &rtv, FALSE, test == no_buffer || test == no_target ? nullptr : &dsv
        );
        const D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRootSignature(rs.Get());
        list->SetDescriptorHeaps(1, views.GetAddressOf());
        list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
        list->SetGraphicsRootUnorderedAccessView(1, stored[kinds - 1]->GetGPUVirtualAddress());
        list->SetPipelineState(pipeline.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->BeginQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
        list->DrawInstanced(3, 1, 0, 0);
        list->EndQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
        list->ResolveQueryData(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, readback.Get(), count_at);
        copy_sliced(readback.Get(), true, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT i = 0; i < kinds; i++) {
          transition(
              list.Get(), stored[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE
          );
          if (i < textures) {
            D3D12_TEXTURE_COPY_LOCATION from{stored[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.PlacedFootprint = rows(i, i * part);
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          } else {
            list->CopyBufferRegion(readback.Get(), i * part, stored[i].Get(), 0, part);
          }
          transition(
              list.Get(), stored[i].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS
          );
        }
        CHECK(submit(device.Get(), queue.Get(), list.Get()));

        CHECK(readback->Map(0, nullptr, &mapped));
        auto runs = [&](UINT at) {
          return (test != test_on || at % width < width / 2) && !(discards && at / width & 1);
        };
        for (UINT i = 0; i < kinds; i++) {
          if (!stores[i].atomic && samples > 1 && (test == test_on || discards))
            continue;
          auto got = (const UINT *)((const char *)mapped + i * part);
          UINT lost = 0, extra = 0;
          std::string first;
          for (UINT at = 0; at < pixels; at++) {
            bool same = true;
            for (UINT word = 0; word < stores[i].words; word++) {
              UINT want = i == 2 ? 0xffff00ffu : word ? ~at : at + 1;
              UINT is = got[at * stores[i].words + word];
              if (is == (runs(at) ? want : 0))
                continue;
              same = false;
              if (first.empty())
                first = "word " + std::to_string(word) + " of texel " + std::to_string(at) + " is " + std::to_string(is);
            }
            (runs(at) ? lost : extra) += !same;
          }
          expect(
              !lost && !extra, "%s: %u stores wrong, %u where none runs, %s", stores[i].name, lost, extra, first.c_str()
          );
        }
        UINT wrong = 0, outside = 0, behind = 0;
        for (UINT sub = 0; sub < subresources; sub++) {
          auto got = (const UINT *)((const char *)mapped + some + sub * larger);
          for (UINT at = 0; at < (sub % mips ? pixels : pixels * 4); at++)
            sub == viewed ? wrong += got[at] != (runs(at) ? at + 1 : 0) : outside += got[at] != 0;
        }
        expect(!wrong && !outside, "a view of a mip and two slices: %u texels wrong, %u outside of it", wrong, outside);
        for (UINT at = pixels; at < pixels * 2; at++)
          behind += ((const UINT *)((const char *)mapped + 3 * part))[at] != 0;
        expect(!behind, "R32_UINT buffer: %u words wrong behind the view", behind);
        UINT64 counted;
        memcpy(&counted, (const char *)mapped + count_at, sizeof(counted));
        // Direct3D does not say what a query counts without a target
        const UINT64 passed = UINT64(pixels) * samples / (test == test_on ? 2 : 1);
        expect(test == no_target || counted == passed, "the query counts %llu samples, want %llu", counted, passed);
        readback->Unmap(0, nullptr);
      }
  }
  return verdict();
}
