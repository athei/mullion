// contract: 64-bit atomics on one word happen one after another. "The value in dst1 memory before addition is returned to
// dst0" (D3D11.3 22.17.24 imm_atomic_iadd, and so for the others), and shader model 6.6 has 64-bit ones that "otherwise
// function exactly as the originals" (DirectX-Specs, HLSL SM 6.6 Int64 and Float Atomics).
// THREADS threads each do one atomic on one word, with an operand of their own, and keep what it returned. an order of
// them exists where the steps, each from the value returned to the value it makes of that, are one walk from the word's
// first value to its last: each value is left as often as it is reached, but for the two ends, and all are connected.
// the lanes of a SIMD group may do their steps at once, and then have to return what one after another would have.
// every operation, on a typed buffer, a raw buffer, a texture and groupshared memory.
// a minimum or maximum that asks for no value leaves the smallest or largest of the first value and all operands. Metal
// has one from Apple8 on, so the device has SM50_SHADER_FLAG_NO_ATOMIC_MINMAX64, with which it is done as on Apple7: a
// thread whose operand the word's high half is past leaves without the lock. so half of their cases have operands of four
// high halves, two of them negative, where the low half decides. each thread then loads the word, and must not get one
// that its own operand would still change: "locally coherent" is a thread's own order (D3D11.3 7.14.4). a missing fence
// does not always show in the value, so the test also looks for it before the load of a typed buffer
#include "converted_library.hpp"
#include <functional>
#include <map>

static constexpr UINT group = 256, groups = 16;

static const char hlsl[] = R"hlsl(
#if KIND == 0
RWBuffer<T> typed : register(u0);
#define WORD typed[0]
#elif KIND == 1
RWStructuredBuffer<T> plain : register(u0);
#define WORD plain[0]
#elif KIND == 2
RWTexture2D<T> texels : register(u0);
#define WORD texels[uint2(0, 0)]
#else
RWStructuredBuffer<T> plain : register(u0);
groupshared T shared_word;
#define WORD shared_word
#endif
RWStructuredBuffer<T> returned : register(u1);
StructuredBuffer<T> operands : register(t0);
[numthreads(GROUP, 1, 1)]
void cs(uint t : SV_DispatchThreadID, uint i : SV_GroupIndex) {
#if KIND == 3
  if (i == 0) shared_word = plain[0];
  GroupMemoryBarrierWithGroupSync();
#endif
#if UNREAD
  OP(WORD, operands[t]);
  returned[t] = WORD;
#else
  OP(WORD, operands[t], returned[t]);
#endif
#if KIND == 3
  GroupMemoryBarrierWithGroupSync();
  if (i == 0) plain[0] = shared_word;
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
  SetEnvironmentVariableA("MULLION_SHADER_FLAGS", std::to_string(SM50_SHADER_FLAG_NO_ATOMIC_MINMAX64).c_str());
  // a stored shader would not be converted
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "0");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS9 options{};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options, sizeof(options))) ||
      !options.AtomicInt64OnTypedResourceSupported || !options.AtomicInt64OnGroupSharedSupported) {
    printf("skipped: no 64-bit atomics on typed resources and groupshared memory\n");
    return 77;
  }
  if (!expect(observe_shaders(), "the converted shaders are observed"))
    return verdict();

  // random operands, but one bit for `and` and `or`, which would soon change nothing
  struct Op {
    const char *name;
    bool is_signed;
    UINT64 first;
    std::function<UINT64(UINT)> operand;
    std::function<UINT64(UINT64, UINT64)> after;
    bool unread = false;
  };
  auto random = [](UINT t) {
    UINT64 v = (t + 1) * 0x9e3779b97f4a7c15ull;
    v = (v ^ v >> 30) * 0xbf58476d1ce4e5b9ull;
    return v ^ v >> 31;
  };
  auto close = [&](UINT t) { return UINT64(int(random(t) >> 32 & 3) - 2) << 32 | UINT(random(t)); };
  std::vector<Op> ops = {
      {"InterlockedAdd", false, 5, random, [](UINT64 a, UINT64 b) { return a + b; }},
      {"InterlockedAnd", false, ~0ull, [](UINT t) { return ~(1ull << t % 64); }, [](UINT64 a, UINT64 b) { return a & b; }},
      {"InterlockedOr", false, 0, [](UINT t) { return 1ull << t % 64; }, [](UINT64 a, UINT64 b) { return a | b; }},
      {"InterlockedXor", false, 5, random, [](UINT64 a, UINT64 b) { return a ^ b; }},
      {"InterlockedMin", false, ~0ull, random, [](UINT64 a, UINT64 b) { return a < b ? a : b; }},
      {"InterlockedMax", false, 0, random, [](UINT64 a, UINT64 b) { return a > b ? a : b; }},
      {"InterlockedMin", true, ~0ull >> 1, random, [](UINT64 a, UINT64 b) { return INT64(a) < INT64(b) ? a : b; }},
      {"InterlockedMax", true, 1ull << 63, random, [](UINT64 a, UINT64 b) { return INT64(a) > INT64(b) ? a : b; }},
      {"InterlockedExchange", false, 5, random, [](UINT64, UINT64 b) { return b; }},
  };
  for (UINT i = 0, count = UINT(ops.size()); i < count; i++)
    if (!strcmp(ops[i].name, "InterlockedMin") || !strcmp(ops[i].name, "InterlockedMax"))
      for (UINT few = 0; few < 2; few++) {
        ops.push_back(ops[i]);
        ops.back().unread = true;
        if (few)
          ops.back().operand = close;
      }
  static const char *const kinds[] = {"a typed buffer", "a structured buffer", "a texture", "groupshared memory"};

  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1};
  D3D12_ROOT_PARAMETER parameters[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_SRV}
  };
  parameters[0].DescriptorTable = {1, &range};
  parameters[1].Descriptor.ShaderRegister = 1;
  auto rs = root_signature(device.Get(), {UINT(std::size(parameters)), parameters});
  ComPtr<ID3D12DescriptorHeap> views;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // the upload buffer has the word's first value, then from `pitch` on the operands. the read back one has the word, then
  // from there on what came back
  const UINT threads = group * groups, bytes = 8 * threads, pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, pitch + bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, pitch + bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto word = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, 8, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto returned = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  CHECK(upload && readback && word && returned ? S_OK : E_FAIL);
  const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, 1, 1, DXGI_FORMAT_R32G32_UINT, {1, 0}};
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> texture;
  CHECK(device->CreateCommittedResource(
      &gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)
  ));
  const D3D12_TEXTURE_COPY_LOCATION texel{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION from_upload{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  from_upload.PlacedFootprint = {0, {desc.Format, 1, 1, 1, pitch}};
  auto to_readback = from_upload;
  to_readback.pResource = readback.Get();

  for (UINT kind = 0; kind < std::size(kinds); kind++) {
    const bool texel_word = kind == 2, one_group = kind == 3;
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{kind ? DXGI_FORMAT_UNKNOWN : desc.Format, D3D12_UAV_DIMENSION_BUFFER};
    view.Buffer = {0, 1, kind ? 8u : 0u};
    device->CreateUnorderedAccessView(
        texel_word ? texture.Get() : word.Get(), nullptr, texel_word ? nullptr : &view,
        views->GetCPUDescriptorHandleForHeapStart()
    );
    for (auto &op : ops) {
      step("%s%s%s on %s", op.name, op.is_signed ? ", signed" : "", op.unread ? ", without a result" : "", kinds[kind]);
      const auto cs = compiler.compile(
          hlsl, "cs", "cs_6_6",
          {"KIND=" + std::to_string(kind), "GROUP=" + std::to_string(group), std::string("OP=") + op.name,
           op.is_signed ? "T=int64_t" : "T=uint64_t", op.unread ? "UNREAD=1" : "UNREAD=0"}
      );
      if (!expect(!cs.empty(), "the shader did not compile"))
        continue;
      converted.clear();
      ComPtr<ID3D12PipelineState> pipeline;
      const D3D12_COMPUTE_PIPELINE_STATE_DESC pd{rs.Get(), bytecode(cs)};
      const HRESULT made = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline));
      if (!expect(SUCCEEDED(made), "the pipeline: %#lx", made))
        continue;
      char *filled;
      CHECK(upload->Map(0, nullptr, (void **)&filled));
      memcpy(filled, &op.first, 8);
      for (UINT t = 0; t < threads; t++) {
        const UINT64 v = op.operand(t);
        memcpy(filled + pitch + 8 * t, &v, 8);
      }
      upload->Unmap(0, nullptr);

      CHECK(forget(readback.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), pipeline.Get()));
      list->CopyBufferRegion(word.Get(), 0, upload.Get(), 0, 8);
      list->CopyTextureRegion(&texel, 0, 0, 0, &from_upload, nullptr);
      for (auto resource : {word.Get(), texture.Get()})
        transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->SetDescriptorHeaps(1, views.GetAddressOf());
      list->SetComputeRootSignature(rs.Get());
      list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
      list->SetComputeRootUnorderedAccessView(1, returned->GetGPUVirtualAddress());
      list->SetComputeRootShaderResourceView(2, upload->GetGPUVirtualAddress() + pitch);
      list->Dispatch(one_group ? 1 : groups, 1, 1);
      for (auto resource : {word.Get(), texture.Get(), returned.Get()})
        transition(list.Get(), resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      if (texel_word)
        list->CopyTextureRegion(&to_readback, 0, 0, 0, &texel, nullptr);
      else
        list->CopyBufferRegion(readback.Get(), 0, word.Get(), 0, 8);
      list->CopyBufferRegion(readback.Get(), pitch, returned.Get(), 0, bytes);
      for (auto resource : {word.Get(), texture.Get()})
        transition(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      transition(list.Get(), returned.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
      if (!expect(ran == S_OK, "the device after the dispatch: %08lx", ran))
        return verdict();

      const char *got;
      CHECK(readback->Map(0, nullptr, (void **)&got));
      UINT64 last;
      memcpy(&last, got, 8);
      if (op.unread) {
        UINT64 want = op.first;
        UINT older = 0;
        for (UINT t = 0; t < (one_group ? group : threads); t++) {
          want = op.after(want, op.operand(t));
          UINT64 loaded;
          memcpy(&loaded, got + pitch + 8 * t, 8);
          older += op.after(loaded, op.operand(t)) != loaded;
        }
        readback->Unmap(0, nullptr);
        expect(last == want, "the word is %#llx, want %#llx", last, want);
        expect(!older, "%u threads loaded a word from before their own atomic", older);
        if (kind)
          continue;
        // the last call before the texel's load that is an atomic or a fence
        std::string before;
        bool fenced = false;
        std::istringstream assembly(converted_calls(converted));
        for (std::string line; std::getline(assembly, line);)
          if (line.find(" call ") != line.npos && line.find("@air.read_texture_buffer") != line.npos)
            fenced = before.find("@air.atomic.fence(i32 5,") != before.npos;
          else if (line.find("@air.atomic") != line.npos || line.find(" cmpxchg ") != line.npos)
            before = line;
        expect(fenced, "no fence over both memories before the texel's load");
        continue;
      }
      // how often a value is left less how often it is reached, and a value it is connected to
      std::map<UINT64, int> ends;
      std::map<UINT64, UINT64> towards;
      auto root = [&](UINT64 v) {
        towards.emplace(v, v);
        while (towards[v] != v)
          v = towards[v] = towards[towards[v]];
        return v;
      };
      for (UINT t = 0; t < (one_group ? group : threads); t++) {
        UINT64 old;
        memcpy(&old, got + pitch + 8 * t, 8);
        const UINT64 next = op.after(old, op.operand(t));
        ends[old]++, ends[next]--;
        towards[root(old)] = root(next);
      }
      readback->Unmap(0, nullptr);
      ends[op.first]--, ends[last]++;
      UINT unbalanced = 0, apart = 0;
      for (auto &[value, count] : ends) {
        unbalanced += count != 0;
        apart += root(value) != root(op.first);
      }
      expect(!unbalanced, "%u of %zu values are not left as often as reached, from %#llx to %#llx", unbalanced, ends.size(),
             op.first, last);
      expect(!apart, "%u of %zu values are not reached from the first, %#llx", apart, ends.size(), op.first);
    }
  }
  return verdict();
}
