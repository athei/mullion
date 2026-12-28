// contract: draws over a whole target whose pixels each do one 64-bit atomic, on an element of their own or all on one,
// finish, and each element holds the sum of what was added. an atomic is one step that returns what the memory held
// (D3D11.3 22.17.24 imm_atomic_iadd, there for 32 bits; shader model 6.6 has 64-bit ones on RWBuffer<uint64_t> and
// RWTexture2D<uint64_t>).
// https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_Int64_and_Float_Atomics.html
// Metal has no such add, so those that return a value, and all on a texture, take locks from a table that is smaller
// than the largest target: pixels far apart can share one, and Metal ends a pixel shader that waits too long.
// DRAWS draws in one list, on a typed buffer, a raw buffer and a texture, with the result unused and as the pixel's
// output, which is then a number of adds before it. the sizes go up, so a draw that is too slow shows at a small one
// first. all pixels share one element at 64x64 only: each has to wait for all before it, and at 128x128 some draws lose
// adds (docs/workarounds.md). no two pixels of a draw may get the same number.
// in one of these each pixel exchanges a word past the end 8 times first. that writes nothing (22.17.22), and may not
// cost the pixel its add.
// in the last draws all pixels of larger targets add to one element or exchange it, and may give up. how many is not
// asked. the device stays, and a pixel that gives up loses its own step alone and gets 0. so the other adds got each
// number below the sum once, and as many pixels got 0 as adds are lost. each other exchange got what the one before it
// wrote, from the number that stays back to the first, which got 0.
// this needs a GPU without other work: beside a steady compute load even pixels on elements of their own lose adds
// (docs/workarounds.md), so it is a test of the timing suite, and is not run beside others
#include "d3d12_test.hpp"

static constexpr UINT draws = 4;

static const char hlsl[] = R"hlsl(
#if KIND == 0
RWBuffer<uint64_t> memory : register(u0);
#define WORD memory[SHARED ? 0 : at.y * SIDE + at.x]
#elif KIND == 1
RWByteAddressBuffer memory : register(u0);
#else
RWTexture2D<uint64_t> memory : register(u0);
#define WORD memory[SHARED ? 0 : at]
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
uint ps(float4 position : SV_Position) : SV_Target {
  uint2 at = uint2(position.xy);
#if OUTSIDE
  [unroll] for (uint i = 0; i < 8; i++) {
    uint64_t none;
#if KIND == 0
    InterlockedExchange(memory[SIDE * SIDE], 1, none);
#elif KIND == 1
    memory.InterlockedExchange64(8 * SIDE * SIDE, 1, none);
#else
    InterlockedExchange(memory[uint2(~0u, 0)], 1, none);
#endif
  }
#endif
#if EXCHANGE
  uint64_t before;
  InterlockedExchange(WORD, uint64_t(at.y * SIDE + at.x + 1), before);
  return uint(before);
#elif RETURNS
  uint64_t old;
#if KIND == 1
  memory.InterlockedAdd64(SHARED ? 0 : 8 * (at.y * SIDE + at.x), 1, old);
#else
  InterlockedAdd(WORD, 1, old);
#endif
  return uint(old) + 1;
#else
#if KIND == 1
  memory.InterlockedAdd64(SHARED ? 0 : 8 * (at.y * SIDE + at.x), 1);
#else
  InterlockedAdd(WORD, 1);
#endif
  return 1;
#endif
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  if (!compiler.dxc) {
    printf("skipped: 64-bit atomics are DXIL only\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS9 options{};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options, sizeof(options))) ||
      !options.AtomicInt64OnTypedResourceSupported) {
    printf("skipped: no 64-bit atomics on typed resources\n");
    return 77;
  }
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1};
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
  parameter.DescriptorTable = {1, &range};
  auto rs = root_signature(device.Get(), {1, &parameter});
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  const D3D12_DESCRIPTOR_HEAP_DESC rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  const auto view_at = views->GetCPUDescriptorHandleForHeapStart(), rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  static const char *const kinds[] = {"a typed buffer", "a raw buffer", "a texture"};
  const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  const DXGI_FORMAT wide = DXGI_FORMAT_R32G32_UINT, narrow = DXGI_FORMAT_R32_UINT;
  struct Case {
    UINT side;
    bool shared, outside, gives_up, exchange;
  };
  for (auto [side, shared, outside, gives_up, exchange] :
       {Case{64, false}, {64, true}, {64, true, true}, {256, false}, {1024, false}, {128, true, false, true},
        {512, true, false, true, true}, {1024, true, false, true}}) {
    const UINT pixels = side * side, words_size = 8 * pixels;
    auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, words_size, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, words_size + 4 * pixels, D3D12_RESOURCE_STATE_COPY_DEST);
    auto words = buffer(
        device.Get(), D3D12_HEAP_TYPE_DEFAULT, words_size, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
    );
    CHECK(zeros && readback && words ? S_OK : E_FAIL);
    void *zero;
    CHECK(zeros->Map(0, nullptr, &zero));
    memset(zero, 0, words_size);
    zeros->Unmap(0, nullptr);
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D};
    desc.Width = desc.Height = side, desc.DepthOrArraySize = desc.MipLevels = 1, desc.SampleDesc = {1, 0};
    desc.Format = wide, desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> texture, target;
    CHECK(device->CreateCommittedResource(
        &gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)
    ));
    desc.Format = narrow, desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_CLEAR_VALUE cleared{narrow};
    CHECK(device->CreateCommittedResource(
        &gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &cleared, IID_PPV_ARGS(&target)
    ));
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    // the rows of the smallest target have the 256 bytes a footprint's need
    const D3D12_TEXTURE_COPY_LOCATION texels{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        colours{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION from_zeros{zeros.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    from_zeros.PlacedFootprint = {0, {wide, side, side, 1, 8 * side}};
    auto to_words = from_zeros, to_colours = from_zeros;
    to_words.pResource = to_colours.pResource = readback.Get();
    to_colours.PlacedFootprint = {words_size, {narrow, side, side, 1, 4 * side}};

    for (UINT kind = 0; kind < (exchange ? 1 : std::size(kinds)); kind++) {
      const bool texel = kind == 2;
      D3D12_UNORDERED_ACCESS_VIEW_DESC view{kind ? DXGI_FORMAT_R32_TYPELESS : wide, D3D12_UAV_DIMENSION_BUFFER};
      view.Buffer = {0, kind ? 2 * pixels : pixels, 0, 0, kind ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE};
      device->CreateUnorderedAccessView(texel ? texture.Get() : words.Get(), nullptr, texel ? nullptr : &view, view_at);
      for (UINT returns = gives_up; returns < 2; returns++) {
        step("%s, %u pixels a side%s%s%s, the result %s", kinds[kind], side, exchange ? " exchange" : "",
             shared ? " on one element" : "", outside ? " and past the end" : "", returns ? "is the output" : "unused");
        const std::vector<std::string> defines{
            "KIND=" + std::to_string(kind), "SIDE=" + std::to_string(side), "RETURNS=" + std::to_string(returns),
            "SHARED=" + std::to_string(shared), "EXCHANGE=" + std::to_string(exchange),
            "OUTSIDE=" + std::to_string(outside)
        };
        const auto vs = compiler.compile(hlsl, "vs", "vs_6_6", defines), ps = compiler.compile(hlsl, "ps", "ps_6_6", defines);
        if (!expect(!vs.empty() && !ps.empty(), "the shaders did not compile"))
          continue;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get();
        pd.VS = bytecode(vs), pd.PS = bytecode(ps);
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = ~0u;
        pd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1, pd.RTVFormats[0] = narrow, pd.SampleDesc = {1, 0};
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT made = device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pipeline));
        if (!expect(SUCCEEDED(made), "the pipeline: %#lx", made))
          continue;

        CHECK(forget(readback.Get()));
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator.Get(), pipeline.Get()));
        list->CopyBufferRegion(words.Get(), 0, zeros.Get(), 0, words_size);
        list->CopyTextureRegion(&texels, 0, 0, 0, &from_zeros, nullptr);
        for (auto resource : {words.Get(), texture.Get()})
          transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetDescriptorHeaps(1, views.GetAddressOf());
        list->SetGraphicsRootSignature(rs.Get());
        list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
        const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
        const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const float none[4] = {};
        list->ClearRenderTargetView(rtv, none, 0, nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (UINT draw = 0; draw < (gives_up ? 1 : draws); draw++)
          list->DrawInstanced(3, 1, 0, 0);
        for (auto resource : {words.Get(), texture.Get()})
          transition(list.Get(), resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (texel)
          list->CopyTextureRegion(&to_words, 0, 0, 0, &texels, nullptr);
        else
          list->CopyBufferRegion(readback.Get(), 0, words.Get(), 0, words_size);
        list->CopyTextureRegion(&to_colours, 0, 0, 0, &colours, nullptr);
        for (auto resource : {words.Get(), texture.Get()})
          transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
        if (!expect(ran == S_OK, "the device after the draws: %08lx", ran))
          return verdict();
        const char *bytes;
        CHECK(readback->Map(0, nullptr, (void **)&bytes));
        if (exchange) {
          UINT64 left;
          memcpy(&left, bytes, sizeof(left));
          std::vector<UINT> got(pixels);
          memcpy(got.data(), bytes + words_size, 4 * pixels);
          UINT chain = 0, numbers = 0;
          for (UINT64 at = left; at && at <= pixels && chain <= pixels; at = got[at - 1])
            chain++;
          for (auto number : got)
            numbers += number != 0;
          expect(chain && chain == numbers + 1, "%u exchanges lead to the %llu that stays, but %u pixels got a number",
                 chain, left, numbers);
          readback->Unmap(0, nullptr);
          continue;
        }
        if (gives_up) {
          UINT64 sum;
          memcpy(&sum, bytes, sizeof(sum));
          std::vector<UINT> times(pixels + 1);
          UINT zeros_got = 0, wrong = 0;
          for (UINT i = 0; i < pixels; i++) {
            UINT number;
            memcpy(&number, bytes + words_size + 4 * i, sizeof(number));
            if (number == 1)
              zeros_got++;
            else if (!number || number > sum || times[number]++)
              wrong++;
          }
          expect(sum && sum + zeros_got == pixels + 1 && !wrong,
                 "%u pixels leave %llu, %u got 0, %u a number that is not below the sum, or not once", pixels, sum,
                 zeros_got, wrong);
          printf("%s: %llu of %u adds lost\n", kinds[kind], pixels - sum, pixels);
          readback->Unmap(0, nullptr);
          continue;
        }
        // the number of an add, from 1 on, or 1 where the shader does not ask
        const UINT most = !returns ? 1 : shared ? draws * pixels : draws;
        UINT wrong = 0, first = 0, outputs = 0, output = 0;
        std::vector<bool> seen(most + 1);
        for (UINT i = 0; i < pixels; i++) {
          UINT64 left;
          UINT colour;
          memcpy(&left, bytes + 8 * i, sizeof(left));
          memcpy(&colour, bytes + words_size + 4 * i, sizeof(colour));
          if (left != (!shared ? draws : i ? 0 : draws * pixels) && !wrong++)
            first = i;
          const bool good = colour && colour <= most && !(shared && returns && seen[colour]);
          if (good)
            seen[colour] = true;
          else if (!outputs++)
            output = i;
        }
        UINT64 held;
        UINT gave;
        memcpy(&held, bytes + 8 * first, sizeof(held));
        memcpy(&gave, bytes + words_size + 4 * output, sizeof(gave));
        expect(!wrong, "%u of %u elements wrong after %u draws, the first: %u holds %llu", wrong, pixels, draws, first, held);
        expect(!outputs, "%u of %u outputs are not 1 to %u, or not once, the first: pixel %u has %u", outputs, pixels, most, output, gave);
        readback->Unmap(0, nullptr);
      }
    }
  }
  return verdict();
}
