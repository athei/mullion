// contract: when a thread stores to a texel twice, the second value stays, with no barrier between the stores. barriers
// "enforce proper ordering of operations by individual threads as seen by others" (D3D11.3 functional specification,
// 7.14.4 Global vs Group/Local Coherency on Non-Atomic UAV Reads), and what an implementation may do with a shader
// invocation's own accesses to an address without one is to collapse them: "Multiple reads from the same address by a
// shader invocation that are not separated by memory barriers or writes to the address can be collapsed together.
// Likewise for writes." (22.17.7 sync), which leaves the last value.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#7.14.4
// Metal can keep the first of the two in a texture unless a texture fence is between them: without one, up to 16% of
// the texels of shape 3 did on an M5 Max. the shader never reads the texture, as one it does read is fenced for that.
// the converter leaves out the fences between stores it can tell are to different texels, as in shape 5, and must not
// in the others. without their fences an M5 Max lost none of shape 6's stores and shape 7's only in some runs, so the
// values do not always show a missing one: the test also looks for them in the converted shader. of loops that store to
// a list of texels, one value through one view needs no fence, and any other does. two views of a texture can make
// other bits of one value, and count its slices from other ones. a downsampler's loops of few turns and masked
// coordinates need a fence only where two stores meet
// a typed buffer is a texture to Metal too, but loses a store only now and then, while another process keeps the GPU
// busy: an M5 Max did in 53 to 114 of 20,000 dispatches of 256x256 threads in plain Metal, and in none without the
// other process. such dispatches through Mullion lost none without the fence, so its fences are only counted
#include "converted_library.hpp"

static constexpr UINT size = 256, texels = 8, rounds = 8;
static const char hlsl[] = R"hlsl(
cbuffer Constants : register(b0) { uint zero; }
#if KIND == 0
RWTexture2D<T> image : register(u0);
Texture2D<T> source : register(t0);
#define AT(p, i) uint2((p).x, (p).y + (i) * SIZE)
#elif KIND == 1
RWTexture2DArray<T> image : register(u0);
Texture2DArray<T> source : register(t0);
#define AT(p, i) uint3(p, i)
#else
RWBuffer<T> image : register(u0);
Buffer<T> source : register(t0);
#define AT(p, i) (((i) * SIZE + (p).y) * SIZE + (p).x)
#endif
RWStructuredBuffer<uint> wrong : register(u1);
static const T first = FIRST, second = SECOND;
[numthreads(GROUP, GROUP, 1)] void write(uint3 id : SV_DispatchThreadID) {
  uint2 p = id.xy;
  uint i;
#if SHAPE == 0 // twice, at an address the compiler cannot tell is the same
  image[AT(p, 0)] = first;
  image[AT(p, zero)] = second;
#define WANT(i) second
#define COUNT 1
#elif SHAPE == 1 // one texel of those a loop stored to
  for (i = 0; i < TEXELS; i++) image[AT(p, i)] = first;
  image[AT(p, 0)] = second;
#define WANT(i) (i ? first : second)
#define COUNT TEXELS
#elif SHAPE == 2 // every turn of a loop to one texel
  for (i = 0; i < TEXELS; i++) image[AT(p, zero * i)] = i == TEXELS - 1 ? second : first;
#define WANT(i) second
#define COUNT 1
#elif SHAPE == 3 // a loop over the texels of another
  for (i = 0; i < TEXELS; i++) image[AT(p, i)] = first;
  for (i = 0; i < TEXELS; i++) image[AT(p, i)] = second;
#define WANT(i) second
#define COUNT TEXELS
#elif SHAPE == 4 // each turn to the texel the turn before it stored to as well
  for (i = 0; i < TEXELS; i++) {
    image[AT(p, i)] = second;
    image[AT(p, i + 1)] = first;
  }
#define WANT(i) (i == TEXELS ? first : second)
#define COUNT (TEXELS + 1)
#elif SHAPE == 5 // each to a texel of its own
  for (i = 0; i < TEXELS; i += 2) {
    image[AT(p, i)] = first;
    image[AT(p, i + 1)] = second;
  }
#define WANT(i) (i & 1 ? second : first)
#define COUNT TEXELS
#elif SHAPE == 6 // as shape 4. x and y take turns in the image's halves and are elements of a vector that the shader reads again
  // after the loop
  uint4 at, base = p.xyyx;
  i = 0;
  [loop] while (true) {
    at = base ^ (uint4(128, 128, 5, 3) * i & uint4(128, 128, 511, 1023));
    image[AT(at.xy, 2 * i)] = second;
#if KIND == 1
    image[AT(at.xy + 128, 2 * i + 2)] = first; // past the image, or the next turn's first
#else
    image[AT((at.xy + 128 & 255), 2 * i + 2)] = first;
#endif
    if (++i >= TEXELS / 2 + zero) break;
  }
  // none of it is ever true. an operation of its own for each element keeps the compiler from comparing the vector
  if (at.y > 5000 || at.z == 4096 || (at.w & 4096)) InterlockedAdd(wrong[0], 1);
#define WANT(i) second
#define COUNT (TEXELS / 2)
#define STRIDE 2
#else // twice. a sum with all ones in it is a texel's address, unlike all ones, which the converter writes for none
  uint2 none = p * zero, all = ~0u;
  uint2 at = (p.x > 5000 ? all : none) + p, again = (p.y < 5000 ? all : none) + p + 1;
  image[AT(at, 0)] = first;
  image[AT(again, 0)] = second;
#define WANT(i) second
#define COUNT 1
#endif
}
#ifndef STRIDE
#define STRIDE 1
#endif
[numthreads(8, 8, 1)] void count(uint3 id : SV_DispatchThreadID) {
  for (uint i = 0; i < COUNT; i++)
    if (any(source[AT(id.xy, STRIDE * i)] != WANT(i))) InterlockedAdd(wrong[0], 1);
}
)hlsl";

static const struct {
  const char *name, *body;
  UINT fences;
} counted[] = {
    {"a constant", "LOOP(i) image[list[i]] = 0;", 0},
    {"a constant buffer's value", "LOOP(i) image[list[i]] = value;", 0},
    {"a value from before the loop", "uint mine = source[id]; LOOP(i) image[list[i]] = mine;", 0},
    {"a constant in two loops, to an array", "LOOP(k) LOOP(i) layers[uint3(list[i], k & 1)] = 0;", 0},
    {"a constant, twice in a turn", "LOOP(i) { image[list[i]] = 0; image[list[i + 1]] = 0; }", 0},
    {"a constant buffer's four values, to an array", "LOOP(i) layers[uint3(list[i], 0)] = color;", 0},
    {"another value in each turn", "LOOP(i) image[list[i]] = i;", 1},
    {"two values", "LOOP(i) { image[list[i]] = 0; image[list[i + 1]] = 1; }", 2},
    {"a value of the outer loop's turn", "LOOP(k) { uint mine = source[id + k]; LOOP(i) image[list[i]] = mine; }", 1},
    {"a constant, and another after the loop", "LOOP(i) image[list[i]] = 0; image[id] = 1;", 1},
    {"a value from memory the loop writes", "LOOP(i) { seen[i] = i; image[list[i]] = seen[value]; }", 1},
    {"a constant, through one of two views", "LOOP(i) views[value][list[i]] = 1;", 0},
    {"a constant, through another view in each turn", "LOOP(i) views[i][id] = 1;", 1},
    {"a constant, through two views", "views[count][id] = 1; views[value][id] = 1;", 1},
    {"four texels in four turns", "TURNS(4) image[id * 16 + AT(i, i / 2)] = i;", 0},
    {"four texels in eight turns", "TURNS(8) image[id * 16 + AT(i, i / 2 % 2)] = i;", 1},
    {"four texels in four turns, in a loop", "LOOP(k) TURNS(4) image[id * 16 + AT(i, i / 2)] = i + k;", 1},
    {"a second store to the next turn's texel",
     "TURNS(4) { image[id * 16 + AT(i, i / 2)] = i; image[id * 16 + AT(i, i / 2) + uint2(8, 0)] = i + 4; }", 1},
    {"columns half the mask apart", "image[id * 32 | (id & 31)] = 0; image[id * 32 | ((id + 16) & 31)] = 1;", 0},
    {"columns the mask apart", "image[id * 32 | (id & 31)] = 0; image[id * 32 | ((id + 32) & 31)] = 1;", 1},
    {"columns that may be the mask apart",
     "image[id * 32 | (id & 31)] = 0; image[id * 32 | ((id + count) & 31)] = 1;", 1},
    {"masked bits over others", "image[id * 32 | (id & 63)] = 0; image[id * 32 | ((id + 32) & 63)] = 1;", 1},
    {"two slices of one view", "TURNS(2) slices[value][uint3(id, 1 - i)] = i;", 0},
    {"two slices, each of another view", "TURNS(2) slices[i][uint3(id, 1 - i)] = i;", 1},
    {"two slices of two views", "slices[count][uint3(id, 1)] = 0; slices[value][uint3(id, 0)] = 1;", 1},
    {"two depths, each of another view", "TURNS(2) volumes[i][uint3(id, 1 - i)] = i;", 1},
    {"a typed buffer, another value in each turn", "LOOP(i) typed[0][list[i].x] = i;", 1},
    {"a typed buffer, a constant through one of two views", "LOOP(i) typed[value][list[i].x] = 1;", 0},
    {"a typed buffer, a constant through two views", "typed[count][id.x] = 1; typed[value][id.x] = 1;", 1},
    {"a typed buffer, elements that may be the same", "typed[0][id.x] = 0; typed[0][id.x + value] = 1;", 1},
    {"a typed buffer, two elements in a turn", "LOOP(i) { typed[0][i * 2] = 0; typed[0][i * 2 + 1] = 1; }", 0},
    // only the second store needs its fence, but the pass does not tell a later turn from an earlier one
    {"a typed buffer, the next turn's element", "LOOP(i) { typed[0][i] = 0; typed[0][i + 1] = 1; }", 2},
    {"a typed buffer, the next turn's element, after the loop",
     "uint i = 0; [loop] for (; i < count; i++) typed[0][i + 1] = 0; typed[0][i] = 1;", 1},
    {"a typed buffer, four elements in four turns", "TURNS(4) typed[0][id.x * 8 + i % 2 * 4 + i / 2] = i;", 0},
    {"a typed buffer, elements half the mask apart",
     "typed[0][id.x * 32 | (id.y & 31)] = 0; typed[0][id.x * 32 | ((id.y + 16) & 31)] = 1;", 0},
    {"a typed buffer, elements the mask apart",
     "typed[0][id.x * 32 | (id.y & 31)] = 0; typed[0][id.x * 32 | ((id.y + 32) & 31)] = 1;", 1},
    {"a typed buffer, three elements of one view", "TURNS(3) typed[value][id.x * 3 + 2 - i] = i;", 0},
    {"a typed buffer, two elements, each of another view", "TURNS(2) typed[i][id.x * 2 + 1 - i] = i;", 1},
    {"a typed buffer, two elements of two views", "typed[count][id.x + 1] = 0; typed[value][id.x] = 1;", 1},
};
static const char counted_hlsl[] = R"hlsl(
RWTexture2D<uint> image : register(u0);
RWTexture2DArray<float4> layers : register(u1);
RWStructuredBuffer<uint> seen : register(u2);
RWTexture2D<float4> views[2] : register(u3);
RWTexture2DArray<float4> slices[2] : register(u5);
RWTexture3D<float4> volumes[2] : register(u7);
RWBuffer<uint> typed[2] : register(u9);
StructuredBuffer<uint2> list : register(t0);
Texture2D<uint> source : register(t1);
cbuffer Constants : register(b0) { uint count, value; float4 color; }
#define LOOP(i) [loop] for (uint i = 0; i < count; i++)
#define TURNS(n) [loop] for (uint i = 0; i < n; i++)
#define AT(x, y) uint2((x) % 2 * 8, (y) * 8)
[numthreads(8, 8, 1)] void write(uint2 id : SV_DispatchThreadID) { BODY }
)hlsl";

// the fences of the stores in counted. the shaders do not run
static void
count_fences(ID3D12Device *device, Compiler &compiler) {
  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 11, 0, 0, 0},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 11},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 13}};
  D3D12_ROOT_PARAMETER table{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
  table.DescriptorTable = {3, ranges};
  auto rs = root_signature(device, {1, &table});
  if (!expect(rs, "root signature"))
    return;
  for (auto &each : counted) {
    step("the fences, %s", each.name);
    auto code = compiler.compile(counted_hlsl, "write", "cs", {"BODY=" + std::string(each.body)});
    if (!expect(!code.empty(), "shaders compile"))
      return;
    converted.clear();
    ComPtr<ID3D12PipelineState> pipeline;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(code)};
    if (!expect(SUCCEEDED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline))), "pipeline"))
      return;
    auto [stores, fences] = converted_stores();
    expect(stores && fences == each.fences, "the fences, %s: %u fences for %u stores, want %u", each.name, fences,
           stores, each.fences);
  }
}

// shapes 0 and 1: 1 through a UNORM view of each texel, then through an SNORM one. shapes 2 and 3: 0 and then 1 to a
// slice, which is the second of the first view and the first of the other
static const char views_hlsl[] = R"hlsl(
RWTexture2DArray<float4> views[2] : register(u0);
RWStructuredBuffer<uint> wrong : register(u2);
Texture2DArray<uint4> source : register(t0);
cbuffer Constants : register(b0) { uint one; }
[numthreads(8, 8, 1)] void write(uint2 id : SV_DispatchThreadID) {
#if SHAPE == 0
  [loop] for (uint i = 0; i < one * 2; i++) views[i][uint3(id, 0)] = 1;
#elif SHAPE == 1
  views[one - 1][uint3(id, 0)] = 1;
  views[one][uint3(id, 0)] = 1;
#elif SHAPE == 2
  [loop] for (uint i = 0; i < one * 2; i++) views[i][uint3(id, 1 - i)] = i;
#else
  views[one - 1][uint3(id, 1)] = 0;
  views[one][uint3(id, 0)] = 1;
#endif
}
[numthreads(8, 8, 1)] void count(uint2 id : SV_DispatchThreadID) {
  if (any(source[uint3(id, SHAPE / 2)] != (SHAPE < 2 ? 127 : 255))) InterlockedAdd(wrong[0], 1);
}
)hlsl";

static void
store_through_views(ID3D12Device *device, ID3D12CommandQueue *queue, Compiler &compiler) {
  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 2}};
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                   {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                   {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[0].DescriptorTable = {2, ranges};
  params[1].Descriptor = {2, 0};
  params[2].Constants = {0, 0, 1};
  auto rs = root_signature(device, {3, params});
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  ComPtr<ID3D12Resource> image;
  D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 2, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                           {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  if (!expect(rs && SUCCEEDED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap))) &&
                  SUCCEEDED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                            IID_PPV_ARGS(&image))),
              "two views: objects are made"))
    return;
  auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
  const UINT step_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_SHADER_RESOURCE_VIEW_DESC srv{
      DXGI_FORMAT_R8G8B8A8_UINT, D3D12_SRV_DIMENSION_TEXTURE2DARRAY, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
  };
  srv.Texture2DArray = {0, 1, 0, 2};
  // a table for shapes 0 and 1, and one for 2 and 3
  for (UINT table = 0; table < 2; table++) {
    for (UINT view = 0; view < 2; view++) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav{
          view && !table ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_UAV_DIMENSION_TEXTURE2DARRAY
      };
      uav.Texture2DArray = {0, view * table, 2 - view * table, 0};
      device->CreateUnorderedAccessView(image.Get(), nullptr, &uav, cpu);
      cpu.ptr += step_size;
    }
    device->CreateShaderResourceView(image.Get(), &srv, cpu);
    cpu.ptr += step_size;
  }

  for (UINT shape = 0; shape < 4; shape++) {
    step("two views, shape %u", shape);
    auto write = compiler.compile(views_hlsl, "write", "cs", {"SHAPE=" + std::to_string(shape)});
    auto count = compiler.compile(views_hlsl, "count", "cs", {"SHAPE=" + std::to_string(shape)});
    ComPtr<ID3D12PipelineState> write_pso, count_pso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC write_desc{rs.Get(), bytecode(write)}, count_desc{rs.Get(), bytecode(count)};
    if (!expect(!write.empty() && !count.empty() &&
                    SUCCEEDED(device->CreateComputePipelineState(&write_desc, IID_PPV_ARGS(&write_pso))) &&
                    SUCCEEDED(device->CreateComputePipelineState(&count_desc, IID_PPV_ARGS(&count_pso))),
                "two views: pipelines are made"))
      return;
    auto result = buffer(device, D3D12_HEAP_TYPE_DEFAULT, 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto readback = buffer(device, D3D12_HEAP_TYPE_READBACK, 4, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    if (!expect(result && readback && SUCCEEDED(forget(readback.Get())) &&
                    SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                             IID_PPV_ARGS(&allocator))) &&
                    SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                        IID_PPV_ARGS(&commands))),
                "two views: buffers are made"))
      return;
    ID3D12DescriptorHeap *heaps[] = {heap.Get()};
    commands->SetDescriptorHeaps(1, heaps);
    commands->SetComputeRootSignature(rs.Get());
    auto table = heap->GetGPUDescriptorHandleForHeapStart();
    table.ptr += shape / 2 * 3 * step_size;
    commands->SetComputeRootDescriptorTable(0, table);
    commands->SetComputeRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
    commands->SetComputeRoot32BitConstant(2, 1, 0);
    for (UINT round = 0; round < rounds; round++) {
      commands->SetPipelineState(write_pso.Get());
      commands->Dispatch(size / 8, size / 8, 1);
      transition(commands.Get(), image.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      commands->SetPipelineState(count_pso.Get());
      commands->Dispatch(size / 8, size / 8, 1);
      transition(commands.Get(), image.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    transition(commands.Get(), result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyResource(readback.Get(), result.Get());
    const UINT *got;
    if (!expect(SUCCEEDED(submit(device, queue, commands.Get())) &&
                    SUCCEEDED(readback->Map(0, nullptr, (void **)&got)),
                "two views: the texels are counted"))
      return;
    expect(!got[0], "two views, shape %u: %u texels do not hold the last store", shape, got[0]);
    readback->Unmap(0, nullptr);
  }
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
  count_fences(device.Get(), compiler);
  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 1}};
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                   {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                   {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[0].DescriptorTable = {2, ranges};
  params[1].Descriptor = {1, 0};
  params[2].Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {3, params});
  if (!expect(rs, "root signature"))
    return verdict();
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  store_through_views(device.Get(), queue.Get(), compiler);

  // both values are exact in every format. R11G11B10_FLOAT and R16G16_FLOAT are not among the formats every device
  // loads from a UAV, and storing to them twice needs no load
  static const struct {
    const char *name;
    DXGI_FORMAT format;
    UINT bytes;
    const char *type, *first, *second;
  } formats[] = {
      {"R32_UINT", DXGI_FORMAT_R32_UINT, 4, "uint", "1", "2"},
      {"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM, 4, "float4", "float4(1,0,1,0)", "float4(0,1,0,1)"},
      {"R16G16_FLOAT", DXGI_FORMAT_R16G16_FLOAT, 4, "float2", "float2(0.25,0.5)", "float2(0.75,2)"},
      {"R11G11B10_FLOAT", DXGI_FORMAT_R11G11B10_FLOAT, 4, "float3", "float3(0.25,0.5,1)", "float3(0.75,2,3)"},
      {"R32G32B32A32_FLOAT", DXGI_FORMAT_R32G32B32A32_FLOAT, 16, "float4", "float4(1,2,3,4)", "float4(5,6,7,8)"},
  };
  static const char *kinds[] = {"texture", "array", "buffer"};
  for (auto &format : formats)
    for (UINT kind = 0; kind < 3; kind++)
      for (UINT shape = 0; shape < 8; shape++) {
        // a group of one thread, and of a whole SIMD group and more
        UINT group = shape & 1 ? 1 : 8;
        step("%s %s, shape %u", format.name, kinds[kind], shape);
        std::vector<std::string> defines{
            "T=" + std::string(format.type), "FIRST=" + std::string(format.first),
            "SECOND=" + std::string(format.second), "KIND=" + std::to_string(kind), "SHAPE=" + std::to_string(shape),
            "GROUP=" + std::to_string(group), "SIZE=" + std::to_string(size), "TEXELS=" + std::to_string(texels)
        };
        auto write = compiler.compile(hlsl, "write", "cs", defines);
        auto count = compiler.compile(hlsl, "count", "cs", defines);
        if (!expect(!write.empty() && !count.empty(), "shaders compile"))
          return verdict();
        converted.clear();
        ComPtr<ID3D12PipelineState> write_pso, count_pso;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{rs.Get(), bytecode(write)};
        CHECK(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&write_pso)));
        pso.CS = bytecode(count);
        CHECK(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&count_pso)));

        const UINT layers = texels + 1, elements = size * size * layers;
        ComPtr<ID3D12Resource> image;
        if (kind == 2) {
          image = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, UINT64(elements) * format.bytes,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        } else {
          D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
          D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, kind ? size : size * layers,
                                   UINT16(kind ? layers : 1), 1, format.format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
          CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&image)));
        }
        auto result = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 4, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!expect(image && result && readback, "resources are made"))
          return verdict();
        CHECK(forget(readback.Get()));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{format.format, D3D12_UAV_DIMENSION_BUFFER};
        uav.Buffer.NumElements = elements;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{
            format.format, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
        };
        srv.Buffer.NumElements = elements;
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        device->CreateUnorderedAccessView(image.Get(), nullptr, kind == 2 ? &uav : nullptr, cpu);
        cpu.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        device->CreateShaderResourceView(image.Get(), kind == 2 ? &srv : nullptr, cpu);

        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&list)));
        ID3D12DescriptorHeap *heaps[] = {heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(rs.Get());
        list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        list->SetComputeRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstant(2, 0, 0);
        for (UINT round = 0; round < rounds; round++) {
          list->SetPipelineState(write_pso.Get());
          list->Dispatch(size / group, size / group, 1);
          transition(list.Get(), image.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
          list->SetPipelineState(count_pso.Get());
          list->Dispatch(size / 8, size / 8, 1);
          transition(list.Get(), image.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        transition(list.Get(), result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyResource(readback.Get(), result.Get());
        CHECK(submit(device.Get(), queue.Get(), list.Get()));
        const UINT *got;
        CHECK(readback->Map(0, nullptr, (void **)&got));
        expect(!got[0], "%s %s, shape %u: %u texels do not hold the last store", format.name, kinds[kind], shape,
               got[0]);
        readback->Unmap(0, nullptr);
        if (shape >= 6) {
          auto [stores, fences] = converted_stores();
          const UINT last = shape == 7; // no store follows it
          expect(stores && fences + last == stores, "%s %s, shape %u: %u fences after %u stores, want %u without one",
                 format.name, kinds[kind], shape, fences, stores, last);
        }
      }
  return verdict();
}
