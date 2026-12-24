// contract: a vertex, hull (its patch constant function), domain, geometry, pixel
// and compute shader can store to a texture UAV, a thread's later store to a texel is the one that stays
// (d3d12_store_order), a store the shader reads back is what it stored, and the queue still works after it
// (https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#7.14.4). where the stores are in
// loops, it also counts the texture fences of the converted shader and looks for one in each turn, which hangs the GPU
// in long loops: most of these shapes lose no store without the fence. not tested: a hull shader's control point
// phase, amplification and mesh shaders.
// arguments after the front end: a stage and a form of stage_stores.hpp. without them all but the forms whose order
// Mullion does not keep and the long ones
#include "converted_library.hpp"
#include "../stage_stores.hpp"
#include <map>
#include <set>

// how many texture stores in a loop cannot run again without a texture fence, in LLVM assembly
static UINT
fenced_turns(const std::string &code) {
  struct Block {
    std::vector<std::string> next;
    UINT stores = 0;
    bool fence = false;
  };
  UINT turns = 0;
  std::map<std::string, Block> blocks;
  auto again = [&](const std::string &name, bool fences) {
    std::set<std::string> seen;
    for (auto left = blocks[name].next; !left.empty();) {
      auto to = left.back();
      left.pop_back();
      if ((!fences && blocks[to].fence) || !seen.insert(to).second)
        continue;
      left.insert(left.end(), blocks[to].next.begin(), blocks[to].next.end());
    }
    return seen.count(name) != 0;
  };
  auto name_at = [](const std::string &line, size_t at) {
    return line[at] == '"' ? line.substr(at + 1, line.find('"', at + 1) - at - 1)
                           : line.substr(at, line.find_first_of(":, ]", at) - at);
  };
  std::istringstream assembly(code);
  std::string name;
  for (std::string line; std::getline(assembly, line);) {
    if (line.starts_with("define ")) {
      blocks.clear();
      name.clear();
    } else if (line.starts_with("}")) {
      for (auto &[at, block] : std::map(blocks))
        if (block.stores && again(at, true) && !again(at, false))
          turns += block.stores;
    } else if (!line.empty() && line[0] != ' ' && line.find(':') != line.npos) {
      name = name_at(line, 0);
    } else {
      auto &block = blocks[name];
      for (size_t at = 0; (at = line.find("label %", at)) != line.npos;)
        block.next.push_back(name_at(line, at += strlen("label %")));
      block.stores += line.find("call void @air.write_texture") != line.npos;
      block.fence |= line.find("call void @air.fence_texture") != line.npos;
    }
  }
  return turns;
}

static int
run(const ComPtr<ID3D12Device> &device, const Compiler &compiler, const StoreCase &c) {
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, c.form == StoreIndexed ? 2u : 1u, 1};
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                   {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[0].DescriptorTable = {1, &range};
  params[1].Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {2, params});
  if (!expect(!!rs, "root signature"))
    return 1;
  std::string code[5];
  const char *const stages[] = {"vs", "ps", "hs", "ds", "gs"};
  const bool used[] = {true, true, c.patches(), c.patches(), c.geometry()};
  for (UINT i = 0; i < 5; i++)
    if (used[i]) {
      code[i] = compiler.compile(store_hlsl, stages[i], stages[i], c.defines());
      if (!expect(!code[i].empty(), "%s: %s compiles", c.name().c_str(), stages[i]))
        return 1;
    }
  converted.clear();
  ComPtr<ID3D12PipelineState> pso;
  if (c.stage == StoreCS) {
    auto cs = compiler.compile(store_hlsl, "cs", "cs", c.defines());
    if (!expect(!cs.empty(), "%s: cs compiles", c.name().c_str()))
      return 1;
    D3D12_COMPUTE_PIPELINE_STATE_DESC compute{rs.Get(), bytecode(cs)};
    CHECK(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pso)));
  }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(code[0]), bytecode(code[1])};
  if (c.patches())
    pso_desc.HS = bytecode(code[2]), pso_desc.DS = bytecode(code[3]);
  if (c.geometry())
    pso_desc.GS = bytecode(code[4]);
  pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pso_desc.SampleMask = ~0u;
  pso_desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  pso_desc.RasterizerState.DepthClipEnable = TRUE;
  pso_desc.PrimitiveTopologyType = c.patches()          ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                                   : c.stage == StorePS ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE
                                   : c.strip()          ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                                        : D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  pso_desc.NumRenderTargets = 1;
  pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pso_desc.SampleDesc = {1, 0};
  if (c.stage != StoreCS)
    CHECK(device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

  D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, store_size, c.height(), 1, 1, DXGI_FORMAT_R32_UINT,
                           {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ComPtr<ID3D12Resource> image, target;
  CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        nullptr, IID_PPV_ARGS(&image)));
  desc.Width = 1, desc.Height = store_size, desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  // a clear takes the view from a heap the shaders see and from one they do not
  ComPtr<ID3D12DescriptorHeap> visible, hidden, targets;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&hidden)));
  heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, heap_desc.NumDescriptors = 2;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&visible)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&targets)));
  const auto rtv = targets->GetCPUDescriptorHandleForHeapStart(), uav = hidden->GetCPUDescriptorHandleForHeapStart();
  const auto clear_table = visible->GetGPUDescriptorHandleForHeapStart();
  // the second descriptor is the one an index of 1 names, and the one nothing is written to
  const UINT step_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto table = clear_table;
  auto second = visible->GetCPUDescriptorHandleForHeapStart();
  second.ptr += step_size;
  if (c.form == StoreUnwritten)
    table.ptr += step_size;
  else
    device->CreateUnorderedAccessView(image.Get(), nullptr, nullptr, second);
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  device->CreateUnorderedAccessView(image.Get(), nullptr, nullptr, uav);
  device->CreateUnorderedAccessView(image.Get(), nullptr, nullptr, visible->GetCPUDescriptorHandleForHeapStart());

  const UINT row = store_size * sizeof(UINT);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, row * c.height(), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(!!readback, "readback buffer"))
    return 1;
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  UINT64 frequency;
  CHECK(queue->GetTimestampFrequency(&frequency));
  ComPtr<ID3D12QueryHeap> queries;
  D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries)));
  auto stamps = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 2 * sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(!!stamps, "timestamp buffer"))
    return 1;
  std::vector<double> times;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // the last round has no draw
  for (UINT round = 0; round <= store_rounds; round++) {
    const bool draw = round < store_rounds;
    step("%s, round %u", c.name().c_str(), round);
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pso.Get()));
    list->SetDescriptorHeaps(1, visible.GetAddressOf());
    const UINT value = draw ? 0 : 7, values[4]{value, value, value, value};
    list->ClearUnorderedAccessViewUint(clear_table, uav, image.Get(), values, 0, nullptr);
    D3D12_RESOURCE_BARRIER cleared{D3D12_RESOURCE_BARRIER_TYPE_UAV};
    cleared.UAV.pResource = image.Get();
    list->ResourceBarrier(1, &cleared);
    list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    if (draw && c.stage == StoreCS) {
      list->SetComputeRootSignature(rs.Get());
      list->SetComputeRootDescriptorTable(0, table);
      list->SetComputeRoot32BitConstant(1, 1, 0);
      list->Dispatch(c.count(), 1, 1);
    } else if (draw) {
      list->SetGraphicsRootSignature(rs.Get());
      list->SetGraphicsRootDescriptorTable(0, table);
      list->SetGraphicsRoot32BitConstant(1, 1, 0);
      list->IASetPrimitiveTopology(c.patches()          ? D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST
                                   : c.stage == StorePS ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
                                   : c.strip()          ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP
                                                        : D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
      D3D12_VIEWPORT viewport{0, 0, 1, (float)store_size, 0, 1};
      D3D12_RECT scissor{0, 0, 1, (LONG)store_size};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      list->DrawInstanced(c.count(), 1, 0, 0);
    }
    list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamps.Get(), 0);
    transition(list.Get(), image.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from{image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint = {0, {DXGI_FORMAT_R32_UINT, store_size, c.height(), 1, row}};
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    transition(list.Get(), image.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
    const UINT *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    const UINT rows = draw ? c.rows() : c.height(), columns = draw ? c.columns() : store_size;
    const UINT want = draw ? c.value() : 7;
    UINT bad = 0, first = 0;
    for (UINT y = 0; y < rows; y++)
      for (UINT x = 0; x < columns; x++)
        if (got[y * store_size + x] != want && (!draw || c.has(x, y)) && !bad++)
          first = y * store_size + x;
    expect(!bad, "%s: %u of %u texels are wrong after %s, the first, %u, is %u", c.name().c_str(), bad, columns * rows,
           draw ? "the draw" : "a clear", first, got[first]);
    readback->Unmap(0, nullptr);
    if (!expect(SUCCEEDED(ran), "%s: the device was removed: %#lx", c.name().c_str(), ran))
      return 1;
    UINT64 *stamp;
    CHECK(stamps->Map(0, nullptr, (void **)&stamp));
    if (draw)
      times.push_back(double(stamp[1] - stamp[0]) * 1000 / double(frequency));
    stamps->Unmap(0, nullptr);
  }
  c.report(times);
  // a loop has no fence in it here, and one behind it if a later store needs that
  const bool two_loops = c.form == StoreTwice || c.is_wide() || c.form == StoreIndexed;
  const bool in_a_row = c.form == StorePair || c.form == StoreChain;
  if (c.vertex_type() && (two_loops || in_a_row || c.form == StoreMasked)) {
    const auto code = converted_calls(converted);
    auto [stores, fences] = converted_stores(code);
    const UINT turns = in_a_row ? 0 : fenced_turns(code);
    expect(stores && (in_a_row ? fences > 0 : fences == (two_loops ? stores / 2 : 0)) && !turns,
           "%s: %u fences for %u stores, %u in each turn of a loop, want %s and none in each turn", c.name().c_str(),
           fences, stores, turns, in_a_row ? "some" : two_loops ? "half as many" : "none");
  }
  return 0;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cases = store_cases(argc - 2, argv + 2);
  if (!expect(!cases.empty(), "no such stage and form"))
    return verdict();
  // FXC copies these loops into the SM 5.1 hull shader's tessellation factor phases without their exit, so the shader
  // never ends. compiled as SM 5.0 or by DXC it ends
  if (argc < 4 && !compiler.dxc)
    std::erase_if(cases, [](auto &c) {
      return c.stage == StoreHS && (c.form == StoreRead || c.form == StoreAtomic || c.form == StoreAdded);
    });
  // a stored shader would not be converted
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "0");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  if (!expect(observe_shaders(), "the converted shaders are observed"))
    return verdict();
  // a queue that failed takes nothing more
  for (auto &c : cases)
    if (run(device, compiler, c))
      return 1;
  return verdict();
}
