// contract: an undeclared color output leaves its target unchanged, and an unbound output is discarded, without
// changing another slot. "If a given o# register has no components declared for output then the RenderTarget at
// that output slot is not modified regardless of any other settings (such as write masks or blend modes)."
// (D3D11.3 16.9.1). "If a Stage-to-Memory interface outputs more Elements or components within Elements than there
// are destination memory bindings to accommodate, the extra data is discarded." (4.4.3.3).
// each pixel is one binding mask against one pipeline mask and variant, from D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT.
// every target starts with its own value; additive blending adds only the outputs with valid, bound RTV slots.
// each mask alternates pipelines with different values. full lists rotate the shader output mask by one slot on
// the first draw, so formats and outputs vary independently. each binding row is submitted separately; queries
// count the draws with no attachments too: dropping those draws cannot satisfy the pixel checks alone. a stencil
// target increments once only where the pipeline names it and it is bound: "Increment the stencil value by 1,
// and clamp the result." (Microsoft Learn, D3D12_STENCIL_OP_INCR_SAT).
// and Mullion's own, on a GPU of Metal 4: what a pass has besides the targets a pipeline writes takes no Metal pipeline
// of its own, as titles bind targets their pipelines do not write, and each Metal pipeline takes a compile
#include "d3d12_test.hpp"
#include "../../src/winemetal/winemetal.h"
#include <bit>
#include <cmath>

static const char vertex[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
)hlsl";

template <typename Call>
static Call
bridge_call(const char *name) {
  return reinterpret_cast<Call>(GetProcAddress(GetModuleHandleA("mullionmetal.dll"), name));
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const UINT slots = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT, masks = 1u << slots, variants = 2;
  const UINT width = masks * variants;
  auto vs = compiler.compile(vertex, "vs", "vs");
  if (!expect(!vs.empty(), "vertex HLSL did not compile"))
    return verdict();
  std::vector<std::string> shaders(masks * variants);
  for (UINT shader = 0; shader < shaders.size(); shader++) {
    UINT mask = shader % masks, value = shader / masks + 1;
    step("compile output mask %#x, value multiplier %u", mask, value);
    std::string fields, writes;
    for (UINT slot = 0; slot < slots; slot++)
      if (mask & (1u << slot)) {
        auto name = std::to_string(slot);
        fields += "float c" + name + " : SV_Target" + name + "; ";
        writes += "o.c" + name + " = " + std::to_string((slot + 1) * value) + "; ";
      }
    auto text = mask ? "struct O {" + fields + "}; O ps() { O o;" + writes + "return o; }" : "void ps() {}";
    shaders[shader] = compiler.compile("PROGRAM", "ps", "ps", {"PROGRAM=" + text});
    if (!expect(!shaders[shader].empty(), "pixel HLSL did not compile, mask %#x, multiplier %u", mask, value))
      return verdict();
  }

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {});
  if (!expect(rs != nullptr, "root signature"))
    return verdict();
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  const DXGI_FORMAT format = DXGI_FORMAT_R32_FLOAT;
  ComPtr<ID3D12Resource> targets[slots];
  D3D12_RESOURCE_DESC texture{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, masks, 1, 1, format, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, slots + 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  D3D12_CPU_DESCRIPTOR_HANDLE handles[slots + 1];
  for (UINT slot = 0; slot <= slots; slot++) {
    handles[slot] = rtvs->GetCPUDescriptorHandleForHeapStart();
    handles[slot].ptr += slot * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (slot < slots) {
      CHECK(device->CreateCommittedResource(
          &heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
          IID_PPV_ARGS(&targets[slot])
      ));
      device->CreateRenderTargetView(targets[slot].Get(), nullptr, handles[slot]);
    } else {
      D3D12_RENDER_TARGET_VIEW_DESC null_desc{format, D3D12_RTV_DIMENSION_TEXTURE2D};
      device->CreateRenderTargetView(nullptr, &null_desc, handles[slot]);
    }
  }
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT at;
  UINT64 bytes;
  device->GetCopyableFootprints(&texture, 0, 1, 0, &at, nullptr, nullptr, &bytes);
  auto depth_desc = texture;
  depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
  depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  ComPtr<ID3D12Resource> depth;
  ComPtr<ID3D12DescriptorHeap> dsvs;
  D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                        nullptr, IID_PPV_ARGS(&depth)));
  auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT stencil_at;
  UINT64 stencil_bytes;
  device->GetCopyableFootprints(&depth_desc, 1, 1, 0, &stencil_at, nullptr, nullptr, &stencil_bytes);
  auto stencil = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, stencil_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto counts = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(readback && counts && stencil, "readback buffers"))
    return verdict();
  ComPtr<ID3D12QueryHeap> query;
  D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&query)));

  auto pass_targets = [&](UINT bound, UINT count, bool depth_bound) {
    D3D12_CPU_DESCRIPTOR_HANDLE bound_handles[slots];
    for (UINT slot = 0; slot < slots; slot++)
      bound_handles[slot] = handles[bound & (1u << slot) ? slot : slots];
    list->OMSetRenderTargets(count, bound_handles, FALSE, depth_bound ? &dsv : nullptr);
  };

  auto writes = [&](UINT mask, const std::string &ps, const std::vector<DXGI_FORMAT> &formats, UINT samples,
                    ComPtr<ID3D12PipelineState> &pipeline) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
    desc.NumRenderTargets = std::bit_width(mask);
    for (UINT slot = 0; slot < desc.NumRenderTargets; slot++)
      if (mask & (1u << slot))
        desc.RTVFormats[slot] = formats[slot];
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.DSVFormat = depth_desc.Format;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleDesc = {samples, 0};
    return device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
  };
  // draws into columns of `half` pixels, the left one or the right
  auto begin = [&](ID3D12PipelineState *pipeline, LONG right = 0, LONG half = 1) {
    list->SetGraphicsRootSignature(rs.Get());
    list->SetPipelineState(pipeline);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0, 0, 2.f * half, 2.f * half, 0, 1};
    const D3D12_RECT rect{right * half, 0, (right + 1) * half, 2 * half};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &rect);
  };

  bool mapped = false;
  if (GetModuleHandleA("mullionmetal.dll")) {
    auto devices = bridge_call<decltype(&WMTCopyAllDevices)>("WMTCopyAllDevices")();
    auto metal = bridge_call<decltype(&NSArray_object)>("NSArray_object")(devices, 0);
    mapped = bridge_call<decltype(&MTLDevice_supportsFamily)>("MTLDevice_supportsFamily")(metal, WMTGPUFamilyMetal4);
    bridge_call<decltype(&NSObject_release)>("NSObject_release")(devices);
  }
  // the Metal pipelines made since the last call
  auto made = [&] {
    static WMTDiagCall calls[WMTUnixCallCount];
    UINT64 count = 0;
    bridge_call<decltype(&WMTDiagTakeCalls)>("WMTDiagTakeCalls")(calls, std::size(calls));
    for (auto &one : calls)
      if (one.name && (!strcmp(one.name, "MTLDevice_newRenderPipelineState") ||
                       !strcmp(one.name, "MTLDevice_newMeshRenderPipelineState")))
        count += one.count;
    return count;
  };
  if (mapped) {
    bridge_call<decltype(&WMTDiagTimeCalls)>("WMTDiagTimeCalls")();
    const std::vector<DXGI_FORMAT> formats(slots, format);
    ComPtr<ID3D12PipelineState> every;
    CHECK(writes(masks - 1, shaders[masks - 1], formats, 1, every));
    // a pass for each set of targets with and without the depth stencil buffer. the pipeline of every target begins it,
    // as a pass has the targets its first pipeline writes, and `then` draws in the same pass
    auto passes = [&](ID3D12PipelineState *then) {
      for (UINT pass = 0; pass < 2 * masks; pass++) {
        pass_targets(pass % masks, slots, pass / masks);
        list->SetPipelineState(every.Get());
        list->DrawInstanced(3, 1, 0, 0);
        if (then) {
          list->SetPipelineState(then);
          list->DrawInstanced(3, 1, 0, 0);
        }
      }
    };
    for (UINT mask : {0x00u, 0x15u, masks - 1}) {
      step("the Metal pipelines of one pipeline that writes targets %#x", mask);
      ComPtr<ID3D12PipelineState> pipeline;
      CHECK(writes(mask, shaders[mask], formats, 1, pipeline));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), pipeline.Get()));
      begin(pipeline.Get());
      // its own pass first, run to its end: a compile thread makes the Metal pipeline of that one for the create call
      pass_targets(mask, slots, true);
      list->DrawInstanced(3, 1, 0, 0);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), pipeline.Get()));
      begin(pipeline.Get());
      // and all of the other pipeline's
      passes(nullptr);
      made();
      passes(pipeline.Get());
      auto count = made();
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      UINT sets = 1u << std::popcount(mask);
      expect(
          count == sets, "%llu Metal pipelines for %u passes, want one for each of %u sets of targets %#x", count,
          2 * masks, sets, mask
      );
    }
    // the sweep below draws with 512 pipelines in three modes: one Metal pipeline for each of its passes takes minutes
    if (trace::wrong)
      return verdict();
  }

  // pipelines that write the first target of passes with one more and with two more, and of which Metal is told more
  // than the shaders and the targets. the geometry shader's is a mesh pipeline
  enum Kind { Coverage, DualSource, Geometry };
  for (auto kind : {Coverage, DualSource, Geometry}) {
    const char *names[] = {"alpha to coverage", "dual source blending", "a geometry shader"};
    step("%s in passes with targets the pipeline does not write", names[kind]);
    static const char hlsl[] = R"hlsl(
struct P { float4 at : SV_Position; };
[maxvertexcount(3)] void gs(triangle P v[3], inout TriangleStream<P> s) {
  for (uint i = 0; i < 3; i++)
    s.Append(v[i]);
}
struct Three { float4 c0 : SV_Target0; float4 c1 : SV_Target1; float4 c2 : SV_Target2; };
Three ps_every() { Three o; o.c0 = o.c1 = o.c2 = float4(0.2, 0.2, 0.2, 0.2); return o; }
float4 ps_coverage(float4 at : SV_Position) : SV_Target { return float4(0.6, 0.6, 0.6, at.y < 32 ? 1 : 0); }
struct Two { float4 color : SV_Target0; float4 factor : SV_Target1; };
Two ps_two() { Two o; o.color = float4(0.6, 0.6, 0.6, 0.6); o.factor = float4(1, 0, 1, 0); return o; }
float4 ps_one() : SV_Target { return float4(0.6, 0.6, 0.6, 0.6); }
)hlsl";
    const char *entries[] = {"ps_coverage", "ps_two", "ps_one"};
    const UINT half = 32, count = 3, samples = kind == Coverage ? 4 : 1;
    auto every_ps = compiler.compile(hlsl, "ps_every", "ps"), ps = compiler.compile(hlsl, entries[kind], "ps"),
         gs = compiler.compile(hlsl, "gs", "gs");
    if (!expect(!every_ps.empty() && !ps.empty() && !gs.empty(), "HLSL did not compile"))
      return verdict();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(every_ps)};
    desc.NumRenderTargets = count;
    for (UINT slot = 0; slot < count; slot++)
      desc.RTVFormats[slot] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleDesc = {samples, 0};
    ComPtr<ID3D12PipelineState> every, one;
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&every)));
    desc.PS = bytecode(ps);
    desc.NumRenderTargets = 1;
    desc.RTVFormats[1] = desc.RTVFormats[2] = DXGI_FORMAT_UNKNOWN;
    if (kind == Geometry)
      desc.GS = bytecode(gs);
    desc.BlendState.AlphaToCoverageEnable = kind == Coverage;
    if (kind == DualSource) {
      auto &blend = desc.BlendState.RenderTarget[0];
      blend.BlendEnable = TRUE;
      blend.SrcBlend = D3D12_BLEND_SRC1_COLOR;
      blend.DestBlend = D3D12_BLEND_INV_SRC1_COLOR;
      blend.SrcBlendAlpha = D3D12_BLEND_SRC1_ALPHA;
      blend.DestBlendAlpha = D3D12_BLEND_INV_SRC1_ALPHA;
      blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&one)));

    auto target = texture;
    target.Width = target.Height = 2 * half;
    target.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D12DescriptorHeap> kind_rtvs;
    CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&kind_rtvs)));
    ComPtr<ID3D12Resource> drawn[count], resolved[count];
    D3D12_CPU_DESCRIPTOR_HANDLE drawn_handles[count];
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    for (UINT slot = 0; slot < count; slot++) {
      target.SampleDesc.Count = samples;
      CHECK(device->CreateCommittedResource(
          &heap, D3D12_HEAP_FLAG_NONE, &target, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&drawn[slot])
      ));
      target.SampleDesc.Count = 1;
      if (samples > 1)
        CHECK(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &target, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
            IID_PPV_ARGS(&resolved[slot])
        ));
      drawn_handles[slot] = kind_rtvs->GetCPUDescriptorHandleForHeapStart();
      drawn_handles[slot].ptr += handles[slot].ptr - handles[0].ptr;
      device->CreateRenderTargetView(drawn[slot].Get(), nullptr, drawn_handles[slot]);
      const float clear[4] = {};
      list->ClearRenderTargetView(drawn_handles[slot], clear, 0, nullptr);
    }
    // the left half in a pass of the first two targets, the right in one of all three. the pipeline of every target
    // begins each, as a pass has the targets its first pipeline writes
    auto draw_passes = [&](ID3D12PipelineState *then) {
      for (UINT right = 0; right < 2; right++) {
        list->OMSetRenderTargets(count - 1 + right, drawn_handles, FALSE, nullptr);
        begin(every.Get(), right, half);
        list->DrawInstanced(3, 1, 0, 0);
        if (then) {
          begin(then, right, half);
          list->DrawInstanced(3, 1, 0, 0);
        }
      }
    };
    // what the create calls and the other pipeline take first, as above
    begin(one.Get(), 0, half);
    list->OMSetRenderTargets(1, drawn_handles, FALSE, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    draw_passes(nullptr);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    if (mapped)
      made();
    draw_passes(one.Get());
    if (mapped) {
      auto pipelines = made();
      expect(pipelines == 1, "%llu Metal pipelines for both passes, want 1", pipelines);
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT place;
    UINT64 size;
    device->GetCopyableFootprints(&target, 0, 1, 0, &place, nullptr, nullptr, &size);
    const UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
                 stride = (size + alignment - 1) / alignment * alignment;
    auto result = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, count * stride, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(forget(result.Get()));
    for (UINT slot = 0; slot < count; slot++) {
      auto source = drawn[slot].Get();
      auto state = D3D12_RESOURCE_STATE_RENDER_TARGET;
      if (samples > 1) {
        transition(list.Get(), source, state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        list->ResolveSubresource(resolved[slot].Get(), 0, source, 0, target.Format);
        source = resolved[slot].Get();
        state = D3D12_RESOURCE_STATE_RESOLVE_DEST;
      }
      transition(list.Get(), source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
          to{result.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      to.PlacedFootprint = place;
      to.PlacedFootprint.Offset = slot * stride;
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    const uint8_t *got;
    CHECK(result->Map(0, nullptr, (void **)&got));
    // 0.2 and 0.6 of 255
    const UINT before = 51, after = 153;
    for (UINT slot = 0; slot < count; slot++) {
      bool ok = true;
      for (UINT i = 0; i < 4 * half * half * 4 && ok; i++) {
        const UINT channel = i % 4, x = i / 4 % (2 * half), y = i / 4 / (2 * half);
        UINT want = before;
        if (slot == 2 && x < half)
          want = 0;
        else if (!slot && kind == Coverage && y < half)
          want = channel == 3 ? 255 : after;
        else if (!slot && (kind == Geometry || (kind == DualSource && channel % 2 == 0)))
          want = after;
        const UINT value = got[slot * stride + y * place.Footprint.RowPitch + x * 4 + channel];
        ok = expect(value == want, "slot %u at %u,%u channel %u: %u, want %u", slot, x, y, channel, value, want);
      }
    }
    result->Unmap(0, nullptr);
  }

  // the bytes of a channel and the channels of the float formats below
  auto layout = [](DXGI_FORMAT one) -> std::pair<UINT, UINT> {
    switch (one) {
    case DXGI_FORMAT_R16_FLOAT:
      return {2, 1};
    case DXGI_FORMAT_R16G16_FLOAT:
      return {2, 2};
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
      return {2, 4};
    case DXGI_FORMAT_R32_FLOAT:
      return {4, 1};
    case DXGI_FORMAT_R32G32_FLOAT:
      return {4, 2};
    default:
      return {4, 4};
    }
  };
  // a pass may have pipelines that leave out its targets only up to 64 bytes of color a sample and 128 a pixel, and a
  // tile takes more than the texels for targets of mixed formats: passes of that size, and larger ones. each channel of
  // each sample has a value of its own, as Apple GPUs hold equal samples of a pixel once
  struct Pass {
    UINT samples;
    std::vector<DXGI_FORMAT> formats;
  };
  const auto r16 = DXGI_FORMAT_R16_FLOAT, r32 = DXGI_FORMAT_R32_FLOAT, rg16 = DXGI_FORMAT_R16G16_FLOAT,
             rg32 = DXGI_FORMAT_R32G32_FLOAT, rgba16 = DXGI_FORMAT_R16G16B16A16_FLOAT,
             rgba32 = DXGI_FORMAT_R32G32B32A32_FLOAT;
  const Pass passes[] = {
      // at the limit
      {1, {rgba32, rgba32, rgba32, rgba32}},
      {1, {r16, rgba32, rg16, rg32, r32, rgba16, r16}},
      {2, {rg16, r16, rg32, r32, rgba16, r16, r32, rg32}},
      {4, {rgba16, rgba16, rgba16, rgba16}},
      {4, {r16, rg32, r32, rgba16}},
      {8, {rgba16, rgba16}},
      {8, {r16, rg32}},
      // over it, the first two not by the sum of their texels, which is 128 bytes a pixel
      {4, {r16, r32, rg32, r32, r16, r16, rg32, r16}},
      {8, {r16, r32, r16, r32, rg16}},
      {1, {rgba32, rgba32, rgba32, rgba32, rgba32, rgba32, rgba32, rgba32}},
      {8, {r32, r32, r32, r32, r32, r32, r32, r32}},
      {8, {rgba16, rgba16, rgba16, rgba16, rgba16, rgba16, rgba16, rgba16}},
  };
  for (auto &[samples, formats] : passes) {
    const UINT count = formats.size();
    std::string names;
    UINT pixel = 0;
    bool supported = true;
    for (auto one : formats) {
      auto [channel_bytes, channels] = layout(one);
      names += " " + std::to_string(channel_bytes * channels);
      pixel += channel_bytes * channels * samples;
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{one, samples};
      CHECK(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)));
      supported &= levels.NumQualityLevels != 0;
    }
    step("a pass of %u bytes a pixel: %u samples, targets of%s", pixel, samples, names.c_str());
    if (!supported) {
      printf("not run: the device has no such targets\n");
      continue;
    }
    const UINT half = 64, all = (1u << count) - 1, few = (1u << count / 2) - 1;
    ComPtr<ID3D12PipelineState> every, some;
    auto sampled = [&](UINT targets, UINT value) {
      std::string text = "struct O {";
      for (UINT slot = 0; slot < targets; slot++)
        text += "float4 c" + std::to_string(slot) + " : SV_Target" + std::to_string(slot) + "; ";
      text += "}; O ps(uint s : SV_SampleIndex) { O o; float4 v = float4(1, 2, 3, 4) * (s + 1) * " +
              std::to_string(value) + "; ";
      for (UINT slot = 0; slot < targets; slot++)
        text += "o.c" + std::to_string(slot) + " = v * " + std::to_string(slot + 1) + "; ";
      return compiler.compile("PROGRAM", "ps", "ps", {"PROGRAM=" + text + "return o; }"});
    };
    auto every_ps = sampled(count, 1), some_ps = sampled(count / 2, 2);
    if (!expect(!every_ps.empty() && !some_ps.empty(), "pixel HLSL of a value a sample did not compile"))
      return verdict();
    CHECK(writes(all, every_ps, formats, samples, every));
    CHECK(writes(few, some_ps, formats, samples, some));
    auto desc = texture;
    desc.Width = desc.Height = 2 * half;
    ComPtr<ID3D12DescriptorHeap> sized_rtvs;
    CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&sized_rtvs)));
    ComPtr<ID3D12Resource> sized[slots], resolved[slots];
    D3D12_CPU_DESCRIPTOR_HANDLE sized_handles[slots];
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    for (UINT slot = 0; slot < count; slot++) {
      desc.Format = formats[slot];
      desc.SampleDesc.Count = samples;
      CHECK(device->CreateCommittedResource(
          &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&sized[slot])
      ));
      desc.SampleDesc.Count = 1;
      if (samples > 1)
        CHECK(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
            IID_PPV_ARGS(&resolved[slot])
        ));
      sized_handles[slot] = sized_rtvs->GetCPUDescriptorHandleForHeapStart();
      sized_handles[slot].ptr += handles[slot].ptr - handles[0].ptr;
      device->CreateRenderTargetView(sized[slot].Get(), nullptr, sized_handles[slot]);
      const float clear[4] = {};
      list->ClearRenderTargetView(sized_handles[slot], clear, 0, nullptr);
    }
    // the left half in a pass with a target fewer than its pipeline, the right in one another pipeline draws a part of
    begin(every.Get(), 0, half);
    list->OMSetRenderTargets(count - 1, sized_handles, FALSE, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    begin(every.Get(), 1, half);
    list->OMSetRenderTargets(count, sized_handles, FALSE, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    begin(some.Get(), 1, half);
    list->DrawInstanced(3, 1, 0, 0);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT places[slots];
    UINT64 result_bytes = 0;
    for (UINT slot = 0; slot < count; slot++) {
      desc.Format = formats[slot];
      UINT64 size;
      device->GetCopyableFootprints(&desc, 0, 1, result_bytes, &places[slot], nullptr, nullptr, &size);
      const UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
      result_bytes = (result_bytes + size + alignment - 1) / alignment * alignment;
    }
    auto result = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, result_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(forget(result.Get()));
    for (UINT slot = 0; slot < count; slot++) {
      auto source = sized[slot].Get();
      auto state = D3D12_RESOURCE_STATE_RENDER_TARGET;
      if (samples > 1) {
        transition(list.Get(), source, state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        list->ResolveSubresource(resolved[slot].Get(), 0, source, 0, formats[slot]);
        source = resolved[slot].Get();
        state = D3D12_RESOURCE_STATE_RESOLVE_DEST;
      }
      transition(list.Get(), source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
          to{result.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      to.PlacedFootprint = places[slot];
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    const char *got;
    CHECK(result->Map(0, nullptr, (void **)&got));
    for (UINT slot = 0; slot < count; slot++) {
      auto [channel_bytes, channels] = layout(formats[slot]);
      UINT differ = 0, at_x = 0, at_y = 0, at_channel = 0;
      float first = 0, first_want = 0;
      for (UINT i = 0; i < 4 * half * half * channels; i++) {
        const UINT channel = i % channels, x = i / channels % (2 * half), y = i / channels / (2 * half);
        auto stored =
            got + places[slot].Offset + y * places[slot].Footprint.RowPitch + (x * channels + channel) * channel_bytes;
        const UINT drawn = x < half ? slot < count - 1 : slot < count / 2 ? 2 : 1;
        // the mean of the values of the samples, which are 1 to `samples` times that of the first
        const float want = drawn * (slot + 1) * (channel + 1) * (samples + 1) / 2.f;
        float value;
        if (channel_bytes == 2) {
          uint16_t bits;
          memcpy(&bits, stored, sizeof(bits));
          value = bits ? std::ldexp(1 + (bits & 0x3ff) / 1024.f, (bits >> 10) - 15) : 0;
        } else {
          memcpy(&value, stored, sizeof(value));
        }
        if (value != want && !differ++)
          first = value, first_want = want, at_x = x, at_y = y, at_channel = channel;
      }
      expect(
          !differ, "slot %u: %u channels differ, the first at %u,%u channel %u: %g, want %g", slot, differ, at_x, at_y,
          at_channel, first, first_want
      );
    }
    result->Unmap(0, nullptr);
  }

  for (UINT mode = 0; mode < 3; mode++) {
    bool full = mode != 0;
    const char *name = !full ? "compact" : mode == 2 ? "full with alternating stencil" : "full";
    step("%s slot lists: create pipelines", name);
    std::vector<ComPtr<ID3D12PipelineState>> pipelines(masks * variants);
    for (UINT pipeline = 0; pipeline < pipelines.size(); pipeline++) {
      UINT mask = pipeline / variants, variant = pipeline % variants;
      UINT outputs = full && !variant ? ((mask << 1) | (mask >> (slots - 1))) & (masks - 1) : mask;
      step("%s lists, create pipeline %#x, variant %u, outputs %#x", name, mask, variant, outputs);
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(shaders[variant * masks + outputs])};
      desc.BlendState.IndependentBlendEnable = TRUE;
      for (UINT slot = 0; slot < slots; slot++) {
        if (mask & (1u << slot)) {
          desc.NumRenderTargets = slot + 1;
          desc.RTVFormats[slot] = format;
        }
        auto &blend = desc.BlendState.RenderTarget[slot];
        blend.BlendEnable = TRUE;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.SrcBlend = blend.SrcBlendAlpha = blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ONE;
      }
      if (full)
        desc.NumRenderTargets = slots;
      desc.SampleMask = ~0u;
      desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      desc.SampleDesc = {1, 0};
      if (!variant) {
        desc.DSVFormat = depth_desc.Format;
        desc.DepthStencilState.StencilEnable = TRUE;
        desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_INCR_SAT,
                                            D3D12_COMPARISON_FUNC_ALWAYS};
        desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
      }
      CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[pipeline])));
    }
    const D3D12_VIEWPORT viewport{0, 0, float(width), float(masks), 0, 1};
    for (UINT bound = 0; bound < masks; bound++) {
      bool depth_bound = mode == 2 && (bound & 1);
      step("%s lists, bound %#x, %s pipeline order", name, bound, full ? "descending" : "ascending");
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      if (!bound) {
        CHECK(forget(counts.Get()));
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0, 0, 0, nullptr);
        for (UINT slot = 0; slot < slots; slot++) {
          const float clear[4] = {float((slot + 1) * (masks + 1))};
          list->ClearRenderTargetView(handles[slot], clear, 0, nullptr);
        }
      }
      list->SetGraphicsRootSignature(rs.Get());
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->RSSetViewports(1, &viewport);
      pass_targets(bound, full ? slots : std::bit_width(bound), depth_bound);
      if (!bound)
        list->BeginQuery(query.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
      for (UINT draw = 0; draw < masks; draw++) {
        UINT mask = full ? masks - draw - 1 : draw;
        for (UINT variant = 0; variant < variants; variant++) {
          UINT x = mask * variants + variant;
          const D3D12_RECT rect{LONG(x), LONG(bound), LONG(x + 1), LONG(bound + 1)};
          list->RSSetScissorRects(1, &rect);
          list->SetPipelineState(pipelines[mask * variants + variant].Get());
          list->DrawInstanced(3, 1, 0, 0);
        }
      }
      if (!bound) {
        list->EndQuery(query.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
        list->ResolveQueryData(query.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, counts.Get(), 0);
      }
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      if (!bound) {
        const UINT64 *samples;
        CHECK(counts->Map(0, nullptr, (void **)&samples));
        expect(*samples == masks * variants, "%s lists, attachment-free draws: %llu samples, want %u",
               name, *samples, masks * variants);
        counts->Unmap(0, nullptr);
      }
    }

    for (UINT slot = 0; slot <= slots; slot++) {
      bool stencil_slot = slot == slots;
      auto target = stencil_slot ? depth.Get() : targets[slot].Get();
      auto result = stencil_slot ? stencil.Get() : readback.Get();
      auto footprint = stencil_slot ? stencil_at : at;
      auto state = stencil_slot ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      CHECK(forget(result));
      transition(list.Get(), target, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                                       {.SubresourceIndex = UINT(stencil_slot)}},
          to{result, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprint}};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      transition(list.Get(), target, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      const char *got;
      CHECK(result->Map(0, nullptr, (void **)&got));
      for (UINT bound = 0; bound < masks; bound++) {
        step("%s lists, read bound %#x, slot %u", name, bound, slot);
        for (UINT x = 0; x < width; x++) {
          UINT mask = x / variants, variant = x % variants;
          float value;
          auto pixel = got + footprint.Offset + bound * footprint.Footprint.RowPitch;
          if (stencil_slot)
            value = uint8_t(pixel[x]);
          else
            memcpy(&value, pixel + x * sizeof(value), sizeof(value));
          UINT outputs = full ? ((mask << 1) | (mask >> (slots - 1))) & (masks - 1) : mask;
          float want = (slot + 1) * (masks + 1);
          if (stencil_slot)
            want = mode == 2 && (bound & 1) && !variant;
          else if (bound & mask & (variant ? mask : outputs) & (1u << slot))
            want += (slot + 1) * (variant + 1);
          if (!expect(value == want, "%s lists, bound %#x, pipeline %#x, variant %u, slot %u: %g, want %g",
                      name, bound, mask, variant, slot, value, want)) {
            result->Unmap(0, nullptr);
            return verdict();
          }
        }
      }
      result->Unmap(0, nullptr);
    }
  }
  return verdict();
}
