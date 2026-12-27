// contract: when a thread stores to a texel after its own atomic on it, the store's value stays, and when it reads the
// texel after or before its own atomic, it reads what was there then, with no barrier between the two: barriers are for
// the order "as seen by others" (D3D11.3 functional specification, 7.14.4 Global vs Group/Local Coherency on Non-Atomic
// UAV Reads). a store past the resource writes nothing (22.17.8 store_uav_typed).
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#7.14.4
// Metal does not order texture.write() after an atomic, with a texture fence between them or without: an M5 Max lost up
// to 99.8% of the stores. the converter writes an atomic store, or puts a fence over device memory before the store
// where Metal has no atomic store or nothing shows that the texture is one Metal's atomics work on. a missing fence
// does not always lose a store, so the test also looks for either in the converted shader
#include "converted_library.hpp"

static constexpr UINT size = 256, texels = 8, layers = texels + 1, elements = size * size * layers, rounds = 8;
static const char hlsl[] = R"hlsl(
cbuffer Constants : register(b0) { uint zero, one, round; }
#if KIND == 0
#define UAV RWTexture2D
#define SRV Texture2D
#define AT(p, i) uint2((p).x, (p).y + (i) * SIZE)
#define OUTSIDE(p) AT((p) + uint2(SIZE, 0), 0)
#elif KIND == 1
#define UAV RWTexture2DArray
#define SRV Texture2DArray
#define AT(p, i) uint3(p, i)
#define OUTSIDE(p) AT((p) + uint2(SIZE, 0), 0)
#else
#define UAV RWBuffer
#define SRV Buffer
#define AT(p, i) (((i) * SIZE + (p).y) * SIZE + (p).x)
#define OUTSIDE(p) AT(p, TEXELS + 1)
#endif
UAV<T> image : register(u0);
UAV<T> views[2] : register(u0, space1);
SRV<READ> source : register(t0);
RWStructuredBuffer<uint> wrong : register(u1);
#define FIRST 0
#define COUNT 1
#define WANT(p) READ(2, HIGH)
#if SHAPE == 10
void write(float4 position : SV_Position) {
  uint2 p = uint2(position.xy);
#else
[numthreads(GROUP, GROUP, 1)] void write(uint3 id : SV_DispatchThreadID) {
  uint2 p = id.xy;
#endif
#if SHAPE == 0 // at an address the compiler cannot tell is the same
  InterlockedMax(image[AT(p, 0)], GREATER);
  image[AT(p, zero)] = STORED;
#elif SHAPE == 1 // each turn's store to the texel of the atomic of the turn before it, the last one after the loop
#undef COUNT
#define COUNT TEXELS
  uint i;
  [loop] for (i = 0; i < TEXELS - 1 + zero; i++) {
    InterlockedAdd(image[AT(p, i + 1)], 5);
    image[AT(p, i)] = 2;
  }
  image[AT(p, i)] = 2;
#elif SHAPE == 2 // an atomic in a branch
  [branch] if (one) InterlockedAdd(image[AT(p, 0)], 5);
  image[AT(p, zero)] = 2;
#elif SHAPE == 3 || SHAPE == 4 // through another descriptor, 3: of the same texture, 4: of another one
  InterlockedAdd(views[zero][AT(p, 0)], 5);
  views[one][AT(p, zero)] = 2;
#elif SHAPE == 5 // every other thread stores past the resource
#undef WANT
#define WANT(p) READ((p).x & 1 ? 3 : 2, 0)
  image[AT(p, 0)] = 1;
  InterlockedAdd(image[AT(p, 0)], 2);
  image[p.x & 1 ? OUTSIDE(p) : AT(p, zero)] = 2;
#elif SHAPE == 6 // before the atomic of each turn
#undef COUNT
#define COUNT TEXELS
  [loop] for (uint i = 0; i < TEXELS + zero; i++) {
    image[AT(p, i)] = 1;
    InterlockedAdd(image[AT(p, i * one)], 1);
  }
#elif SHAPE == 7 // the thread reads its store
#undef COUNT
#define COUNT 2
  InterlockedAdd(image[AT(p, 0)], 5);
  image[AT(p, zero)] = 2;
  image[AT(p, 1)] = image[AT(p, zero)];
#elif SHAPE == 8 // as 4, and the atomic behind the store is in a later turn, through another descriptor. DXIL has
                 // one handle for both
  InterlockedAdd(views[zero][AT(p, 0)], 5);
  uint i = 0;
  [loop] while (true) {
    UAV<T> view = views[one - i];
    view[AT(p, zero)] = 2;
    if (i < one) {
      i++;
      continue;
    }
    InterlockedAdd(view[AT(p, 0)], 5);
    break;
  }
#elif SHAPE == 11 // every other thread stores to the texels next to the atomics' twice, the first time where that is
                  // not known
#undef COUNT
#define COUNT TEXELS
  if (p.x & 1) return;
  [loop] for (uint i = 0; i < TEXELS + zero; i++) {
    InterlockedAdd(image[AT(p, i)], 5);
    image[AT(p, i * one)] = 2;
    image[AT(p + uint2(one, 0), i)] = 1;
    image[AT(p + uint2(1, 0), i)] = 2;
  }
#elif SHAPE == 12 // after a loop of atomics, each store a constant apart from the last one's texel
#undef COUNT
#define COUNT TEXELS
  uint i = 0;
  [loop] do {
    InterlockedAdd(image[AT(p, i)], 5);
    i++;
  } while (i < TEXELS + zero);
  [unroll] for (uint back = 1; back <= TEXELS; back++) image[AT(p, i - back)] = 2;
#elif SHAPE == 13 // the thread reads its atomic's texel, and stores what the atomic added to it
#undef FIRST
#undef COUNT
#define FIRST 1
#define COUNT 2
  T before;
  InterlockedAdd(image[AT(p, 0)], 2, before);
  image[AT(p, 1)] = image[AT(p, zero)] - before;
#elif SHAPE == 14 // the thread reads the texel before its atomic
#undef FIRST
#undef COUNT
#define FIRST 1
#define COUNT 2
  T before, old = image[AT(p, zero)];
  InterlockedAdd(image[AT(p, 0)], 5, before);
  image[AT(p, 1)] = old - before + 2;
#elif SHAPE == 15 || SHAPE == 16 // the thread reads the texel before its store, 16: which can be of the value read
#undef FIRST
#undef COUNT
#define FIRST 1
#define COUNT 2
  T old = image[AT(p, zero)], next = round + 1;
#if SHAPE == 16
  [branch] if (!one) {
    wrong[0] = 1;
    next = old;
  }
#endif
  image[AT(p, 0)] = next;
  image[AT(p, 1)] = old - round + 2;
#elif SHAPE == 17 // as 15, through two descriptors of the texture
#undef FIRST
#undef COUNT
#define FIRST 1
#define COUNT 2
  T old = views[zero][AT(p, zero)];
  views[one][AT(p, 0)] = round + 1;
  views[one][AT(p, 1)] = old - round + 2;
#elif SHAPE == 18 // as 15, with an atomic on another texel between the two that does not use the value read
#undef FIRST
#undef COUNT
#define FIRST 1
#define COUNT 2
  T old = image[AT(p, 0)];
  InterlockedAdd(image[AT(p, 2)], 5);
  image[AT(p, 0)] = round + 1;
  image[AT(p, 1)] = old - round + 2;
#else // the thread ends between the store and the atomic, which is on a texture that Direct3D has no atomic for
  [loop] for (uint i = 0; i < TEXELS; i++) {
    image[AT(p, i)] = 2;
#if SHAPE == 9
    if (one) return;
#else
    if (one) discard;
#endif
    InterlockedAdd(image[AT(p, i * one)], 1);
  }
#endif
}
float4 screen(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
[numthreads(8, 8, 1)] void count(uint3 id : SV_DispatchThreadID) {
  for (uint i = FIRST; i < COUNT; i++)
    if (any(source[AT(id.xy, i)] != WANT(id.xy))) InterlockedAdd(wrong[0], 1);
}
)hlsl";

struct Type {
  const char *name;
  DXGI_FORMAT format;
  UINT bytes;
  const char *type, *read;           // what the shader stores, and its two halves, of which 32 bits have only one
  const char *greater, *stored, *high; // what an atomic leaves, what the store writes and that one's second half
};

static UINT
calls(const std::string &assembly, const char *name) {
  UINT found = 0;
  std::istringstream lines(assembly);
  for (std::string line; std::getline(lines, line);)
    found += line.find(" call ") != line.npos && line.find(name) != line.npos;
  return found;
}

static ComPtr<ID3D12Resource>
make_image(ID3D12Device *device, UINT kind, DXGI_FORMAT format, UINT bytes) {
  if (kind == 2)
    return buffer(device, D3D12_HEAP_TYPE_DEFAULT, UINT64(elements) * bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, kind ? size : size * layers,
                           UINT16(kind ? layers : 1), 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ComPtr<ID3D12Resource> image;
  device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                  IID_PPV_ARGS(&image));
  return image;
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
  D3D12_FEATURE_DATA_D3D12_OPTIONS9 optional{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &optional, sizeof(optional));
  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 1},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 1, 2}};
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                   {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                   {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[0].DescriptorTable = {UINT(std::size(ranges)), ranges};
  params[1].Descriptor = {1, 0};
  params[2].Constants = {0, 0, 3};
  auto rs = root_signature(device.Get(), {3, params});
  if (!expect(rs, "root signature"))
    return verdict();
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

  static const Type types[] = {{"R32_UINT", DXGI_FORMAT_R32_UINT, 4, "uint", "uint2", "5", "2", "0"},
                               {"R32_SINT", DXGI_FORMAT_R32_SINT, 4, "int", "int2", "5", "2", "0"},
                               {"R32G32_UINT", DXGI_FORMAT_R32G32_UINT, 8, "uint64_t", "uint2",
                                "0x500000005ull", "0x100000002ull", "1"}};
  // one that the views of Direct3D have a store for and no atomic
  static const Type plain{"R16_UINT", DXGI_FORMAT_R16_UINT, 2, "uint", "uint2", "5", "2", "0"};
  static const char *kinds[] = {"texture", "array", "buffer"};
  for (auto &type : types)
    for (UINT kind = 0; kind < 3; kind++)
      for (UINT shape = 0; shape < 19; shape++) {
        const bool wide = type.bytes == 8;
        // Direct3D has 64-bit atomics from shader model 6.6 on. the native ones are unread maxima and minima, so only
        // shape 0. the others work on a buffer's memory, while its loads and stores are on texels: 13 uses the result,
        // which takes a lock, and the rest do not
        const bool in_memory = wide && kind == 2 && (shape == 1 || shape == 2 || shape == 6 || shape == 13 || shape == 14);
        if (wide && ((shape && !in_memory) || !compiler.dxc || !optional.AtomicInt64OnTypedResourceSupported))
          continue;
        const bool narrow = shape == 4 || (shape >= 8 && shape <= 10), pixels = shape == 10;
        if (narrow && type.format != DXGI_FORMAT_R32_UINT)
          continue;
        auto &stored = narrow ? plain : type;
        // a group of one thread, and of a whole SIMD group and more
        const UINT group = shape & 1 ? 1 : 8;
        step("%s %s, shape %u", type.name, kinds[kind], shape);
        std::vector<std::string> defines{"T=" + std::string(type.type),        "READ=" + std::string(type.read),
                                         "KIND=" + std::to_string(kind),       "SHAPE=" + std::to_string(shape),
                                         "GROUP=" + std::to_string(group),     "SIZE=" + std::to_string(size),
                                         "TEXELS=" + std::to_string(texels),   "GREATER=" + std::string(type.greater),
                                         "STORED=" + std::string(type.stored), "HIGH=" + std::string(shape ? "0" : type.high)};
        const char *profile = wide ? "cs_6_6" : "cs";
        auto write = compiler.compile(hlsl, "write", pixels ? "ps" : profile, defines);
        auto count = compiler.compile(hlsl, "count", profile, defines);
        auto screen = compiler.compile(hlsl, "screen", "vs", defines);
        if (!expect(!write.empty() && !count.empty() && !screen.empty(), "shaders compile"))
          return verdict();
        converted.clear();
        ComPtr<ID3D12PipelineState> write_pso, count_pso;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{rs.Get(), bytecode(write)};
        if (pixels) {
          D3D12_GRAPHICS_PIPELINE_STATE_DESC draw{rs.Get(), bytecode(screen), bytecode(write)};
          draw.SampleMask = ~0u;
          draw.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
          draw.RasterizerState.DepthClipEnable = TRUE;
          draw.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
          draw.SampleDesc = {1, 0};
          CHECK(device->CreateGraphicsPipelineState(&draw, IID_PPV_ARGS(&write_pso)));
        } else {
          CHECK(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&write_pso)));
        }
        pso.CS = bytecode(count);
        CHECK(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&count_pso)));

        auto image = make_image(device.Get(), kind, stored.format, stored.bytes);
        auto other = make_image(device.Get(), kind, type.format, type.bytes);
        auto result = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 4, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!expect(image && other && result && readback, "resources are made"))
          return verdict();
        CHECK(forget(readback.Get()));
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto view = [&](UINT at, ID3D12Resource *resource, DXGI_FORMAT format) {
          D3D12_UNORDERED_ACCESS_VIEW_DESC uav{format, D3D12_UAV_DIMENSION_BUFFER};
          uav.Buffer.NumElements = elements;
          device->CreateUnorderedAccessView(resource, nullptr, kind == 2 ? &uav : nullptr, {cpu.ptr + at * stride});
        };
        view(0, image.Get(), stored.format);
        view(2, narrow ? other.Get() : image.Get(), type.format);
        view(3, image.Get(), stored.format);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{
            stored.format, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
        };
        srv.Buffer.NumElements = elements;
        device->CreateShaderResourceView(image.Get(), kind == 2 ? &srv : nullptr, {cpu.ptr + stride});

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
        const UINT constants[] = {0, 1};
        list->SetComputeRoot32BitConstants(2, 2, constants, 0);
        list->SetGraphicsRootSignature(rs.Get());
        list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        list->SetGraphicsRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
        list->SetGraphicsRoot32BitConstants(2, 2, constants, 0);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT viewport{0, 0, size, size, 0, 1};
        const D3D12_RECT scissor{0, 0, size, size};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        for (UINT round = 0; round < rounds; round++) {
          list->SetPipelineState(write_pso.Get());
          list->SetComputeRoot32BitConstant(2, round, 2);
          if (pixels)
            list->DrawInstanced(3, 1, 0, 0);
          else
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
        expect(!got[0], "%s %s, shape %u: %u texels do not hold what the last store in them wrote", type.name,
               kinds[kind], shape, got[0]);
        readback->Unmap(0, nullptr);

        const auto assembly = converted_calls(converted);
        // over device and texture memory
        const UINT both = calls(assembly, "@air.atomic.fence(i32 5,");
        expect(!in_memory || both >= 2, "%s %s, shape %u: %u fences over both memories, want one on each side", type.name,
               kinds[kind], shape, both);
        if (in_memory)
          continue;
        const UINT atomic = calls(assembly, "@air.atomic_store_explicit_texture"),
                   fences = calls(assembly, "@air.atomic.fence");
        if (wide || narrow || shape == 2 || shape == 3)
          expect(!atomic && fences, "%s %s, shape %u: %u atomic stores and %u fences, want fences alone", type.name,
                 kinds[kind], shape, atomic, fences);
        else if (shape < 13)
          expect(atomic, "%s %s, shape %u: no atomic store", type.name, kinds[kind], shape);
        // a fence in each turn makes a long loop slow enough to hang the GPU in some stages, and only a read has one
        // before itself, over both memories
        const UINT textures = calls(assembly, "@air.fence_texture");
        expect(shape != 6 || !(fences + textures), "%s %s, shape 6: %u fences and %u texture fences", type.name,
               kinds[kind], fences, textures);
        // a write after the atomic stores is as lost as one after another atomic
        const UINT writes = calls(assembly, "@air.write_texture");
        expect(shape != 11 || !writes, "%s %s, shape 11: %u stores are no atomic store", type.name, kinds[kind],
               writes);
        expect((shape != 7 && shape != 13 && shape != 17) || fences == 1, "%s %s, shape %u: %u fences, want 1",
               type.name, kinds[kind], shape, fences);
        // the store that uses the value read has none before it, and one behind it if it is no atomic store
        expect(shape < 7 || shape == 8 || shape == 17 || narrow || textures == writes + (shape >= 14),
               "%s %s, shape %u: %u texture fences and %u stores", type.name, kinds[kind], shape, textures, writes);
      }
  return verdict();
}
