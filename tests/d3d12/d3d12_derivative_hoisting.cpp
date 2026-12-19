// contract: a pixel shader takes the derivative of an input, and of a value computed from inputs alone, after some
// lanes of its quad have returned, and gets what the whole quad gives. "derivatives ... of shader inputs, as well as
// results of computations on shader inputs ... are defined in [non-uniform] flow control" (D3D11.3 16.8.2), and
// vkd3d-proton's test_derivative_hoisting expects it of Windows' drivers. one quad covers the 2x2 target with
// uv = position * (10, 15), so ddx(uv.x) is 10 and ddy(uv.y) is -15 in each lane; a constant buffer's value is the
// same in every lane, so its derivatives are 0. every set of lanes that returns first, short of all four, is drawn, and
// the lanes that returned write nothing.
#include "d3d12_test.hpp"
#include <algorithm>
#include <array>
#include <bit>

static const char hlsl[] = R"hlsl(
cbuffer Draw : register(b0) { uint leaving; float scale; };
RWStructuredBuffer<float4> output : register(u0);
struct V { float2 uv : UV; float4 pos : SV_Position; };
V vs(uint id : SV_VertexID) {
  V v;
  v.pos = float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1);
  v.uv = v.pos.xy * float2(10, 15);
  return v;
}
void ps(V v) {
  uint lane = (uint(v.pos.x) & 1) + (uint(v.pos.y) & 1) * 2;
  if (leaving >> lane & 1)
    return;
  uint at = (leaving * 4 + lane) * 2;
  output[at] = float4(ddx_fine(v.uv.x), ddy_fine(v.uv.y), ddx_coarse(2 * v.uv.x + v.uv.y), ddy_coarse(v.uv.y - v.uv.x));
  output[at + 1] = float4(ddx_coarse(scale), ddy_coarse(scale), ddx_fine(scale * scale), ddy_fine(scale + 1));
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].Constants = {0, 0, 2};
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  if (!expect(bool(rs), "root signature"))
    return verdict();
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));

  using Record = std::array<float, 4>;
  const UINT sets = 15, bytes = sets * 4 * 2 * sizeof(Record);
  // a lane that returned keeps what the buffer held before, which no lane writes
  const float before = -99;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto output = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && output && readback, "buffers not created"))
    return verdict();
  float *mapped;
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  std::fill(mapped, mapped + bytes / sizeof(float), before);
  upload->Unmap(0, nullptr);
  CHECK(forget(readback.Get()));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  list->CopyBufferRegion(output.Get(), 0, upload.Get(), 0, bytes);
  transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->SetGraphicsRootSignature(rs.Get());
  list->SetGraphicsRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D12_VIEWPORT viewport{0, 0, 2, 2, 0, 1};
  D3D12_RECT scissor{0, 0, 2, 2};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  const float scale = 3.5f;
  list->SetGraphicsRoot32BitConstant(0, std::bit_cast<UINT>(scale), 1);
  for (UINT leaving = 0; leaving < sets; leaving++) {
    list->SetGraphicsRoot32BitConstant(0, leaving, 0);
    list->DrawInstanced(3, 1, 0, 0);
  }
  transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), output.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  step("derivatives of inputs and constants after each set of lanes but all four returned");
  const Record *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  const Record left{before, before, before, before}, inputs{10, -15, 20, -15}, constants{0, 0, 0, 0};
  const char *what[] = {"inputs", "constants"};
  for (UINT leaving = 0; leaving < sets; leaving++)
    for (UINT lane = 0; lane < 4; lane++)
      for (UINT i = 0; i < 2; i++) {
        const Record &stayed = i ? constants : inputs, &want = leaving >> lane & 1 ? left : stayed,
                     &value = got[(leaving * 4 + lane) * 2 + i];
        expect(
            value == want, "lanes leaving %#x, lane %u, %s: (%g, %g, %g, %g), want (%g, %g, %g, %g)", leaving, lane,
            what[i], value[0], value[1], value[2], value[3], want[0], want[1], want[2], want[3]
        );
      }
  readback->Unmap(0, nullptr);
  return verdict();
}
