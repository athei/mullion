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
// values do not always show a missing one: the test also looks for them in the converted shader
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
        if (shape >= 6 && kind < 2) {
          auto [stores, fences] = converted_stores();
          const UINT last = shape == 7; // no store follows it
          expect(stores && fences + last == stores, "%s %s, shape %u: %u fences after %u stores, want %u without one",
                 format.name, kinds[kind], shape, fences, stores, last);
        }
      }
  return verdict();
}
