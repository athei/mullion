// contract: a resource the application has released is destroyed no later than the immediate context's next
// submission of its work, and no earlier. ID3D11DeviceContext::Flush: "Direct3D 11 defers the destruction of objects.
// Therefore, an application can't rely upon objects immediately being destroyed. By calling Flush, you destroy any
// objects whose destruction was deferred."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-flush
// Wine's Windows witness test_d3d9_sharing (d3d11/tests/d3d11.c) reads the description of a texture after its last
// Release. a device's children never outlive it ("if the owning ID3DxxDevice hits a 0 refcount, then all child
// objects are immediately invalid as well", https://learn.microsoft.com/en-us/windows/win32/prog-dx-with-com).
// destruction is observed through an interface set with SetPrivateDataInterface, which the resource holds until it
// is destroyed. every kind of resource Mullion makes (buffer and texture, of each usage) meets each point that
// destroys it: a Flush with no work, a Flush that submits work, and the device's last Release.
#include "d3d11_test.hpp"
#include <atomic>

// an interface that counts its references, to see when a resource lets go of it
struct Witness final : IUnknown {
  std::atomic<ULONG> references = 1;
  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **object) override {
    if (riid != __uuidof(IUnknown))
      return E_NOINTERFACE;
    *object = this;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE
  AddRef() override {
    return ++references;
  }
  ULONG STDMETHODCALLTYPE
  Release() override {
    return --references;
  }
};

static const GUID witness_guid = {0x6c1f2a5e, 0x3b1d, 0x4f7a, {0x9a, 0x51, 0x2e, 0x0c, 0x84, 0x77, 0x13, 0x9d}};

struct Kind {
  const char *name;
  D3D11_RESOURCE_DIMENSION dimension;
  D3D11_USAGE usage;
  UINT bind, cpu;
};

static const Kind kinds[] = {
    {"default buffer", D3D11_RESOURCE_DIMENSION_BUFFER, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0},
    {"dynamic buffer", D3D11_RESOURCE_DIMENSION_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
     D3D11_CPU_ACCESS_WRITE},
    {"staging buffer", D3D11_RESOURCE_DIMENSION_BUFFER, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ},
    {"default texture", D3D11_RESOURCE_DIMENSION_TEXTURE2D, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0},
    {"dynamic texture", D3D11_RESOURCE_DIMENSION_TEXTURE2D, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
     D3D11_CPU_ACCESS_WRITE},
    {"dynamic linear texture", D3D11_RESOURCE_DIMENSION_TEXTURE1D, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
     D3D11_CPU_ACCESS_WRITE},
    {"staging texture", D3D11_RESOURCE_DIMENSION_TEXTURE2D, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ},
};

enum Point { idle_flush, read_back, device_release };
// a read back's Map flushes the copy it waits for, which submits work
static const char *const point_names[] = {"an idle Flush", "a read back", "the device's last Release"};

// a released resource of `kind` that holds `witness`, its description checked after the release; false on a
// failure to make it
static bool
release(ID3D11Device *device, const Kind &kind, Witness &witness) {
  constexpr UINT width = 64, height = 16;
  ComPtr<ID3D11Resource> resource;
  if (kind.dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
    D3D11_BUFFER_DESC desc{width * 4, kind.usage, kind.bind, kind.cpu};
    ComPtr<ID3D11Buffer> buffer;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer)))
      return expect(false, "CreateBuffer failed");
    resource = buffer;
  } else if (kind.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
    D3D11_TEXTURE1D_DESC desc{width, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, kind.usage, kind.bind, kind.cpu};
    ComPtr<ID3D11Texture1D> texture;
    if (FAILED(device->CreateTexture1D(&desc, nullptr, &texture)))
      return expect(false, "CreateTexture1D failed");
    resource = texture;
  } else {
    D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, kind.usage, kind.bind, kind.cpu};
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)))
      return expect(false, "CreateTexture2D failed");
    resource = texture;
  }
  if (FAILED(resource->SetPrivateDataInterface(witness_guid, &witness)))
    return expect(false, "SetPrivateDataInterface failed");
  // the application's last reference: Release through the raw pointer, which it then uses as test_d3d9_sharing does
  ID3D11Resource *released = resource.Detach();
  expect(released->Release() == 0, "the resource had other references");
  // a resource destroyed already is not used again: the call would read freed memory
  if (!expect(witness.references == 2, "the resource let go of its private data at its last Release"))
    return true;
  D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  released->GetType(&dimension);
  expect(dimension == kind.dimension, "a released resource is of dimension %d", dimension);
  if (kind.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
    D3D11_TEXTURE2D_DESC got{};
    static_cast<ID3D11Texture2D *>(released)->GetDesc(&got);
    expect(got.Width == width && got.Height == height && got.Usage == kind.usage,
           "a released texture describes itself as %ux%u of usage %d", got.Width, got.Height, got.Usage);
  } else if (kind.dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
    D3D11_BUFFER_DESC got{};
    static_cast<ID3D11Buffer *>(released)->GetDesc(&got);
    expect(got.ByteWidth == width * 4 && got.Usage == kind.usage,
           "a released buffer describes itself as %u bytes of usage %d", got.ByteWidth, got.Usage);
  }
  return true;
}

int
main() {
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  for (const Kind &kind : kinds)
    for (Point point : {idle_flush, read_back, device_release}) {
      step("%s, destroyed by %s", kind.name, point_names[point]);
      ComPtr<ID3D11Device> device;
      ComPtr<ID3D11DeviceContext> context;
      CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                              nullptr, &context));
      // the buffer the read back copies from
      ComPtr<ID3D11Buffer> source = buffer(device.Get(), 16, D3D11_BIND_SHADER_RESOURCE, 0x5eed);
      Witness witness;
      if (!release(device.Get(), kind, witness))
        continue;
      if (point == idle_flush) {
        context->Flush();
      } else if (point == read_back) {
        auto words = read(device.Get(), context.Get(), source.Get());
        expect(words.size() == 4 && words[0] == 0x5eed, "the read back is wrong");
      } else {
        context.Reset();
        source.Reset();
        expect(device.Reset() == 0, "the device has references left");
      }
      expect(witness.references == 1, "%s left the released resource with %lu references to its private data",
             point_names[point], witness.references.load() - 1);
    }
  return verdict();
}
