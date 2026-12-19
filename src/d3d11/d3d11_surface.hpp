#pragma once

#include "com/com_pointer.hpp"
#include "com/com_object.hpp"
#include "com/com_private_data.hpp"
#include "d3d11_1.h"
#include "dxgi1_2.h"
#include "util_d3dkmt.h"
#include <cstdint>
#include <new>
#include <vector>

namespace mullion {

// a resource's own surface shares its COM identity; CreateSubresourceSurface makes an independent object that
// holds the resource (IDXGIResource1::CreateSubresourceSurface; Wine's test_subresource_surface)
class MTLD3D11Surface final : public ComObject<IDXGISurface2> {
public:
  // the DC is the kernel's DC of memory (D3DKMTCreateDCFromMemory), as on Windows: its bitmap is a DIB without a
  // section and with no image size (Wine's test_getdc)
  struct GDIState {
    mullion::mutex mutex;
    HDC dc = nullptr;
    HANDLE bitmap = nullptr;
    std::vector<uint32_t> bits;

    void
    destroy() {
      D3DKMT_DESTROYDCFROMMEMORY desc{dc, bitmap};
      D3DKMTDestroyDCFromMemory(&desc);
      dc = nullptr;
      bitmap = nullptr;
      std::vector<uint32_t>().swap(bits);
    }

    ~GDIState() {
      if (dc)
        destroy();
    }
  };

  MTLD3D11Surface(
      ID3D11Resource *resource, ID3D11DeviceContext *context, UINT subresource, bool whole,
      const DXGI_SURFACE_DESC &desc, GDIState *gdi
  ) :
      resource_(resource),
      context_(context),
      subresource_(subresource),
      whole_(whole),
      desc_(desc),
      gdi_(gdi) {
    if (!whole_)
      resource_->AddRef();
  }

  ~MTLD3D11Surface() {
    if (!whole_)
      resource_->Release();
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (whole_)
      return resource_->QueryInterface(riid, ppvObject);
    if (!ppvObject)
      return E_POINTER;
    *ppvObject = nullptr;
    if (riid != __uuidof(IUnknown) && riid != __uuidof(IDXGIObject) && riid != __uuidof(IDXGIDeviceSubObject) &&
        riid != __uuidof(IDXGISurface) && riid != __uuidof(IDXGISurface1) && riid != __uuidof(IDXGISurface2))
      return E_NOINTERFACE;
    *ppvObject = ref(this);
    return S_OK;
  }

  ULONG STDMETHODCALLTYPE
  AddRef() final {
    return whole_ ? resource_->AddRef() : ComObject<IDXGISurface2>::AddRef();
  }

  ULONG STDMETHODCALLTYPE
  Release() final {
    return whole_ ? resource_->Release() : ComObject<IDXGISurface2>::Release();
  }

  HRESULT STDMETHODCALLTYPE
  SetPrivateData(REFGUID guid, UINT data_size, const void *data) final {
    return whole_ ? resource_->SetPrivateData(guid, data_size, data) : private_data_.setData(guid, data_size, data);
  }

  HRESULT STDMETHODCALLTYPE
  SetPrivateDataInterface(REFGUID guid, const IUnknown *object) final {
    return whole_ ? resource_->SetPrivateDataInterface(guid, object) : private_data_.setInterface(guid, object);
  }

  HRESULT STDMETHODCALLTYPE
  GetPrivateData(REFGUID guid, UINT *data_size, void *data) final {
    return whole_ ? resource_->GetPrivateData(guid, data_size, data) : private_data_.getData(guid, data_size, data);
  }

  HRESULT STDMETHODCALLTYPE
  GetParent(REFIID riid, void **parent) final {
    return GetDevice(riid, parent);
  }

  HRESULT STDMETHODCALLTYPE
  GetDevice(REFIID riid, void **ppDevice) final {
    Com<ID3D11Device> device;
    resource_->GetDevice(&device);
    return device->QueryInterface(riid, ppDevice);
  }

  HRESULT STDMETHODCALLTYPE
  GetDesc(DXGI_SURFACE_DESC *pDesc) final {
    if (!pDesc)
      return E_INVALIDARG;
    *pDesc = desc_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  Map(DXGI_MAPPED_RECT *pLockedRect, UINT MapFlags) final {
    if (!pLockedRect)
      return E_INVALIDARG;
    // DXGI_MAP_READ and DXGI_MAP_WRITE are D3D11_MAP_READ and D3D11_MAP_WRITE's bits; both are D3D11_MAP_READ_WRITE
    D3D11_MAP type = MapFlags & DXGI_MAP_DISCARD ? D3D11_MAP_WRITE_DISCARD
                                                  : D3D11_MAP(MapFlags & (DXGI_MAP_READ | DXGI_MAP_WRITE));
    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = context_->Map(resource_, subresource_, type, 0, &mapped);
    if (SUCCEEDED(hr))
      *pLockedRect = {INT(mapped.RowPitch), static_cast<BYTE *>(mapped.pData)};
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
  Unmap() final {
    context_->Unmap(resource_, subresource_);
    return S_OK;
  }

  // GDI draws to a bitmap of the surface's texels, which go back to the surface when the DC is released
  // (IDXGISurface1::GetDC: a surface made GDI compatible, of a format GDI has, with no DC outstanding; the output
  // merger no longer renders to it)
  HRESULT STDMETHODCALLTYPE
  GetDC(BOOL Discard, HDC *phdc) final {
    if (!phdc)
      return E_INVALIDARG;
    if (!gdi_)
      return DXGI_ERROR_INVALID_CALL;
    std::lock_guard lock(gdi_->mutex);
    const auto &desc = desc_;
    if (gdi_->dc)
      return DXGI_ERROR_INVALID_CALL;
    try {
      gdi_->bits.resize(size_t(desc.Width) * desc.Height);
    } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
    }
    // top-down, as a texture's rows are
    D3DKMT_CREATEDCFROMMEMORY create{gdi_->bits.data(), dc_format, desc.Width, desc.Height, desc.Width * texel};
    create.hDeviceDc = CreateCompatibleDC(nullptr);
    bool made = create.hDeviceDc && !D3DKMTCreateDCFromMemory(&create);
    if (create.hDeviceDc)
      DeleteDC(create.hDeviceDc);
    if (!made) {
      std::vector<uint32_t>().swap(gdi_->bits);
      return E_OUTOFMEMORY;
    }
    gdi_->dc = create.hDc;
    gdi_->bitmap = create.hBitmap;
    if (!Discard) {
      Com<ID3D11Device> device;
      resource_->GetDevice(&device);
      Com<ID3D11Texture2D> staging;
      D3D11_TEXTURE2D_DESC read{desc.Width, desc.Height, 1, 1, desc.Format, desc.SampleDesc, D3D11_USAGE_STAGING, 0,
                                D3D11_CPU_ACCESS_READ};
      D3D11_MAPPED_SUBRESOURCE mapped;
      HRESULT hr = device->CreateTexture2D(&read, nullptr, &staging);
      if (SUCCEEDED(hr)) {
        context_->CopySubresourceRegion(staging.ptr(), 0, 0, 0, 0, resource_, subresource_, nullptr);
        hr = context_->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &mapped);
      }
      if (FAILED(hr)) {
        gdi_->destroy();
        return hr;
      }
      for (UINT y = 0; y < desc.Height; y++)
        memcpy(reinterpret_cast<char *>(gdi_->bits.data()) + size_t(y) * desc.Width * texel,
               static_cast<char *>(mapped.pData) + size_t(y) * mapped.RowPitch, size_t(desc.Width) * texel);
      context_->Unmap(staging.ptr(), 0);
    }
    ID3D11RenderTargetView *targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ID3D11DepthStencilView *depth;
    context_->OMGetRenderTargets(std::size(targets), targets, &depth);
    bool bound = false;
    for (auto &target : targets) {
      Com<ID3D11Resource> resource;
      if (target)
        target->GetResource(&resource);
      if (target && resource.ptr() == resource_) {
        target->Release();
        target = nullptr;
        bound = true;
      }
    }
    if (bound)
      context_->OMSetRenderTargetsAndUnorderedAccessViews(
          std::size(targets), targets, depth, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr
      );
    for (auto target : targets)
      if (target)
        target->Release();
    if (depth)
      depth->Release();
    *phdc = gdi_->dc;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  ReleaseDC(RECT *pDirtyRect) final {
    if (!gdi_)
      return DXGI_ERROR_INVALID_CALL;
    std::lock_guard lock(gdi_->mutex);
    if (!gdi_->dc)
      return DXGI_ERROR_INVALID_CALL;
    GdiFlush();
    const auto &desc = desc_;
    RECT all{0, 0, LONG(desc.Width), LONG(desc.Height)}, dirty;
    // what GDI drew, or of it what the application says
    if (IntersectRect(&dirty, &all, pDirtyRect ? pDirtyRect : &all)) {
      D3D11_BOX box{UINT(dirty.left), UINT(dirty.top), 0, UINT(dirty.right), UINT(dirty.bottom), 1};
      context_->UpdateSubresource(
          resource_, subresource_, &box,
          gdi_->bits.data() + size_t(dirty.top) * desc.Width + dirty.left, desc.Width * texel, 0
      );
    }
    gdi_->destroy();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  GetResource(REFIID riid, void **ppParentResource, UINT *pSubresourceIndex) final {
    if (!ppParentResource || !pSubresourceIndex)
      return E_POINTER;
    auto hr = resource_->QueryInterface(riid, ppParentResource);
    if (SUCCEEDED(hr))
      *pSubresourceIndex = subresource_;
    return hr;
  }

private:
  // the bytes of a texel of the formats GDI has, DXGI_FORMAT_B8G8R8A8_UNORM and its sRGB form, which are a 32-bit
  // bitmap's
  static constexpr UINT texel = 4;
  // D3DDDIFMT_A8R8G8B8, the D3DDDIFORMAT of the B8G8R8A8 formats' layout
  static constexpr UINT dc_format = 21;

  ID3D11Resource *resource_;
  ID3D11DeviceContext *context_;
  UINT subresource_;
  bool whole_;
  DXGI_SURFACE_DESC desc_;
  GDIState *gdi_;
  ComPrivateData private_data_;
};

} // namespace mullion
