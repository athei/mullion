// contract: a loop that adds to a word with a compare-exchange, again while another thread's add came between, ends and
// loses no add. an exchange fails only where another thread's add came between its read and it, so with `threads`
// threads none takes more turns than that. "Atomic read-modify-write operations are always globally coherent" (D3D11.3
// 7.14.4), so a loop that goes on with the value the exchange returned must end. one that reads the word again must
// where the view is globallycoherent, whose reads see other groups' and pixels' writes. D3D does not promise it for a
// view that is not. programs have such loops, as they end on the GPUs they are made for, so they are held to it as
// well. in a compute shader of many groups and in a pixel shader, once for each pixel and for each of 4 samples:
// Metal's compiler takes a read of a texel that is the same for all samples out of a loop that runs once for each, and
// a buffer's load as well in code made from DXIL. in code made from DXBC that load stays in the loop for no rule of the
// converter, so the front ends are both here. the limit on the turns is a root constant, which the converter does not
// know, so one that does not end is a wrong result and hangs nothing. a loop can also leave before its exchange, once
// the word has the value `goal`, which is then what all threads add. the word is one for all threads, or one for each
// pixel, which the runs for its samples share. the exchange is also the only write of a pixel shader, whose turns then
// no buffer counts: an add that is missing tells of a loop that did not end
#include "d3d12_test.hpp"

enum Kind { Typed, Texture, Raw, Structured, Kinds };
enum Place { Groups, Pixels, Samples, PixelsOfFour, Places };
enum Form { Reload, CoherentReload, Returned, LeavesBefore, Forms };
static const char hlsl[] = R"hlsl(
#if FORM == 1
globallycoherent
#endif
#if KIND == 0
RWBuffer<uint> memory : register(u0);
#define WORD memory[element]
#elif KIND == 1
RWTexture2D<uint> memory : register(u0);
#define WORD memory[uint2(element % SIDE, element / SIDE)]
#elif KIND == 2
RWByteAddressBuffer memory : register(u0);
#define WORD memory.Load(element * 4)
#else
RWStructuredBuffer<uint> memory : register(u0);
#define WORD memory[element]
#endif
#if KIND == 2
#define EXCHANGE(held, value, old) memory.InterlockedCompareExchange(element * 4, held, value, old)
#else
#define EXCHANGE(held, value, old) InterlockedCompareExchange(WORD, held, value, old)
#endif
// the most turns a thread took, and the threads that gave up
RWByteAddressBuffer counts : register(u1);
cbuffer limits : register(b0) { uint cap; }
static uint element = 0;
uint count(uint turns, bool done) {
#if !ALONE
  counts.InterlockedMax(0, turns);
  counts.InterlockedAdd(4, done ? 0 : 1);
#endif
  return turns;
}
#if FORM == 3
uint add() {
  uint held, old, turns = 0;
  bool done = false;
  [loop] do {
    held = WORD;
    [branch] if (held == GOAL) {
      done = true;
      break;
    }
    EXCHANGE(held, held + 1, old);
    done = old == held;
  } while (++turns < cap && !done);
  return count(turns, done);
}
#else
uint add() {
  uint held = WORD, old, turns = 0;
  bool done;
  [loop] do {
#if FORM != 2
    held = WORD;
#endif
    EXCHANGE(held, held + 1, old);
    done = old == held;
    held = old;
  } while (++turns < cap && !done);
  return count(turns, done);
}
#endif
[numthreads(8, 1, 1)] void cs() { add(); }
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(float2(id & 1, id >> 1) * 4 - 1, 0.5, 1); }
void place(float4 p) {
#if OF_PIXEL
  element = uint(p.y) * SIDE + uint(p.x);
#endif
}
uint ps(float4 p : SV_Position) : SV_Target { place(p); return add(); }
uint ps_sample(float4 p : SV_Position, uint index : SV_SampleIndex) : SV_Target { place(p); return add() + index; }
)hlsl";
static const char *const kinds[] = {"typed buffer", "texture", "raw buffer", "structured buffer"};
static const char *const places[] = {"groups", "pixels", "samples", "pixels of 4 samples"};
static const char *const forms[] = {
    "reads again", "reads again, globallycoherent", "goes on with the value returned",
    "reads again, leaves before the exchange"
};
// a loop that goes on with the value returned takes another turn only if another run's exchange came between. at most
// the runs of `threads` pixels at 4 samples compete for a word, so it needs a quarter of the turns. one that reads
// again can get an old value too, and more often so beside other work of the GPU
static constexpr UINT threads = 64, cap = 4 * 4 * threads, side = 8, repeats = 4, goal = 16, words = side * side,
                      bytes = words * sizeof(UINT);

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1};
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}
  };
  params[0].DescriptorTable = {1, &range};
  params[1].Descriptor.ShaderRegister = 1;
  params[2].Constants.Num32BitValues = 1;
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  },
      rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  auto word = buffer(
           device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
       ),
       counts = buffer(
           device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
       ),
       zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, side * 256, D3D12_RESOURCE_STATE_GENERIC_READ),
       readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, side * 256 + bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(word && counts && zeros && readback, "buffers could not be made"))
    return verdict();
  const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC texel_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      side,
      side,
      1,
      1,
      DXGI_FORMAT_R32_UINT,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  };
  ComPtr<ID3D12Resource> texel;
  CHECK(device->CreateCommittedResource(
      &gpu, D3D12_HEAP_FLAG_NONE, &texel_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texel)
  ));
  const D3D12_PLACED_SUBRESOURCE_FOOTPRINT rows{0, {DXGI_FORMAT_R32_UINT, side, side, 1, 256}};
  const D3D12_TEXTURE_COPY_LOCATION in_texture{texel.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
      in_zeros{zeros.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = rows}},
      in_readback{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = rows}};
  void *zero;
  CHECK(zeros->Map(0, nullptr, &zero));
  memset(zero, 0, side * 256);

  for (UINT kind = 0; kind < Kinds; kind++) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
    view.Buffer.NumElements = words;
    if (kind == Raw)
      view.Format = DXGI_FORMAT_R32_TYPELESS, view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    if (kind == Structured)
      view.Format = DXGI_FORMAT_UNKNOWN, view.Buffer.StructureByteStride = sizeof(UINT);
    auto memory = kind == Texture ? texel.Get() : word.Get();
    device->CreateUnorderedAccessView(
        memory, nullptr, kind == Texture ? nullptr : &view, views->GetCPUDescriptorHandleForHeapStart()
    );
    for (UINT place = 0; place < Places; place++)
      for (UINT variant = 0; variant < 4 * Forms; variant++) {
        const UINT form = variant % Forms, of_pixel = variant / Forms % 2, alone = variant / Forms / 2;
        // the runs of a pixel's samples share its word, and `goal` is one for all threads
        if ((of_pixel && (place < Samples || form == LeavesBefore)) || (alone && place == Groups))
          continue;
        const char *word_of = of_pixel ? ", a word for each pixel" : "", *only = alone ? ", no other write" : "";
        step("%s, %s, %s%s%s", kinds[kind], places[place], forms[form], word_of, only);
        const std::vector<std::string> defines{
            "KIND=" + std::to_string(kind), "FORM=" + std::to_string(form),         "GOAL=" + std::to_string(goal),
            "SIDE=" + std::to_string(side), "OF_PIXEL=" + std::to_string(of_pixel), "ALONE=" + std::to_string(alone)
        };
        const UINT samples = place >= Samples ? 4 : 1, height = threads / side / (place == Samples ? 4 : 1);
        ComPtr<ID3D12PipelineState> pipeline;
        ComPtr<ID3D12Resource> target;
        if (place == Groups) {
          auto cs = compiler.compile(hlsl, "cs", "cs", defines);
          const D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(cs)};
          device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline));
        } else {
          auto vs = compiler.compile(hlsl, "vs", "vs", defines),
               ps = compiler.compile(hlsl, place == Samples ? "ps_sample" : "ps", "ps", defines);
          D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
          desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
          desc.SampleMask = ~0u;
          desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
          desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
          desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT, desc.SampleDesc = {samples, 0};
          device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
          const D3D12_RESOURCE_DESC target_desc{
              D3D12_RESOURCE_DIMENSION_TEXTURE2D,
              0,
              side,
              height,
              1,
              1,
              DXGI_FORMAT_R32_UINT,
              {samples, 0},
              D3D12_TEXTURE_LAYOUT_UNKNOWN,
              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
          };
          CHECK(device->CreateCommittedResource(
              &gpu, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
              IID_PPV_ARGS(&target)
          ));
          device->CreateRenderTargetView(target.Get(), nullptr, rtv);
        }
        if (!expect(bool(pipeline), "the pipeline could not be made"))
          continue;
        // the capped threads, the most turns and the adds of all runs
        UINT gave_up = 0, most = 0, sum = 0;
        for (UINT run = 0; run < repeats; run++) {
          CHECK(forget(readback.Get()));
          CHECK(allocator->Reset());
          CHECK(list->Reset(allocator.Get(), pipeline.Get()));
          for (auto cleared : {memory, counts.Get()}) {
            if (cleared == texel.Get())
              list->CopyTextureRegion(&in_texture, 0, 0, 0, &in_zeros, nullptr);
            else
              list->CopyBufferRegion(cleared, 0, zeros.Get(), 0, bytes);
            transition(list.Get(), cleared, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
          }
          list->SetDescriptorHeaps(1, views.GetAddressOf());
          if (place == Groups) {
            list->SetComputeRootSignature(rs.Get());
            list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
            list->SetComputeRootUnorderedAccessView(1, counts->GetGPUVirtualAddress());
            list->SetComputeRoot32BitConstant(2, cap, 0);
            list->Dispatch(threads / 8, 1, 1);
          } else {
            const D3D12_VIEWPORT viewport{0, 0, float(side), float(height), 0, 1};
            const D3D12_RECT scissor{0, 0, LONG(side), LONG(height)};
            list->SetGraphicsRootSignature(rs.Get());
            list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
            list->SetGraphicsRootUnorderedAccessView(1, counts->GetGPUVirtualAddress());
            list->SetGraphicsRoot32BitConstant(2, cap, 0);
            list->RSSetViewports(1, &viewport);
            list->RSSetScissorRects(1, &scissor);
            list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->DrawInstanced(3, 1, 0, 0);
          }
          for (auto read : {memory, counts.Get()}) {
            transition(list.Get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            if (read == texel.Get())
              list->CopyTextureRegion(&in_readback, 0, 0, 0, &in_texture, nullptr);
            else
              list->CopyBufferRegion(readback.Get(), read == counts.Get() ? side * 256 : 0, read, 0, bytes);
            transition(list.Get(), read, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
          }
          const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
          const UINT *got;
          if (!expect(ran == S_OK, "the device after the run: %08lx", ran) ||
              FAILED(readback->Map(0, nullptr, (void **)&got)))
            return verdict();
          for (UINT i = 0; i < words; i++)
            sum += got[kind == Texture ? i / side * 64 + i % side : i];
          most = std::max(most, got[side * 64]), gave_up += got[side * 64 + 1];
          readback->Unmap(0, nullptr);
        }
        if (!alone)
          printf("fact: at most %u turns in %s, %s, %s%s\n", most, kinds[kind], places[place], forms[form], word_of);
        expect(!gave_up, "%u of %u threads still looped after %u turns", gave_up, repeats * threads, most);
        // each covered sample's run does an exchange on a buffer (docs/workarounds.md)
        const bool each_sample = place == PixelsOfFour && (kind == Raw || kind == Structured) && form != LeavesBefore;
        const UINT adds = repeats * (form == LeavesBefore ? goal : threads) * (each_sample ? 4 : 1);
        expect(gave_up || sum == adds, "the word has %u adds and not %u", sum, adds);
      }
  }
  return verdict();
}
