// contract: ../coherent_waits.hpp's, through D3D12
#include "d3d12_test.hpp"
#include "../coherent_waits.hpp"

int
main(int argc, char **argv) {
  using namespace coherent_waits;
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1};
  D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].DescriptorTable = {1, &range};
  params[1].Descriptor = {1, 0};
  auto rs = root_signature(device.Get(), {2, params});
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS9 optional{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &optional, sizeof(optional));
  const bool atomics64 = compiler.dxc && optional.AtomicInt64OnTypedResourceSupported;
  for (UINT kind = 0; kind < std::size(kinds); kind++)
    for (UINT shape = 0; shape < shapes + (kind == 1 && atomics64 ? wide_shapes : 0); shape++) {
      const bool wide = shape >= shapes;
      const UINT stride = wide ? sizeof(UINT64) : sizeof(UINT);
      step("%s, shape %u", kinds[kind], shape);
      auto code = compiler.compile(hlsl, "main", wide ? "cs_6_6" : "cs", defines(kind, shape));
      if (!expect(!code.empty(), "the shader compiles"))
        return verdict();
      ComPtr<ID3D12PipelineState> pipeline;
      D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(code)};
      CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pipeline)));
      // a committed resource starts with zeros
      ComPtr<ID3D12Resource> memory;
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav{
          wide ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER
      };
      if (kind == 0) {
        D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, DXGI_FORMAT_R32_UINT,
                                 {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              nullptr, IID_PPV_ARGS(&memory)));
      } else {
        memory = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, elements * stride,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        uav.Buffer.NumElements = elements;
        if (kind == 2) {
          uav.Format = DXGI_FORMAT_UNKNOWN;
          uav.Buffer.StructureByteStride = sizeof(UINT);
        } else if (kind == 3) {
          uav.Format = DXGI_FORMAT_R32_TYPELESS;
          uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        }
      }
      auto result = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, Results * sizeof(UINT),
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
      auto readback =
          buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, Results * sizeof(UINT), D3D12_RESOURCE_STATE_COPY_DEST);
      if (!expect(memory && result && readback, "resources are made"))
        return verdict();
      CHECK(forget(readback.Get()));
      device->CreateUnorderedAccessView(memory.Get(), nullptr, kind ? &uav : nullptr,
                                        heap->GetCPUDescriptorHandleForHeapStart());
      ComPtr<ID3D12CommandAllocator> allocator;
      ComPtr<ID3D12GraphicsCommandList> list;
      CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
      CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pipeline.Get(),
                                      IID_PPV_ARGS(&list)));
      list->SetDescriptorHeaps(1, heap.GetAddressOf());
      list->SetComputeRootSignature(rs.Get());
      list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
      list->SetComputeRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
      list->Dispatch(groups, 1, 1);
      transition(list.Get(), result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyResource(readback.Get(), result.Get());
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      const UINT *got;
      CHECK(readback->Map(0, nullptr, (void **)&got));
      check(got, kind, shape);
      readback->Unmap(0, nullptr);
    }
  return verdict();
}
