// contract: a pipeline whose IBStripCutValue is D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED draws a 16-bit index of
// 0xffff in a strip as vertex 65535, and one whose cut value is 0xFFFF cuts the strip there
// (D3D12_INDEX_BUFFER_STRIP_CUT_VALUE; vkd3d-proton's test_primitive_restart). a triangle strip of indices 0, 1, 2,
// 0xffff covers a quad when it is not cut, and only the triangle of its first three vertices when it is. each draw has
// a region of its own; one is predicated, a draw whose arguments the GPU reads. strips without cuts that follow one
// another in a pass read the indices of their own view, another view of the same buffer too, and what a draw before
// them in the pass wrote to the indices, after a barrier, and a strip across two of the windows of indices Mullion
// copies at once reads both.
// argv[2] "bench": how long lists of strips without cuts take, each a draw of its own four 16-bit indices: many of one
// small index buffer in one pass, as a game's many strips of a shared index buffer are, and one of a large index
// buffer in each of many passes; the target is checked after the last run of each.
#include "d3d12_test.hpp"
#include <algorithm>
#include <vector>

static const char hlsl[] = R"hlsl(
RWByteAddressBuffer written : register(u0);
float4 vs(float2 p : POSITION) : SV_Position { return float4(p, 0, 1); }
uint ps() : SV_Target { return 1; }
uint ps_two() : SV_Target { return 2; }
// the strip's last two indices become 2, 2: its first triangle alone
uint ps_write() : SV_Target {
  written.Store(4, 0x00020002u);
  return 0;
}
)hlsl";

// what a benchmark's lists draw with
struct Frame {
  ID3D12Device *device;
  ID3D12CommandQueue *queue;
  ID3D12CommandAllocator *allocator;
  ID3D12GraphicsCommandList *list;
  ID3D12PipelineState *pipeline;
  ID3D12RootSignature *rs;
  D3D12_VERTEX_BUFFER_VIEW vbv;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
  ID3D12Resource *target, *readback;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
};

// `draws` strips of four indices spread evenly over a view of `view` indices, `per_pass` of them in each render pass,
// recorded on the closed list; nonzero when a call fails
static int
bench(const Frame &f, UINT runs, UINT draws, UINT view, UINT per_pass) {
  const UINT stride = view / draws / 4 * 4;
  // each strip the quad of vertices 0 to 3, none of them 0xffff, so a strip cut changes nothing
  std::vector<UINT16> indices(view);
  for (UINT i = 0; i < indices.size(); i++)
    indices[i] = UINT16(i % 4);
  auto ib =
      buffer(f.device, D3D12_HEAP_TYPE_UPLOAD, indices.size() * sizeof(UINT16), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(!!ib, "the index buffer is made"))
    return 1;
  void *mapped;
  CHECK(ib->Map(0, nullptr, &mapped));
  memcpy(mapped, indices.data(), indices.size() * sizeof(UINT16));
  ib->Unmap(0, nullptr);
  const D3D12_INDEX_BUFFER_VIEW ibv{
      ib->GetGPUVirtualAddress(), UINT(indices.size() * sizeof(UINT16)), DXGI_FORMAT_R16_UINT
  };
  const D3D12_RESOURCE_DESC desc = f.target->GetDesc();
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  std::vector<double> recorded, took;
  for (UINT run = 0; run < runs; run++) {
    LARGE_INTEGER began, closed, ended;
    QueryPerformanceCounter(&began);
    CHECK(f.allocator->Reset());
    CHECK(f.list->Reset(f.allocator, f.pipeline));
    const float zero[4] = {};
    if (run + 1 == runs)
      f.list->ClearRenderTargetView(f.rtv, zero, 0, nullptr);
    f.list->OMSetRenderTargets(1, &f.rtv, FALSE, nullptr);
    f.list->SetGraphicsRootSignature(f.rs);
    f.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    f.list->IASetVertexBuffers(0, 1, &f.vbv);
    f.list->IASetIndexBuffer(&ibv);
    const D3D12_VIEWPORT viewport{0, 0, float(desc.Width), float(desc.Height), 0, 1};
    const D3D12_RECT scissor{0, 0, LONG(desc.Width), LONG(desc.Height)};
    f.list->RSSetViewports(1, &viewport);
    f.list->RSSetScissorRects(1, &scissor);
    for (UINT i = 0; i < draws; i++) {
      // a pass that drew to the target ends at a barrier that leaves its state
      if (i && !(i % per_pass)) {
        transition(f.list, f.target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(f.list, f.target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      }
      f.list->DrawIndexedInstanced(4, 1, i * stride, 0, 0);
    }
    if (run + 1 == runs) {
      transition(f.list, f.target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION to{f.readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      to.PlacedFootprint = f.footprint;
      D3D12_TEXTURE_COPY_LOCATION from{f.target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      f.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    QueryPerformanceCounter(&closed);
    CHECK(submit(f.device, f.queue, f.list));
    QueryPerformanceCounter(&ended);
    recorded.push_back(double(closed.QuadPart - began.QuadPart) * 1000 / frequency.QuadPart);
    took.push_back(double(ended.QuadPart - began.QuadPart) * 1000 / frequency.QuadPart);
  }
  const char *texels;
  CHECK(f.readback->Map(0, nullptr, (void **)&texels));
  UINT wrong = 0;
  for (UINT y = 0; y < desc.Height; y++)
    for (UINT x = 0; x < desc.Width; x++)
      wrong += ((const UINT *)(texels + y * f.footprint.Footprint.RowPitch))[x] != 1;
  f.readback->Unmap(0, nullptr);
  expect(!wrong, "%u of %u pixels are not drawn", wrong, UINT(desc.Width * desc.Height));
  // the first run makes the pipeline's Metal objects
  recorded.erase(recorded.begin());
  took.erase(took.begin());
  std::sort(recorded.begin(), recorded.end());
  std::sort(took.begin(), took.end());
  printf(
      "bench: %u strips of 4 16-bit indices without cuts from a view of %u, %u in a pass, recorded in median %.3f ms, "
      "recorded and run in median %.3f ms, fastest %.3f ms\n",
      draws, view, per_pass, recorded[recorded.size() / 2], took[took.size() / 2], took[0]
  );
  return 0;
}

static ComPtr<ID3D12PipelineState>
pipeline(
    ID3D12Device *device, ID3D12RootSignature *rs, const std::string &vs, const std::string &ps,
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE cut
) {
  static const D3D12_INPUT_ELEMENT_DESC element{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,
                                                0,          0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = rs;
  desc.VS = bytecode(vs);
  desc.PS = bytecode(ps);
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.InputLayout = {&element, 1};
  desc.IBStripCutValue = cut;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> made;
  device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made));
  return made;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  auto ps_two = compiler.compile(hlsl, "ps_two", "ps"), ps_write = compiler.compile(hlsl, "ps_write", "ps");
  if (!expect(!vs.empty() && !ps.empty() && !ps_two.empty() && !ps_write.empty(), "HLSL compiles"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  auto rs = root_signature(
      device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT}
  );
  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto rs_write = root_signature(
      device.Get(), {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT}
  );
  if (!expect(rs && rs_write, "the root signatures are made"))
    return verdict();
  const auto disabled = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
  auto no_cut = pipeline(device.Get(), rs.Get(), vs, ps, disabled);
  auto cut = pipeline(device.Get(), rs.Get(), vs, ps, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF);
  auto two = pipeline(device.Get(), rs.Get(), vs, ps_two, disabled);
  auto write = pipeline(device.Get(), rs_write.Get(), vs, ps_write, disabled);
  if (!expect(no_cut && cut && two && write, "the pipelines are made"))
    return verdict();

  // vertices 0, 1 and 2 are three corners of the quad, vertex 65535 the fourth. the first view's strip covers the quad
  // without cuts, the second view's, of the same buffer, its first triangle alone
  const UINT vertices = 65536;
  const UINT16 indices[] = {0, 1, 2, 0xffff, 0, 1, 2, 2};
  const UINT strip = 4, strip_bytes = strip * sizeof(UINT16);
  auto vb =
      buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, vertices * 2 * sizeof(float), D3D12_RESOURCE_STATE_GENERIC_READ);
  auto ib = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(indices), D3D12_RESOURCE_STATE_GENERIC_READ);
  // a strip of the first view's indices that a draw in the pass writes over
  auto written = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, strip_bytes, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  if (!expect(vb && ib && written, "the buffers are made"))
    return verdict();
  float *positions;
  CHECK(vb->Map(0, nullptr, (void **)&positions));
  memset(positions, 0, vertices * 2 * sizeof(float));
  const float corners[4][2] = {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}};
  memcpy(positions, corners, 3 * sizeof(corners[0]));
  memcpy(positions + (vertices - 1) * 2, corners[3], sizeof(corners[3]));
  // the benchmark's fourth corner, which no strip cuts at
  memcpy(positions + 3 * 2, corners[3], sizeof(corners[3]));
  vb->Unmap(0, nullptr);
  void *mapped;
  CHECK(ib->Map(0, nullptr, &mapped));
  memcpy(mapped, indices, sizeof(indices));
  ib->Unmap(0, nullptr);
  // two of the windows of 16384 indices Mullion copies at once: a strip of the first triangle in the first, and the
  // quad's strip across the two
  const UINT window = 1u << 14;
  std::vector<UINT16> long_indices(2 * window);
  const UINT16 triangle[] = {0, 1, 2, 2};
  memcpy(long_indices.data(), triangle, sizeof(triangle));
  memcpy(long_indices.data() + window - 2, indices, strip_bytes);
  auto long_ib = buffer(
      device.Get(), D3D12_HEAP_TYPE_UPLOAD, long_indices.size() * sizeof(UINT16), D3D12_RESOURCE_STATE_GENERIC_READ
  );
  if (!expect(!!long_ib, "the buffers are made"))
    return verdict();
  CHECK(long_ib->Map(0, nullptr, &mapped));
  memcpy(mapped, long_indices.data(), long_indices.size() * sizeof(UINT16));
  long_ib->Unmap(0, nullptr);
  const D3D12_INDEX_BUFFER_VIEW long_view{
      long_ib->GetGPUVirtualAddress(), UINT(long_indices.size() * sizeof(UINT16)), DXGI_FORMAT_R16_UINT
  };

  // each region's draws, and what the region holds after them: the quad of 1, or 1 in the first triangle and `rest`
  // in the other
  enum Draws { Plain, Predicated, Written, Windows };
  struct Case {
    Draws draws;
    ID3D12PipelineState *pipeline;
    UINT view;
    bool quad;
    UINT rest;
    const char *what;
  };
  const Case cases[] = {
      {Plain, no_cut.Get(), 0, true, 0, "no strip cut"},
      {Predicated, no_cut.Get(), 0, true, 0, "no strip cut, predicated"},
      {Plain, cut.Get(), 0, false, 0, "strip cut 0xffff"},
      {Plain, no_cut.Get(), 1, false, 0, "no strip cut, another view of the buffer"},
      {Written, no_cut.Get(), 0, false, 2, "no strip cut, indices written in the pass"},
      {Windows, no_cut.Get(), 0, true, 0, "no strip cut, across two windows of copied indices"},
  };
  const UINT count = std::size(cases);

  const UINT side = 8, width = side * count;
  D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      width,
      side,
      1,
      1,
      DXGI_FORMAT_R32_UINT,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(
      &gpu, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 bytes;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  // a predicate of a nonzero value, which draws with D3D12_PREDICATION_OP_EQUAL_ZERO
  auto predicate = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(UINT64), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(readback && predicate, "the buffers are made"))
    return verdict();
  CHECK(predicate->Map(0, nullptr, &mapped));
  *(UINT64 *)mapped = 1;
  predicate->Unmap(0, nullptr);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  const float zero[4] = {};

  const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), vertices * 2 * sizeof(float), 2 * sizeof(float)};
  if (argc > 2 && !strcmp(argv[2], "bench")) {
    const Frame frame{device.Get(), queue.Get(), allocator.Get(), list.Get(),     no_cut.Get(), rs.Get(),
                      vbv,          rtv,         target.Get(),    readback.Get(), footprint};
    const UINT runs = argc > 3 ? atoi(argv[3]) : 21;
    // many strips of a small buffer in one pass, and one strip of a large buffer in each of many passes
    CHECK(list->Close());
    if (bench(frame, runs, 4096, 4096 * 4, 4096) || bench(frame, runs, 20, 1u << 20, 1))
      return 1;
    return verdict();
  }
  list->CopyBufferRegion(written.Get(), 0, ib.Get(), 0, strip_bytes);
  transition(list.Get(), written.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
  list->ClearRenderTargetView(rtv, zero, 0, nullptr);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->SetGraphicsRootSignature(rs.Get());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  const D3D12_INDEX_BUFFER_VIEW views[] = {
      {ib->GetGPUVirtualAddress(), strip_bytes, DXGI_FORMAT_R16_UINT},
      {ib->GetGPUVirtualAddress() + strip_bytes, strip_bytes, DXGI_FORMAT_R16_UINT},
  };
  const D3D12_INDEX_BUFFER_VIEW written_view{written->GetGPUVirtualAddress(), strip_bytes, DXGI_FORMAT_R16_UINT};
  list->IASetVertexBuffers(0, 1, &vbv);
  for (UINT i = 0; i < count; i++) {
    const D3D12_VIEWPORT viewport{float(i * side), 0, float(side), float(side), 0, 1};
    const D3D12_RECT scissor{LONG(i * side), 0, LONG((i + 1) * side), LONG(side)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    if (cases[i].draws == Written) {
      // the quad of 2, then its indices written over in the pass, then the strip again
      list->IASetIndexBuffer(&written_view);
      list->SetPipelineState(two.Get());
      list->DrawIndexedInstanced(strip, 1, 0, 0, 0);
      transition(list.Get(), written.Get(), D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->SetGraphicsRootSignature(rs_write.Get());
      list->SetPipelineState(write.Get());
      list->SetGraphicsRootUnorderedAccessView(0, written->GetGPUVirtualAddress());
      list->DrawInstanced(3, 1, 0, 0);
      transition(list.Get(), written.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDEX_BUFFER);
      list->SetGraphicsRootSignature(rs.Get());
    } else if (cases[i].draws == Windows) {
      // the first triangle of 2 from the first window, then the quad across both
      list->IASetIndexBuffer(&long_view);
      list->SetPipelineState(two.Get());
      list->DrawIndexedInstanced(strip, 1, 0, 0, 0);
    } else {
      list->IASetIndexBuffer(&views[cases[i].view]);
    }
    list->SetPipelineState(cases[i].pipeline);
    if (cases[i].draws == Predicated)
      list->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    list->DrawIndexedInstanced(strip, 1, cases[i].draws == Windows ? window - 2 : 0, 0, 0);
    if (cases[i].draws == Predicated)
      list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  }
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  to.PlacedFootprint = footprint;
  D3D12_TEXTURE_COPY_LOCATION from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const char *texels;
  CHECK(readback->Map(0, nullptr, (void **)&texels));
  for (UINT i = 0; i < count; i++) {
    step("%s", cases[i].what);
    UINT wrong = 0, first = 0, got = 0, want = 0;
    for (UINT y = 0; y < side; y++)
      for (UINT x = 0; x < side; x++) {
        const UINT value = ((const UINT *)(texels + y * footprint.Footprint.RowPitch))[i * side + x];
        // the first triangle covers the pixels below the diagonal from the top left corner to the bottom right one;
        // the fill rule decides those on it
        const UINT rest = cases[i].rest;
        const UINT expected = cases[i].quad || x < y ? 1 : x == y && (value == 1 || value == rest) ? value : rest;
        if (value != expected && !wrong++)
          first = y * side + x, got = value, want = expected;
      }
    expect(
        !wrong, "%u of %u pixels; pixel %u,%u is %u, want %u", wrong, side * side, first % side, first / side, got, want
    );
  }
  return verdict();
}
