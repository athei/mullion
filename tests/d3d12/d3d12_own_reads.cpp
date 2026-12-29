// contract: a pixel shader's read behind its own store or atomic to the texel returns what it wrote. D3D11.3 7.14.4: a
// UAV not "globally coherent" is "locally coherent" in the pixel shader, "limited only to a single Pixel Shader
// invocation", so a run sees its own writes without the word. Metal's compiler reads a texel once for all samples of a
// pixel, ahead of what comes before it, if it takes the texel for the same.
// each run writes its number to a texel of its own, or adds it there, reads that texel and stores what it read to a raw
// buffer. at 1, 2, 4 and 8 samples, in a shader that runs once for its pixel and in one that runs for each sample.
// the shaders in `once` do not run: their converted code says which reads are made for each sample. the others stay one
// for all samples of a pixel: a read with no write before it, which costs less, and each in a shader with a loop that is
// not known to end without the run's own writes. of a pixel's runs only one writes, and the others can leave a loop by
// the old value alone
#include "converted_library.hpp"

enum Kind { Texture, Typed, Kinds };
enum Form { Store, Atomic, Loop, Forms };
static const char *const kinds[] = {"texture", "typed buffer"};
static const char *const forms[] = {"a store", "an atomic", "a store in a loop of 4 turns"};
static constexpr UINT side = 16;
static const char hlsl[] = R"hlsl(
#if COHERENT
globallycoherent
#endif
#if KIND == 0
RWTexture2D<uint> memory : register(u1);
#define TEXEL(i) memory[uint2((i) & 63, (i) >> 6)]
#else
RWBuffer<uint> memory : register(u1);
#define TEXEL(i) memory[i]
#endif
RWByteAddressBuffer result : register(u2);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
#if PER_SAMPLE
uint ps(float4 position : SV_Position, uint index : SV_SampleIndex) : SV_Target {
#else
uint ps(float4 position : SV_Position) : SV_Target {
  const uint index = 0;
#endif
  uint2 at = uint2(position.xy);
  const uint run = (at.y * SIDE + at.x) * 8 + index;
  uint got = 0;
  // the same texel for all samples of the pixel, which their runs write in turn
  const uint own = run & ~7u;
#if FORM == 0
  TEXEL(own) = run + 1;
  got = TEXEL(own);
#elif FORM == 1
  uint old;
  InterlockedAdd(TEXEL(own), run + 1, old);
  got = TEXEL(own) - old;
#else
  [loop] for (uint i = 0; i < 4; i++) {
    TEXEL(own) = (run + 1) * 4 + i;
    got += TEXEL(own) >> 2;
  }
  got /= 4;
#endif
  result.Store(run * 4, got);
  return got + index;
}
)hlsl";

#define TICKET                                                                                                        \
  "uint ticket; InterlockedAdd(image[at], 1, ticket); [loop] while (seen[at] != ticket) sum++; seen[at] = ticket + 1;"
#define NESTED(turns)                                                                                                 \
  "LOOP(i, 64) LOOP(j, " #turns ") { if (seen[at] == j) break; seen[at] = i; InterlockedAdd(image[at], 1); }"
#define ADD(texel)                                                                                                    \
  "uint held, old; [loop] do { held = " texel "; InterlockedCompareExchange(" texel                                   \
  ", held, held + 1, old); } while (old != held); sum += held;"
static const struct {
  const char *name, *body;
  bool per_sample;
  bool writes = true;
} once[] = {
    {"a read behind a store", "image[at] = 1; sum += image[at + 1];", true},
    {"a read behind an atomic", "InterlockedAdd(image[at], 1); sum += image[at + 1];", true},
    {"a read before the only store", "sum += image[at + 1]; image[at] = 1;", false},
    {"a read before the only store of a turn", "LOOP(i, 4) { sum += image[at + i]; image[at] = i; }", true},
    {"a read of another texture", "image[at] = 1; sum += other[at];", false},
    {"a read of a texture that is only read", "image[at] = 1; sum += source[at];", false},
    {"a read of another view", "views[0][at] = 1; sum += views[1][at];", false},
    {"a read of a view that may be the same", "views[index][at] = 1; sum += views[1][at];", true},
    // another shader can store to a globallycoherent texture while this one runs, and what comes before the read can show
    // that it did
    {"a globallycoherent read behind a store to another texture", "image[at] = 1; sum += seen[at];", true},
    {"a globallycoherent read behind an atomic on a buffer",
     "uint old; words.InterlockedAdd(32, 1, old); sum += seen[at] + old;", true},
    // fxc drops a barrier with no memory access before it, so these two read once before theirs
    {"a globallycoherent read behind another and a barrier",
     "sum += seen[at + 1]; DeviceMemoryBarrier(); sum += seen[at]; image[at] = sum;", true},
    {"a globallycoherent read before the only store", "sum += seen[at]; image[at] = sum;", false},
    {"a globallycoherent typed buffer, a read behind another and a barrier",
     "sum += known[at.y]; DeviceMemoryBarrier(); sum += known[at.x]; image[at] = sum;", true},
    {"a globallycoherent typed buffer, a read before the only store", "sum += known[at.x]; image[at] = sum;", false},
    // a shader without a write runs for each sample only by its inputs, and nothing else asks for the sample's index
    {"a globallycoherent read behind another and a barrier, without a write",
     "sum += seen[at + 1]; DeviceMemoryBarrier(); sum += seen[at];", true, false},
    {"a globallycoherent typed buffer, a read behind another and a barrier, without a write",
     "sum += known[at.y]; DeviceMemoryBarrier(); sum += known[at.x];", true, false},
    {"a wait for another shader's store, without a write",
     "[loop] while (seen[at] == 0) { sum++; DeviceMemoryBarrier(); }", true, false},
    {"a read behind another and a barrier, without a write",
     "sum += other[at + 1]; DeviceMemoryBarrier(); sum += other[at];", false, false},
    // `seen` can be another view of the texture that the shader stores to
    {"a wait for a store through a globallycoherent view",
     "image[at] = 1; [loop] while (seen[at] == 0) { sum++; DeviceMemoryBarrier(); }", false},
    // the shader's reads of its own writes do not depend on what the loop waits for
    {"a read behind a store, and a wait through a globallycoherent view",
     "image[at] = 1; sum += image[at + 1]; [loop] while (seen[at] == 0) { sum++; DeviceMemoryBarrier(); }", true},
    {"a typed buffer, a read behind a store", "typed[at.x] = 1; sum += typed[at.y];", true},
    {"a typed buffer, a read before the only store", "sum += typed[at.y]; typed[at.x] = 1;", false},
    // a run that does not write draws the ticket 0. it leaves the wait by the old value of `seen`, and would not by the
    // one the pixel's other run releases the lock with
    {"a wait for a ticket", TICKET, false},
    {"a wait for a ticket after a discard", "if (index != 0) discard; " TICKET, false},
    {"a wait for a store", "image[at] = 1; [loop] while (image[at] == 0) sum++;", false},
    {"a wait for a store to a typed buffer", "typed[at.x] = 1; [loop] while (typed[at.x] == 0) sum++;", false},
    {"turns that the texel tells", "image[at] = 1; const uint n = image[at]; LOOP(i, n) sum += source[at + i];", false},
    {"a wait in an inner loop", "LOOP(i, 4) { image[at] = i; [loop] while (image[at] != i) sum++; }", false},
    // what the texel read decides goes ways that are no use of the value
    {"turns that a branch on the texel tells",
     "image[at] = 1; uint n = 1; [branch] if (image[at]) n = source[at]; LOOP(i, n) sum += source[at + i];", false},
    {"turns kept in an array",
     "uint n[4] = {1, 2, 3, 4}; image[at] = 1; n[at.x & 3] = image[at]; LOOP(i, n[at.y & 3]) sum += source[at + i];",
     false},
    {"turns kept in an array on a branch",
     "uint n[4] = {1, 2, 3, 4}; image[at] = 1; [branch] if (image[at]) n[at.x & 3] = source[at];"
     " LOOP(i, n[at.y & 3]) sum += source[at + i];",
     false},
    {"a way out behind a branch on the texel",
     "image[at] = 1; uint n = 0; [loop] while (true) { n++; [branch] if (image[at + n]) { other[at] = n;"
     " [branch] if (n > at.x) break; } }",
     false},
    // the branch is in an inner loop of few turns, and what it decides ends the one around it
    {"a way out of two loops behind a branch on the texel",
     "image[at] = 1; uint n = 0; [loop] while (FOREVER) { n++; LOOP(i, 4) { [branch] if (image[at + i]) { other[at] = n;"
     " [branch] if (n > at.x) return n; } } }",
     false},
    {"turns that another loop took",
     "image[at] = 1; uint n = 0; [loop] do n++; while (image[at + n] != 0 & n < 64);"
     " LOOP(i, n * at.x) sum += source[at + i];",
     false},
    {"a wait in a function", "image[at] = 1; wait(at); sum += image[at + 1];", false},
    {"a loop that may skip its exchange",
     "uint held, old = 0; image[at] = 1; [loop] do { held = image[at]; if (held & 1) InterlockedCompareExchange("
     "image[at], held, held + 1, old); } while (old != held);",
     false},
    // a loop that goes on until its exchange took place ends in a run whose exchange is left out
    {"an exchange loop", ADD("image[at]"), true},
    {"an exchange loop on a typed buffer", ADD("typed[at.x]"), true},
    {"an exchange loop around another",
     "uint was, seen; [loop] do { was = image[at]; { " ADD("image[at + 1]") " }"
     " InterlockedCompareExchange(image[at], was, was + 1, seen); } while (seen != was);",
     false},
    {"an exchange loop with a long condition",
     "uint held, old, mixed; [loop] do { held = image[at]; InterlockedCompareExchange(image[at], held, held + 1, old);"
     " mixed = held; [unroll] for (uint i = 0; i < 48; i++) mixed ^= mixed << 1; } while (old != held && mixed != index);",
     true},
    {"a lock in a buffer",
     "uint old; image[at] = 1; [loop] do words.InterlockedCompareExchange(0, 0, 1, old); while (old != 0);"
     " sum += image[at]; words.Store(0, 0);",
     false},
    {"a wait for a store to a buffer",
     "uint old; [loop] do { words.InterlockedCompareExchange(4, 1, 2, old); image[at] = old; }"
     " while (words.Load(0) == 0); sum += image[at];",
     false},
    // an exchange with a value that the loop does not take from the same word in each turn waits for another run to store
    // it, as a lock does
    {"a wait for a value from before the loop",
     "uint old, turn = words.Load(8); image[at] = 1; [loop] do words.InterlockedCompareExchange(8, turn, turn + 1, old);"
     " while (old != turn); sum += image[at];",
     false},
    {"a wait for a value of the draw",
     "uint old; image[at] = 1; [loop] do words.InterlockedCompareExchange(12, at.x, at.x + 1, old); while (old != at.x);"
     " sum += image[at];",
     false},
    {"a wait for a value that another word holds",
     "uint old, turn; image[at] = 1; [loop] do { turn = words.Load(16); words.InterlockedCompareExchange(20, turn, turn, "
     "old); } while (old != turn); sum += image[at];",
     false},
    {"an exchange loop on a buffer",
     "uint held, old; image[at] = 1; [loop] do { held = words.Load(24); words.InterlockedCompareExchange(24, held, held + "
     "1, old); } while (old != held); sum += image[at];",
     true},
    {"an exchange loop on a buffer that goes on with the value returned",
     "uint held = words.Load(28), old; image[at] = 1; [loop] while (true) { words.InterlockedCompareExchange(28, held, "
     "held + 1, old); if (old == held) break; held = old; } sum += image[at];",
     true},
    {"an exchange loop in a loop", "LOOP(i, 8) { " ADD("image[at + i]") " }", true},
    {"an exchange loop that goes on with the value returned",
     "uint held, old; image[at + 1] = 1; held = image[at]; [loop] while (true) { InterlockedCompareExchange(image[at], "
     "held, held + 1, old); if (old == held) break; held = old; } sum += held;",
     true},
    {"a lock", "uint old; [loop] do InterlockedCompareExchange(image[at], 0, 1, old); while (old != 0); sum += image[at + 1];"
               " image[at + 1] = sum; InterlockedExchange(image[at], 0, old);",
     true},
    // no texel decides about their turns
    {"a loop with a number of turns from the draw", "image[at] = 1; LOOP(i, at.x) sum += source[at + i]; sum += image[at];",
     true},
    {"a loop that another texture ends", "image[at] = 1; LOOP(i, at.x) if (source[at + i]) break; sum += image[at];", true},
    // a run that leaves a loop at once by the old value can take all turns by a newer one: 2048 turns, and 8192
    {"loops of 32 turns in one of 64", NESTED(32), true},
    {"loops of 128 turns in one of 64", NESTED(128), false},
};
static const char once_hlsl[] = R"hlsl(
RWTexture2D<uint> image : register(u1);
RWTexture2D<uint> other : register(u2);
globallycoherent RWTexture2D<uint> seen : register(u3);
RWTexture2D<uint> views[2] : register(u4);
RWBuffer<uint> typed : register(u6);
RWByteAddressBuffer words : register(u7);
globallycoherent RWBuffer<uint> known : register(u8);
Texture2D<uint> source : register(t0);
#define LOOP(i, n) [loop] for (uint i = 0; i < n; i++)
// fxc refuses a loop that only a return leaves
#ifdef __hlsl_dx_compiler
#define FOREVER true
[noinline]
#else
#define FOREVER n != at.y
#endif
void wait(uint2 at) { [loop] while (image[at] == 0) other[at] = 1; }
struct Shaded { float4 position : SV_Position; float shade : SHADE; };
Shaded vs(uint id : SV_VertexID) {
  Shaded output = {float4(float2(id & 1, id >> 1) * 4 - 1, 0.5, 1), id};
  return output;
}
ATTRIBUTE
#if RUNS == 1
uint ps(float4 position : SV_Position, uint index : SV_SampleIndex) : SV_Target {
#elif RUNS == 2
uint ps(float4 position : SV_Position, sample float shade : SHADE) : SV_Target {
  const uint index = uint(shade) & 1;
#else
uint ps(float4 position : SV_Position) : SV_Target {
  const uint index = uint(position.x) & 1;
#endif
  uint2 at = uint2(position.xy);
  uint sum = index;
  BODY
  return sum;
}
)hlsl";

static D3D12_GRAPHICS_PIPELINE_STATE_DESC
pipeline_desc(ID3D12RootSignature *rs, const std::string &vs, const std::string &ps, UINT samples) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs, bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT, desc.SampleDesc = {samples, 0};
  return desc;
}

// the converted code of a pixel shader at 4 samples. with `early` the depth test comes before it
static std::string
code_of(ID3D12Device *device, Compiler &compiler, ID3D12RootSignature *rs, const char *body, UINT runs,
        bool early = false) {
  const std::vector<std::string> defines{"BODY=" + std::string(body), "RUNS=" + std::to_string(runs),
                                         "ATTRIBUTE=" + std::string(early ? "[earlydepthstencil]" : "")};
  const auto vs = compiler.compile(once_hlsl, "vs", "vs", defines), ps = compiler.compile(once_hlsl, "ps", "ps", defines);
  if (!expect(!vs.empty() && !ps.empty(), "shaders did not compile"))
    return {};
  auto desc = pipeline_desc(rs, vs, ps, 4);
  if (early) {
    desc.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS};
    desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  }
  converted.clear();
  ComPtr<ID3D12PipelineState> pipeline;
  if (!expect(SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))), "pipeline"))
    return {};
  return converted_calls(converted);
}

static void
count_reads(ID3D12Device *device, Compiler &compiler) {
  const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 8, 1, 0, 0},
                                           {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 8}};
  D3D12_ROOT_PARAMETER table{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
  table.DescriptorTable = {UINT(std::size(ranges)), ranges};
  auto rs = root_signature(device, {1, &table});
  if (!expect(rs, "root signature"))
    return;
  enum Runs { Pixel, SampleIndex, SampleInput };
  static const char *const names[] = {"once a pixel", "once a sample", "once a sample for an input"};
  for (auto &each : once)
    for (UINT runs : {Pixel, SampleIndex, SampleInput}) {
      step("the code of %s, %s", each.name, names[runs]);
      const auto code = code_of(device, compiler, rs.Get(), each.body, runs);
      const bool per_sample = each.per_sample && (each.writes || runs != Pixel);
      // Metal runs a shader that has the sample's index for each sample
      if (!each.writes && runs == Pixel)
        expect(code.find("air.sample_id") == code.npos, "%s has the shader run for each sample", each.name);
      // the converter adds sample_id >> 8, which is 0, to the coordinate of a read made for each sample
      bool shifted = false;
      std::istringstream lines(code);
      for (std::string line; std::getline(lines, line);)
        shifted |= line.find(" = lshr i32 ") != line.npos && line.ends_with(", 8");
      expect(!code.empty() && shifted == per_sample, "%s is made once for each %s",
             each.name, shifted ? "sample" : "pixel");
    }
  // the pixel's writes are made in the run of its first sample that passes the tests, which only this coverage tells
  step("the code of a wait through a globallycoherent view, with early tests");
  const auto code = code_of(device, compiler, rs.Get(),
                            "image[at] = 1; [loop] while (seen[at] == 0) { sum++; DeviceMemoryBarrier(); }", Pixel,
                            true);
  expect(code.find("air.post_depth_coverage") != code.npos, "the shader has the coverage from before the tests");
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  // a stored shader would not be converted
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "0");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  if (!expect(observe_shaders(), "the converted shaders are observed"))
    return verdict();
  count_reads(device.Get(), compiler);
  const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1};
  D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].DescriptorTable = {1, &range};
  params[1].Descriptor.ShaderRegister = 2;
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                              D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  constexpr UINT texels = side * side * 8, bytes = texels * sizeof(UINT);
  for (UINT samples : {1u, 2u, 4u, 8u})
    for (UINT kind = 0; kind < Kinds; kind++)
      for (UINT form = 0; form < Forms; form++)
        for (UINT variant = 0; variant < 4; variant++) {
          const bool coherent = variant & 1, per_sample = variant & 2;
          step("%s, behind %s%s, once a %s, %u samples", kinds[kind], forms[form], coherent ? ", globallycoherent" : "",
               per_sample ? "sample" : "pixel", samples);
          const std::vector<std::string> defines{
              "SIDE=" + std::to_string(side), "KIND=" + std::to_string(kind), "FORM=" + std::to_string(form),
              "COHERENT=" + std::to_string(coherent), "PER_SAMPLE=" + std::to_string(per_sample)};
          const auto vs = compiler.compile(hlsl, "vs", "vs", defines), ps = compiler.compile(hlsl, "ps", "ps", defines);
          if (!expect(!vs.empty() && !ps.empty(), "shaders did not compile"))
            return verdict();
          // committed resources start with zeros
          const D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1,
                                                DXGI_FORMAT_R32_UINT, {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET},
              texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, texels / 64, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
          ComPtr<ID3D12Resource> target, memory;
          CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &target_desc,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
          device->CreateRenderTargetView(target.Get(), nullptr, rtv);
          D3D12_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
          view.Buffer.NumElements = texels;
          if (kind == Texture) {
            CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &texture_desc,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  IID_PPV_ARGS(&memory)));
          } else {
            memory = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
          }
          auto result = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
               readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
          if (!expect(memory && result && readback, "resources could not be made"))
            return verdict();
          device->CreateUnorderedAccessView(memory.Get(), nullptr, kind == Texture ? nullptr : &view,
                                            views->GetCPUDescriptorHandleForHeapStart());
          CHECK(forget(readback.Get()));
          const auto desc = pipeline_desc(rs.Get(), vs, ps, samples);
          ComPtr<ID3D12PipelineState> pipeline;
          CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
          ComPtr<ID3D12CommandAllocator> allocator;
          ComPtr<ID3D12GraphicsCommandList> list;
          CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
          CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pipeline.Get(),
                                          IID_PPV_ARGS(&list)));
          const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
          const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
          list->SetDescriptorHeaps(1, views.GetAddressOf());
          list->SetGraphicsRootSignature(rs.Get());
          list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
          list->SetGraphicsRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
          list->RSSetViewports(1, &viewport);
          list->RSSetScissorRects(1, &scissor);
          list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
          list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          list->DrawInstanced(3, 1, 0, 0);
          transition(list.Get(), result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
          list->CopyResource(readback.Get(), result.Get());
          const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
          const UINT *got;
          if (!expect(ran == S_OK, "the device after the draw: %08lx", ran) ||
              FAILED(readback->Map(0, nullptr, (void **)&got)))
            return verdict();
          // the samples of a pixel have one texel, and the write of one can come between another's write and read. so
          // where each has a run, a run may read the number of another of its pixel, or its own with those of others
          // added
          UINT wrong = 0, first = 0;
          const UINT each = per_sample ? samples : 1;
          for (UINT run = 0; run < texels; run++) {
            if (run % 8 >= each)
              continue;
            const UINT pixel = run / 8 * 8, least = form == Atomic ? run + 1 : pixel + 1,
                       most = form == Atomic ? (pixel + each) * each : pixel + each;
            if ((got[run] < least || got[run] > most) && !wrong++)
              first = run;
          }
          expect(!wrong, "%u of %u runs did not read what they wrote, first run %u with %u", wrong,
                 side * side * each, first, got[first]);
          readback->Unmap(0, nullptr);
        }
  return verdict();
}
