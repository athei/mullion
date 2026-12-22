// contract: what the shaders of a ray store to a globallycoherent texture, with a memory barrier after it, the shaders
// that run after them on the thread see, and store over: "Memory operations (stores, atomics) performed by the caller
// can be guaranteed to be visible to the callee with a DeviceMemoryBarrier() in the caller after writes. The UAV must
// be declared [globallycoherent]", and "Memory operations performed by the callee can similarly be guaranteed to be
// visible to the caller (and any subsequent calls made by the caller)" (DXR functional specification, "Execution and
// memory ordering", https://microsoft.github.io/DirectX-Specs/d3d/Raytracing.html#execution-and-memory-ordering).
// Metal can keep the first of two stores to a texel unless a texture fence is between them (d3d12_store_order), and
// each shader is a Metal function of its own, so the converter must fence a shader's only store as well. with the ray
// generation shader in a library of its own it does not see the other shaders' stores at all. an M5 Max kept the last
// store between these shaders without the fence too, so the values do not show a missing one: the test also looks for
// the fence in each converted shader that stores. only the ray generation shader's last store needs none.
// - shape 0: the ray generation shader stores, then the closest hit or miss shader of its ray
// - shape 1: the closest hit or miss shader of a first ray, then the same shader for a second
// - shape 2: the ray generation shader, then a callable shader
// - shape 3: the closest hit or miss shader, and the ray generation shader reads the texel
#include "converted_library.hpp"
#include "d3d12_rays.hpp"

static constexpr UINT size = 256, rounds = 8, shapes = 4;
static const char hlsl[] = R"hlsl(
RaytracingAccelerationStructure scene : register(t0);
globallycoherent RWTexture2D<uint> image : register(u0);
RWTexture2D<uint> seen : register(u1);
// the values of each round are its own, so none of the round before is taken for one of them
cbuffer Round : register(b0) { uint number; };
#define FIRST (2 * number + 1)
#define SECOND (2 * number + 2)
void store(uint value) {
  image[DispatchRaysIndex().xy] = value;
  DeviceMemoryBarrier();
}
struct Payload { uint value; };
#if PART != 2
[shader("raygeneration")] void raygen() {
  uint2 p = DispatchRaysIndex().xy;
  // every other ray meets the scene's first triangle, the rest nothing
  RayDesc ray = { float3(p.x & 1 ? 1000 : 0.6, 0.6, -10), 0, float3(0, 0, 1), 100 };
  Payload payload = { SECOND };
#if SHAPE == 0
  store(FIRST);
  TraceRay(scene, RAY_FLAG_FORCE_OPAQUE, 1, 0, 0, 0, ray, payload);
#elif SHAPE == 1
  payload.value = FIRST;
  TraceRay(scene, RAY_FLAG_FORCE_OPAQUE, 1, 0, 0, 0, ray, payload);
  payload.value = SECOND;
  TraceRay(scene, RAY_FLAG_FORCE_OPAQUE, 1, 0, 0, 0, ray, payload);
#elif SHAPE == 2
  store(FIRST);
  CallShader(0, payload);
#else
  TraceRay(scene, RAY_FLAG_FORCE_OPAQUE, 1, 0, 0, 0, ray, payload);
  seen[p] = image[p];
#endif
}
#endif
#if PART != 1
[shader("closesthit")]
void hit(inout Payload p, in BuiltInTriangleIntersectionAttributes a) { store(p.value); }
[shader("miss")] void miss(inout Payload p) { store(p.value); }
[shader("callable")] void called(inout Payload p) { store(p.value); }
#endif
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler) || !compiler.dxc) {
    printf("skipped: ray tracing libraries need DXC\n");
    return 77;
  }
  // a stored shader would not be converted
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "0");
  ComPtr<ID3D12Device5> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5));
  if (options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_0) {
    printf("skipped: no ray tracing\n");
    return 77;
  }
  if (!expect(observe_shaders(), "the converted shaders are observed"))
    return verdict();
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList4> list;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  step("build the scene");
  RayScene scene;
  CHECK(scene.create(device.Get()));
  scene.build(list.Get(), scene.triangle_inputs, scene.triangle_memory.Get());
  scene.build(list.Get(), scene.box_inputs, scene.box_memory.Get());
  scene.build_scene(list.Get(), scene.triangle_memory.Get(), scene.box_memory.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2};
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_SRV}, {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                   {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[1].DescriptorTable = {1, &range};
  params[2].Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {3, params});
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  ComPtr<ID3D12Resource> images[2];
  auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
  for (auto &image : images) {
    D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&image)));
    device->CreateUnorderedAccessView(image.Get(), nullptr, nullptr, cpu);
    cpu.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  }
  const UINT row = size * sizeof(UINT), bytes = row * size;
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, rounds * bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  enum { RayGeneration, Miss, HitGroup, Callable, Records };
  const UINT stride = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
  auto tables = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, Records * stride, D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(rs && readback && tables, "resources are made"))
    return verdict();
  uint8_t *table;
  CHECK(tables->Map(0, nullptr, (void **)&table));

  for (UINT libraries = 1; libraries <= 2; libraries++)
    for (UINT shape = 0; shape < shapes; shape++) {
      step("shape %u, %u librar%s", shape, libraries, libraries == 1 ? "y" : "ies");
      std::string code[2];
      D3D12_DXIL_LIBRARY_DESC library[2]{};
      for (UINT i = 0; i < libraries; i++) {
        code[i] = compiler.compile(
            hlsl, "", "lib_6_3",
            {"SHAPE=" + std::to_string(shape), "PART=" + std::to_string(libraries == 1 ? 0 : i + 1)}
        );
        if (!expect(!code[i].empty(), "the library compiles"))
          return verdict();
        library[i].DXILLibrary = bytecode(code[i]);
      }
      D3D12_HIT_GROUP_DESC group{L"group", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr, L"hit"};
      D3D12_RAYTRACING_SHADER_CONFIG shader_config{sizeof(UINT), sizeof(float) * 2};
      D3D12_RAYTRACING_PIPELINE_CONFIG pipeline_config{1};
      D3D12_GLOBAL_ROOT_SIGNATURE global{rs.Get()};
      D3D12_STATE_SUBOBJECT subobjects[] = {
          {D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &group},
          {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shader_config},
          {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipeline_config},
          {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &global},
          {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &library[0]},
          {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &library[1]},
      };
      D3D12_STATE_OBJECT_DESC desc{D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 4 + libraries, subobjects};
      ComPtr<ID3D12StateObject> state;
      ComPtr<ID3D12StateObjectProperties> properties;
      converted.clear();
      CHECK(device->CreateStateObject(&desc, IID_PPV_ARGS(&state)));
      auto [stores, fences] = converted_stores();
      // each shader that stores does so once: the hit, miss and callable shader, and the ray generation shader in each
      // shape but one. in a library of their own the first three are the same in each shape, and may be kept
      const UINT storing = (shape != 1) + (libraries == 1 || shape == 0 ? 3 : 0), last = shape == 3;
      expect(stores >= storing && fences + last == stores,
             "shape %u, %u libraries: %u fences after %u stores, want at least %u stores and %u without one",
             shape, libraries, fences, stores, storing, last);
      CHECK(state.As(&properties));
      const wchar_t *names[Records] = {L"raygen", L"miss", L"group", L"called"};
      for (UINT i = 0; i < Records; i++) {
        auto identifier = properties->GetShaderIdentifier(names[i]);
        if (!expect(!!identifier, "identifier of %ls", names[i]))
          return verdict();
        memcpy(table + i * stride, identifier, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
      }

      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      ID3D12DescriptorHeap *heaps[] = {heap.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(rs.Get());
      list->SetComputeRootShaderResourceView(0, scene.scene_memory->GetGPUVirtualAddress());
      list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
      list->SetPipelineState1(state.Get());
      auto at = [&](UINT record) { return tables->GetGPUVirtualAddress() + record * stride; };
      D3D12_DISPATCH_RAYS_DESC dispatch{{at(RayGeneration), stride}, {at(Miss), stride, stride},
                                        {at(HitGroup), stride, stride}, {at(Callable), stride, stride}, size, size, 1};
      auto source = images[shape == 3].Get();
      for (UINT round = 0; round < rounds; round++) {
        list->SetComputeRoot32BitConstant(2, round, 0);
        list->DispatchRays(&dispatch);
        transition(list.Get(), source, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION from{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = {round * bytes, {DXGI_FORMAT_R32_UINT, size, size, 1, row}};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        transition(list.Get(), source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      CHECK(forget(readback.Get()));
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      const UINT *got;
      CHECK(readback->Map(0, nullptr, (void **)&got));
      UINT hits = 0, misses = 0;
      for (UINT i = 0; i < rounds * size * size; i++)
        if (got[i] != 2 * (i / (size * size)) + 2)
          (i & 1 ? misses : hits)++;
      expect(!hits && !misses, "shape %u, %u libraries: %u texels of rays that hit and %u of rays that miss are wrong",
             shape, libraries, hits, misses);
      readback->Unmap(0, nullptr);
    }
  return verdict();
}
