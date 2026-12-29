// contract: a list recorded into a command allocator's memory after ID3D12CommandAllocator::Reset does what it records,
// whatever an earlier list recorded there. ExecuteIndirect takes its arguments and its count from buffers when it runs
// on the GPU (Microsoft Learn, ID3D12GraphicsCommandList::ExecuteIndirect), so where the driver has a dispatch prepare
// the command, the command waits for it.
// a list that is only recorded leaves UAV barriers in the memory, one behind every two dispatches. the list recorded
// over it runs dispatches, each of another pipeline, and then one command from buffers. how many dispatches moves the
// command, so that over the shifts each place of what it records had a barrier: every 13 shifts, by the sizes of what
// the driver records. a command that does not wait can still be in time, so each place has several turns.
// the dispatches add to the counter of the list's root constant, the command its groups to the one that its own root
// constant names.
#include "d3d12_test.hpp"
#include <iterator>

static const char hlsl[] = R"hlsl(
cbuffer Command : register(b0) { uint slot; };
RWByteAddressBuffer counters : register(u0);
[numthreads(1, 1, 1)] void cs() { counters.InterlockedAdd(4 * slot, STEP); }
)hlsl";

int
main(int argc, char **argv) {
  constexpr UINT first = 8, shifts = 8 * 13, barriers = 256, groups = 15, slots = 2;
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  auto cs = compiler.compile(hlsl, "cs", "cs", {"STEP=1"}), other = compiler.compile(hlsl, "cs", "cs", {"STEP=2"});
  if (!expect(!cs.empty() && !other.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER parameters[] = {{D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  parameters[1].Constants = {0, 0, 1};
  auto root = root_signature(device.Get(), {UINT(std::size(parameters)), parameters});
  if (!expect(root != nullptr, "root signature"))
    return verdict();
  ComPtr<ID3D12PipelineState> pipelines[2];
  for (UINT i = 0; i < std::size(pipelines); i++) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{root.Get(), bytecode(i ? other : cs)};
    CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipelines[i])));
  }
  struct Command {
    UINT slot;
    D3D12_DISPATCH_ARGUMENTS dispatch;
  };
  struct Arguments {
    Command command;
    UINT count;
  };
  D3D12_INDIRECT_ARGUMENT_DESC arguments[2]{};
  arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
  arguments[0].Constant = {1, 0, 1};
  arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(Command), UINT(std::size(arguments)), arguments};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(device->CreateCommandSignature(&signature_desc, root.Get(), IID_PPV_ARGS(&signature)));
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(Arguments), D3D12_RESOURCE_STATE_GENERIC_READ);
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, slots * sizeof(UINT), D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, slots * sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && zeros && readback, "buffers"))
    return verdict();
  void *mapped;
  CHECK(upload->Map(0, nullptr, &mapped));
  *static_cast<Arguments *>(mapped) = {{1, {groups, 1, 1}}, 1};
  upload->Unmap(0, nullptr);
  CHECK(zeros->Map(0, nullptr, &mapped));
  memset(mapped, 0, slots * sizeof(UINT));
  zeros->Unmap(0, nullptr);

  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  for (UINT shift = first; shift < first + shifts; shift++) {
    step("%u dispatches before the command", shift);
    auto output = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slots * sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!expect(output != nullptr, "buffer"))
      return verdict();
    auto bind = [&] {
      list->SetComputeRootSignature(root.Get());
      list->SetComputeRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
      list->SetComputeRoot32BitConstant(1, 0, 0);
    };
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pipelines[0].Get()));
    bind();
    D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
    barrier.UAV.pResource = output.Get();
    for (UINT i = 0; i < barriers; i++) {
      list->Dispatch(1, 1, 1);
      list->Dispatch(1, 1, 1);
      list->ResourceBarrier(1, &barrier);
    }
    CHECK(list->Close());

    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pipelines[0].Get()));
    list->CopyBufferRegion(output.Get(), 0, zeros.Get(), 0, slots * sizeof(UINT));
    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bind();
    UINT dispatched = 0;
    for (UINT i = 0; i < shift; i++) {
      list->SetPipelineState(pipelines[i % 2].Get());
      list->Dispatch(1, 1, 1);
      dispatched += i % 2 + 1; // STEP
    }
    list->SetPipelineState(pipelines[0].Get());
    list->ExecuteIndirect(signature.Get(), 1, upload.Get(), 0, upload.Get(), offsetof(Arguments, count));
    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(readback.Get(), output.Get());
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    CHECK(readback->Map(0, nullptr, &mapped));
    auto got = static_cast<const UINT *>(mapped);
    expect(got[0] == dispatched && got[1] == groups, "the dispatches added %u, want %u, and the command %u, want %u",
           got[0], dispatched, got[1], groups);
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
