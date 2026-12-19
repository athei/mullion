/*
 * Copyright 2026 Feifan He for CodeWeavers
 * Copyright 2026 Marc-Aurel Zent for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "com/com_pointer.hpp"
#include "mullion_memory.hpp"
#include "d3d11_device.hpp"
#include "d3d11_enumerable.hpp"
#include "d3d11_view.hpp"
#include "mullion_dynamic.hpp"
#include "mullion_fence.hpp"
#include "mullion_shared_texture.hpp"
#include "mullion_staging.hpp"
#include "mullion_texture.hpp"
#include "d3d11_resource.hpp"
#include "util_win32_compat.h"

#include <limits>
#include <mutex>
#include <random>
#include <unordered_map>

namespace mullion {

#pragma region DeviceTexture

template <typename DESC>
bool
centered(const DESC &desc) {
  if constexpr (requires { desc.SampleDesc; })
    return desc.SampleDesc.Quality == D3D11_CENTER_MULTISAMPLE_PATTERN;
  return false;
}

// each of the texture's samples is two of the description's (RasterSampleCount)
template <typename DESC>
bool
paired(const DESC &desc, Texture &texture) {
  if constexpr (requires { desc.SampleDesc; })
    return texture.sampleCount() < desc.SampleDesc.Count;
  return false;
}

template <typename tag_texture>
class DeviceTexture : public TResourceBase<tag_texture> {
private:
  Rc<RenamableTexturePool> renamable_;
  float min_lod = 0.0;
  Rc<TextureShare> share_;

  using SRVBase =
      TResourceViewBase<tag_shader_resource_view<DeviceTexture<tag_texture>>>;
  class TextureSRV : public SRVBase {
  public:
    TextureSRV(const TextureViewDescriptor &descriptor,
               const tag_shader_resource_view<>::DESC1 *pDesc,
               DeviceTexture *pResource, MTLD3D11Device *pDevice)
        : SRVBase(pDesc, pResource, pDevice) {
      this->ViewTexture(pResource->viewTexture(pDesc->Format), descriptor);
    }

  };

  using UAVBase =
      TResourceViewBase<tag_unordered_access_view<DeviceTexture<tag_texture>>>;
  class TextureUAV : public UAVBase {
  public:
    TextureUAV(const TextureViewDescriptor &descriptor,
               const tag_unordered_access_view<>::DESC1 *pDesc,
               DeviceTexture *pResource, MTLD3D11Device *pDevice)
        : UAVBase(pDesc, pResource, pDevice) {
      this->ViewTexture(pResource->viewTexture(pDesc->Format), descriptor);
      if constexpr (std::is_same_v<typename tag_texture::DESC1, D3D11_TEXTURE3D_DESC1>)
        this->w_range_ =
            (uint64_t(pDesc->Texture3D.FirstWSlice) << std::numeric_limits<decltype(pDesc->Texture3D.WSize)>::digits) |
            pDesc->Texture3D.WSize;
    }
  };

  using RTVBase =
      TResourceViewBase<tag_render_target_view<DeviceTexture<tag_texture>>>;
  class TextureRTV : public RTVBase {
  public:
    TextureRTV(
        const TextureViewDescriptor &descriptor, WMTPixelFormat view_format, const tag_render_target_view<>::DESC1 *pDesc,
        DeviceTexture *pResource, MTLD3D11Device *pDevice, const MTL_RENDER_PASS_ATTACHMENT_DESC &mtl_rtv_desc
    ) :
        RTVBase(pDesc, pResource, pDevice) {
      this->ViewTexture(pResource->viewTexture(pDesc->Format), descriptor);
      this->format_ = view_format;
      this->pass_desc_ = mtl_rtv_desc;
    }
  };

  using DSVBase =
      TResourceViewBase<tag_depth_stencil_view<DeviceTexture<tag_texture>>>;
  class TextureDSV : public DSVBase {
  public:
    TextureDSV(
        const TextureViewDescriptor &descriptor, WMTPixelFormat view_format, const tag_depth_stencil_view<>::DESC1 *pDesc,
        DeviceTexture *pResource, MTLD3D11Device *pDevice, const MTL_RENDER_PASS_ATTACHMENT_DESC &attachment_desc
    ) :
        DSVBase(pDesc, pResource, pDevice) {
      this->readonly_flags_ = this->desc.Flags & 0b11;
      this->ViewTexture(pResource->texture_.ptr(), descriptor, this->readonly_flags_);
      this->format_ = view_format;
      this->pass_desc_ = attachment_desc;
      this->renamable_ = pResource->renamable_.ptr();
    }
  };

  Texture *
  viewTexture(DXGI_FORMAT format) {
    if (!this->texture_->chroma)
      return this->texture_.ptr();
    switch (format) {
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
      return this->texture_.ptr();
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
      return this->texture_->chroma.ptr();
    default:
      return nullptr;
    }
  }

public:
  DeviceTexture(const tag_texture::DESC1 *pDesc, Rc<Texture> &&u_texture, MTLD3D11Device *pDevice) :
      TResourceBase<tag_texture>(*pDesc, pDevice) {
        this->texture_ = std::move(u_texture);
        this->texture_->centered = centered(*pDesc);
        this->texture_->paired = paired(*pDesc, *this->texture_);
      }

  DeviceTexture(
      const tag_texture::DESC1 *pDesc, Rc<Texture> &&u_texture, Rc<RenamableTexturePool> &&renamable,
      MTLD3D11Device *pDevice
  ) :
      TResourceBase<tag_texture>(*pDesc, pDevice),
      renamable_(std::move(renamable)) {
        this->texture_ = std::move(u_texture);
        this->texture_->centered = centered(*pDesc);
        this->texture_->paired = paired(*pDesc, *this->texture_);
      }

  DeviceTexture(
      const tag_texture::DESC1 *pDesc, Rc<Texture> &&u_texture, Rc<TextureShare> &&share,
      Rc<KeyedMutex> &&keyed_mutex, MTLD3D11Device *pDevice
  ) :
      TResourceBase<tag_texture>(*pDesc, pDevice), share_(std::move(share)) {
        this->texture_ = std::move(u_texture);
        this->texture_->centered = centered(*pDesc);
        this->texture_->paired = paired(*pDesc, *this->texture_);
        this->keyed_mutex_ = std::move(keyed_mutex);
      }

  // the slices a view's range is in: a volume's depth, or the array's
  UINT
  ViewSlices() const {
    if constexpr (std::is_same_v<typename tag_texture::DESC1, D3D11_TEXTURE3D_DESC1>)
      return this->desc.Depth;
    else
      return this->desc.ArraySize;
  }

  // a view of the description, or of the whole resource where none is given, of the format's plane: `make` makes
  // it from the texture, the full description, the view's descriptor and, for an attachment, its pass description;
  // without `ppView` the view is only validated (S_FALSE)
  template <typename Desc, typename View, typename Make>
  HRESULT
  CreateTextureView(const Desc *pDesc, View **ppView, Make make) {
    Desc finalDesc;
    if (FAILED(ExtractEntireResourceViewDescription(this->m_parent, &this->desc, pDesc, &finalDesc, this->dxgi_usage_)))
      return E_INVALIDARG;
    auto texture = viewTexture(finalDesc.Format);
    if (!texture)
      return E_INVALIDARG;
    TextureViewDescriptor descriptor;
    MTL_RENDER_PASS_ATTACHMENT_DESC attachment{};
    HRESULT hr;
    // an attachment's view has its pass description too
    if constexpr (
        std::is_same_v<Desc, D3D11_RENDER_TARGET_VIEW_DESC1> || std::is_same_v<Desc, D3D11_DEPTH_STENCIL_VIEW_DESC>
    )
      hr = InitializeAndNormalizeViewDescriptor(
          this->m_parent, this->desc.MipLevels, ViewSlices(), texture, finalDesc, attachment, descriptor
      );
    else
      hr = InitializeAndNormalizeViewDescriptor(
          this->m_parent, this->desc.MipLevels, ViewSlices(), texture, finalDesc, descriptor
      );
    if (FAILED(hr))
      return hr;
    if (!ppView)
      return S_FALSE;
    return make(texture, finalDesc, descriptor, attachment);
  }

  HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D11_RENDER_TARGET_VIEW_DESC1 *pDesc, ID3D11RenderTargetView1 **ppView) override {
    return CreateTextureView(pDesc, ppView, [&](Texture *texture, auto &desc, auto descriptor, auto &attachment) {
      // a swizzled view is read only: an attachment stores the channels as they are (RenderTargetChannels)
      auto format = descriptor.format;
      descriptor.format = WMTPixelFormat(ORIGINAL_FORMAT(format));
      if (!this->m_parent->PrepareFormatView(texture, descriptor.format))
        return E_OUTOFMEMORY;
      *ppView = ref(new TextureRTV(descriptor, format, &desc, this, this->m_parent, attachment));
      return S_OK;
    });
  }

  HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D11DepthStencilView **ppView) override {
    // a planar format's planes are color (viewTexture)
    return CreateTextureView(pDesc, ppView, [&](Texture *, auto &desc, auto &descriptor, auto &attachment) {
      *ppView = ref(new TextureDSV(descriptor, descriptor.format, &desc, this, this->m_parent, attachment));
      return S_OK;
    });
  }

  HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D11ShaderResourceView1 **ppView) override {
    return CreateTextureView(pDesc, ppView, [&](Texture *texture, auto &desc, auto &descriptor, auto &) {
      if (!this->m_parent->PrepareFormatView(texture, descriptor.format))
        return E_OUTOFMEMORY;
      *ppView = ref(new TextureSRV(descriptor, &desc, this, this->m_parent));
      return S_OK;
    });
  }

  HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc, ID3D11UnorderedAccessView1 **ppView
  ) override {
    return CreateTextureView(pDesc, ppView, [&](Texture *texture, auto &desc, auto &descriptor, auto &) {
      if (!this->m_parent->PrepareFormatView(texture, descriptor.format))
        return E_OUTOFMEMORY;
      *ppView = ref(new TextureUAV(descriptor, &desc, this, this->m_parent));
      return S_OK;
    });
  }

  virtual HRESULT
  GetSharedHandle(HANDLE *pSharedHandle) override {
    if (pSharedHandle == nullptr || (this->desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE)) {
      return E_INVALIDARG;
    }

    if (!(this->desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX))) {
      *pSharedHandle = NULL;
      return S_OK;
    }

    if (!share_) {
      return E_INVALIDARG;
    }

    *pSharedHandle = share_->legacyHandle();
    return S_OK;
  }

  virtual HRESULT
  CreateSharedHandle(const SECURITY_ATTRIBUTES *Attributes, DWORD Access, const WCHAR *pName, HANDLE *pNTHandle)
      override {
    if (this->wrapped_resource)
      return TResourceBase<tag_texture>::CreateSharedHandle(Attributes, Access, pName, pNTHandle);
    InitReturnPtr(pNTHandle);
    if (!pNTHandle || !share_ || !(this->desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE))
      return E_INVALIDARG;
    // "the name is in the same namespace as the name of any other object that can be opened by a process, such as a
    // file, a mutex, or an event, and a name can be used by only one resource at a time" (Microsoft Learn,
    // IDXGIResource1::CreateSharedHandle): D3DKMT names the handle's object in the session's namespace
    return share_->createSharedHandle(Attributes, Access, pName, pNTHandle);
  }

  float *minLOD() final { return &min_lod; }
};

template <typename tag>
HRESULT CreateDeviceTexture(MTLD3D11Device *pDevice,
                                    const typename tag::DESC1 *pDesc,
                                    const D3D11_SUBRESOURCE_DATA *pInitialData,
                                    typename tag::COM_IMPL **ppTexture,
                                    WMTTextureUsage usage) {
  WMTTextureInfo info{};
  typename tag::DESC1 finalDesc;
  // a texture the device alone uses, of no depth stencil (renamed whole: RenamableTexturePool), can move to an
  // allocation with Metal's format view at its first view of another layout (Texture::deferFormatView)
  bool movable = pDesc->Usage == D3D11_USAGE_DEFAULT && !(pDesc->BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
                 !(pDesc->MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                       D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) &&
                 !pDevice->shares_with_d3d12;
  bool defers = false;
  if (FAILED(CreateMTLTextureDescriptor(pDevice, pDesc, &finalDesc, &info, movable ? &defers : nullptr))) {
    return E_INVALIDARG;
  }
  info.usage = WMTTextureUsage(info.usage | usage);
  // the allocation stays within the working set where going past it panics the kernel (mullion_memory.hpp)
  if (!memory::Admit(pDevice->GetMTLDevice(), [&] { return pDevice->GetMTLDevice().heapTextureSizeAndAlign(info).size; }))
    return E_OUTOFMEMORY;
  // a renamed texture would leave the Direct3D 12 resource Direct3D 11 on 12 makes of it
  bool single_subresource = info.mipmap_level_count == 1 && info.array_length == 1 &&
                            !(finalDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) && !pDevice->shares_with_d3d12;
  auto texture = Rc<Texture>(new Texture(info, pDevice->GetMTLDevice()));
  if (defers && !(info.usage & WMTTextureUsagePixelFormatView))
    texture->deferFormatView();

  MTL_DXGI_FORMAT_DESC format_desc;
  MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, format_desc);

  if (format_desc.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    MTL_DXGI_FORMAT_DESC plane;
    MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, plane, 1);
    auto chroma_info = info;
    chroma_info.pixel_format = plane.PixelFormat;
    chroma_info.width /= plane.SubsampleWidth;
    chroma_info.height /= plane.SubsampleHeight;
    texture->chroma = new Texture(chroma_info, pDevice->GetMTLDevice());
  }

  auto &initializer = pDevice->GetMullionDevice().queue().initializer;

  auto initialize = [&](Rc<TextureAllocation> &&allocation) -> HRESULT {
    if (!allocation->texture())
      return E_OUTOFMEMORY;
    texture->rename(std::move(allocation));
    if (texture->chroma) {
      auto chroma = texture->chroma;
      chroma->rename(chroma->allocate(texture->current()->flags()));
      if (!chroma->current()->texture())
        return E_OUTOFMEMORY;
      for (auto sub : EnumerateSubresources(finalDesc)) {
        if (!pInitialData) {
          initializer.initWithZero(chroma.ptr(), chroma->current(), sub.ArraySlice, sub.MipLevel);
        } else {
          auto &data = pInitialData[sub.SubresourceId];
          initializer.initWithData(
              chroma.ptr(), chroma->current(), sub.ArraySlice, sub.MipLevel,
              ptr_add(data.pSysMem, std::uintptr_t(data.SysMemPitch) * texture->height()), data.SysMemPitch, 0, 0
          );
        }
      }
    }
    if (!pInitialData) {
      for (auto sub : EnumerateSubresources(finalDesc)) {
        initializer.initWithZero(texture.ptr(), texture->current(), sub.ArraySlice, sub.MipLevel);
      }
    } else {
      for (auto sub : EnumerateSubresources(finalDesc)) {
        auto data = pInitialData[sub.SubresourceId];
        // a Texture1D's pitches have no meaning (D3D11_SUBRESOURCE_DATA) and may be anything, 0 among them; its Metal
        // texture is a 2D one, one row high, whose row is as wide as the level
        if constexpr (tag::dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
          uint32_t row, image, length;
          if (FAILED(GetLinearTextureLayout(pDevice, finalDesc, sub.MipLevel, row, image, length, false)))
            return E_FAIL;
          data.SysMemPitch = data.SysMemSlicePitch = row;
        }
        initializer.initWithData(
            texture.ptr(), texture->current(), sub.ArraySlice, sub.MipLevel, data.pSysMem, data.SysMemPitch,
            data.SysMemSlicePitch, format_desc.Flag
        );
      }
    }
    return S_OK;
  };

  auto shared_flag =
      D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  if (finalDesc.MiscFlags & shared_flag) {
    // use a dedicated path for now, because there are other works for private storage mode

    Flags<TextureAllocationFlag> flags;
    flags.set(TextureAllocationFlag::GpuPrivate);
    if (finalDesc.Usage == D3D11_USAGE_IMMUTABLE)
      flags.set(TextureAllocationFlag::GpuReadonly);
    if (!(finalDesc.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)))
      flags.set(TextureAllocationFlag::ShaderReadonly);
    flags.set(TextureAllocationFlag::Shared);
    auto allocation = texture->allocate(flags);

    mach_port_t mach_port = allocation->machPort;
    if (!mach_port) {
      ERR("DeviceTexture: Failed to get mach port for shared texture");
      return E_FAIL;
    }
    HRESULT hr = initialize(std::move(allocation));
    if (FAILED(hr))
      return hr;
    // a shared allocation is observed from other devices and processes, which cannot order against this queue:
    // the initial contents must land in it before any handle to the share exists, so the initializer's batched
    // uploads are flushed and waited for here
    if (auto seq = initializer.flushToWait())
      initializer.wait(seq);
    SharedResourceData data = {};
    data.dimension = tag::dimension;
    memcpy(&data.desc, pDesc, sizeof(typename tag::DESC1));
    if (!WMTSharedPortPublish(
            data.mach_port_name, sizeof(data.mach_port_name), texture->current()->texture().handle, mach_port
        )) {
      ERR("DeviceTexture: Failed to publish mach port for shared texture");
      return E_FAIL;
    }
    if (texture->chroma) {
      char chroma_name[54];
      if (!ChromaPortName(data.mach_port_name, chroma_name) ||
          !WMTSharedPortPublish(
              chroma_name, sizeof(chroma_name), texture->chroma->current()->texture().handle,
              texture->chroma->current()->machPort
          ))
        return E_FAIL;
    }

    Rc<KeyedMutex> keyed_mutex = {};
    if (finalDesc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) {
      keyed_mutex = KeyedMutex::create(pDevice->GetMTLDevice());
      if (!keyed_mutex)
        return E_FAIL;
      data.mutex_handle = keyed_mutex->globalHandle();
    }

    Rc<TextureShare> share;
    if (FAILED(TextureShare::create(data, finalDesc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE, share)))
      return E_FAIL;

    *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(
        ref(new DeviceTexture<tag>(&finalDesc, std::move(texture), std::move(share), std::move(keyed_mutex), pDevice))
    );
    return S_OK;
  }

  Flags<TextureAllocationFlag> flags;
  flags.set(finalDesc.CPUAccessFlags ? TextureAllocationFlag::GpuManaged : TextureAllocationFlag::GpuPrivate);
  if (!(finalDesc.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)))
    flags.set(TextureAllocationFlag::ShaderReadonly);
  if (finalDesc.Usage == D3D11_USAGE_IMMUTABLE)
    flags.set(TextureAllocationFlag::GpuReadonly);
  if (single_subresource && (finalDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
    Rc<RenamableTexturePool> renamable = new RenamableTexturePool(texture.ptr(), 32, flags);
    HRESULT hr = initialize(renamable->getNext(0));
    if (FAILED(hr))
      return hr;
    *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(
        ref(new DeviceTexture<tag>(&finalDesc, std::move(texture), std::move(renamable), pDevice)));
  } else {
    // a private render target, made zeroed, whose memory a released one of its description may give
    // (D3D11TexturePool)
    auto &pool = pDevice->texture_pool;
    const bool recyclable = pool && !pInitialData && (finalDesc.BindFlags & D3D11_BIND_RENDER_TARGET) &&
                            !(finalDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL) && finalDesc.Usage == D3D11_USAGE_DEFAULT &&
                            !finalDesc.CPUAccessFlags && !texture->chroma && !defers && !pDevice->shares_with_d3d12 &&
                            pDevice->GetMTLDevice().heapTextureSizeAndAlign(info).size >= D3D11TexturePool::kLeast;
    if (pool)
      pool->age();
    Rc<TextureAllocation> reused = recyclable ? pool->take(texture->info()) : nullptr;
    Rc<TextureAllocation> allocation;
    if (reused) {
      std::vector<TextureViewRef> retired;
      texture->rename(std::move(reused), retired);
      allocation = texture->current();
    } else {
      uint64_t before = recyclable ? pDevice->GetMTLDevice().currentAllocatedSize() : 0;
      allocation = texture->allocate(flags);
      // what the device counts for it: an allocation the count does not show, or that other threads changed the
      // count around, is not pooled
      uint64_t size = recyclable && allocation->texture() ? pDevice->GetMTLDevice().currentAllocatedSize() - before : 0;
      if (size >= D3D11TexturePool::kLeast && size < (1ull << 40)) {
        allocation->recycler = pool;
        allocation->recycle_info = texture->info();
        allocation->recycle_size = size;
      }
    }
    HRESULT hr = initialize(std::move(allocation));
    if (FAILED(hr))
      return hr;
    *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(
        ref(new DeviceTexture<tag>(&finalDesc, std::move(texture), pDevice)));
  }
  return S_OK;
}

template HRESULT CreateDeviceTexture<tag_texture_1d>(
    MTLD3D11Device *, const tag_texture_1d::DESC1 *, const D3D11_SUBRESOURCE_DATA *, tag_texture_1d::COM_IMPL **, WMTTextureUsage
);
template HRESULT CreateDeviceTexture<tag_texture_2d>(
    MTLD3D11Device *, const tag_texture_2d::DESC1 *, const D3D11_SUBRESOURCE_DATA *, tag_texture_2d::COM_IMPL **, WMTTextureUsage
);
template HRESULT CreateDeviceTexture<tag_texture_3d>(
    MTLD3D11Device *, const tag_texture_3d::DESC1 *, const D3D11_SUBRESOURCE_DATA *, tag_texture_3d::COM_IMPL **, WMTTextureUsage
);

static bool
SameTexture(const WMTTextureInfo &a, const WMTTextureInfo &b) {
  return a.pixel_format == b.pixel_format && a.width == b.width && a.height == b.height && a.depth == b.depth &&
         a.array_length == b.array_length && a.type == b.type && a.mipmap_level_count == b.mipmap_level_count &&
         a.sample_count == b.sample_count && a.usage == b.usage && a.options == b.options &&
         a.placement_sparse_page_size == b.placement_sparse_page_size;
}

void
D3D11TexturePool::evict(std::vector<Rc<TextureAllocation>> &freed, size_t index) {
  auto &entry = entries_[index];
  bytes_ -= entry.allocation->recycle_size;
  adapter_->PooledMemory(-int64_t(entry.allocation->recycle_size));
  // freed, not pooled again, when the last reference goes
  entry.allocation->recycler = nullptr;
  freed.push_back(std::move(entry.allocation));
  entries_.erase(entries_.begin() + index);
}

bool
D3D11TexturePool::recycle(TextureAllocation *allocation) {
  static const uint64_t limit = std::min<uint64_t>(512ull << 20, memory::Limit(device_) / 16);
  if (allocation->recycle_size > limit || memory::Budget(device_) < memory::Limit(device_))
    return false;
  std::vector<Rc<TextureAllocation>> freed;
  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (closed_)
      return false;
    // the last reference went: this one holds it again
    entries_.push_back({Rc<TextureAllocation>(allocation), std::max<uint64_t>(GetTickCount64(), 1)});
    bytes_ += allocation->recycle_size;
    adapter_->PooledMemory(allocation->recycle_size);
    while (bytes_ > limit)
      evict(freed, 0);
    oldest_.store(entries_.empty() ? 0 : entries_.front().at, std::memory_order_relaxed);
  }
  return true;
}

Rc<TextureAllocation>
D3D11TexturePool::take(const WMTTextureInfo &info) {
  if (!oldest_.load(std::memory_order_relaxed))
    return nullptr;
  std::lock_guard<mullion::mutex> lock(mutex_);
  for (size_t i = entries_.size(); i-- > 0;)
    if (SameTexture(entries_[i].allocation->recycle_info, info)) {
      Rc<TextureAllocation> allocation = std::move(entries_[i].allocation);
      bytes_ -= allocation->recycle_size;
      adapter_->PooledMemory(-int64_t(allocation->recycle_size));
      entries_.erase(entries_.begin() + i);
      oldest_.store(entries_.empty() ? 0 : entries_.front().at, std::memory_order_relaxed);
      return allocation;
    }
  return nullptr;
}

void
D3D11TexturePool::age(uint64_t age) {
  // `freed` goes after the lock, as its allocations' frees would take it
  std::vector<Rc<TextureAllocation>> freed;
  std::lock_guard<mullion::mutex> lock(mutex_);
  uint64_t now = GetTickCount64();
  while (!entries_.empty() && (!age || now - entries_.front().at > age))
    evict(freed, 0);
  oldest_.store(entries_.empty() ? 0 : entries_.front().at, std::memory_order_relaxed);
}

void
D3D11TexturePool::close() {
  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    closed_ = true;
  }
  age(0);
}

template <typename tag>
HRESULT
ImportSharedTextureInternal(
    MTLD3D11Device *pDevice, const Rc<TextureShare> &share, const typename tag::DESC1 *pDescUnchecked, REFIID riid,
    void **ppTexture
) {
  WMTTextureInfo info{};
  typename tag::DESC1 finalDesc;
  if (FAILED(CreateMTLTextureDescriptor(pDevice, pDescUnchecked, &finalDesc, &info)))
    return E_INVALIDARG;

  auto texture = Rc<Texture>(new Texture(info, pDevice->GetMTLDevice()));
  auto &data = share->data();
  mach_port_t mach_port = 0;
  if (!WMTBootstrapLookUp(data.mach_port_name, &mach_port)) {
    ERR("ImportSharedTexture: Failed to look up mach port");
    return E_INVALIDARG;
  }
  WMT::SharedNameHold hold(data.mach_port_name);
  auto allocation = texture->import(mach_port);
  if (!allocation)
    return E_FAIL;
  hold.keep(allocation->texture().handle);
  texture->rename(std::move(allocation));
  MTL_DXGI_FORMAT_DESC format;
  MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, format);
  if (format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    char chroma_name[54];
    mach_port_t chroma_port;
    if (!ChromaPortName(data.mach_port_name, chroma_name) || !WMTBootstrapLookUp(chroma_name, &chroma_port))
      return E_FAIL;
    WMT::SharedNameHold chroma_hold(chroma_name);
    MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, format, 1);
    info.pixel_format = format.PixelFormat;
    info.width /= format.SubsampleWidth;
    info.height /= format.SubsampleHeight;
    texture->chroma = new Texture(info, pDevice->GetMTLDevice());
    auto chroma = texture->chroma->import(chroma_port);
    if (!chroma)
      return E_FAIL;
    chroma_hold.keep(chroma->texture().handle);
    texture->chroma->rename(std::move(chroma));
  }

  Rc<KeyedMutex> keyed_mutex;
  if (finalDesc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) {
    // every texture of the share opens the mutex the share was made with, as each IDXGIKeyedMutex of it is its own
    keyed_mutex = KeyedMutex::import(pDevice->GetMTLDevice(), data.mutex_handle);
    if (!keyed_mutex)
      return E_FAIL;
  }

  Com<DeviceTexture<tag>> device_texture =
      new DeviceTexture<tag>(&finalDesc, std::move(texture), Rc<TextureShare>(share), std::move(keyed_mutex), pDevice);
  return device_texture->QueryInterface(riid, ppTexture);
}

// a texture over a Metal texture another API made (D3D11On12's CreateWrappedResource): the description must make
// the same Metal texture, which its format and size check
template <typename tag>
static HRESULT
WrapTextureInternal(
    MTLD3D11Device *pDevice, const typename tag::DESC1 *pDescUnchecked, WMT::Reference<WMT::Texture> &&metal,
    const MullionMetalResource &Info, REFIID riid, void **ppTexture
) {
  WMTTextureInfo info{};
  typename tag::DESC1 finalDesc;
  if (FAILED(CreateMTLTextureDescriptor(pDevice, pDescUnchecked, &finalDesc, &info)))
    return E_INVALIDARG;
  MTL_DXGI_FORMAT_DESC format;
  MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, format);
  if (format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    ERR("WrapTexture: planar video formats are not supported");
    return E_INVALIDARG;
  }
  if (metal.pixelFormat() != info.pixel_format || metal.width() != info.width || metal.height() != info.height) {
    ERR("WrapTexture: the description does not make the texture it wraps");
    return E_INVALIDARG;
  }
  auto texture = Rc<Texture>(new Texture(Info.texture_info, pDevice->GetMTLDevice()));
  auto allocation = texture->wrap(std::move(metal), Info.texture_info, Info.flags);
  if (!allocation)
    return E_INVALIDARG;
  texture->rename(std::move(allocation));
  Com<DeviceTexture<tag>> device_texture = new DeviceTexture<tag>(&finalDesc, std::move(texture), pDevice);
  return device_texture->QueryInterface(riid, ppTexture);
}

HRESULT
WrapTexture(
    MTLD3D11Device *pDevice, D3D11_RESOURCE_DIMENSION Dimension, const void *pDesc1, WMT::Reference<WMT::Texture> &&Metal,
    const MullionMetalResource &Info, REFIID riid, void **ppTexture
) {
  InitReturnPtr(ppTexture);
  switch (Dimension) {
  case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
    return WrapTextureInternal<tag_texture_1d>(
        pDevice, static_cast<const D3D11_TEXTURE1D_DESC *>(pDesc1), std::move(Metal), Info, riid, ppTexture
    );
  case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
    return WrapTextureInternal<tag_texture_2d>(
        pDevice, static_cast<const D3D11_TEXTURE2D_DESC1 *>(pDesc1), std::move(Metal), Info, riid, ppTexture
    );
  case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
    return WrapTextureInternal<tag_texture_3d>(
        pDevice, static_cast<const D3D11_TEXTURE3D_DESC1 *>(pDesc1), std::move(Metal), Info, riid, ppTexture
    );
  default:
    return E_INVALIDARG;
  }
}

// this device's texture of a share, of the share's dimension
static HRESULT
ImportShare(MTLD3D11Device *pDevice, const Rc<TextureShare> &share, REFIID riid, void **ppTexture) {
  auto &data = share->data();
  switch (data.dimension) {
  case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
    return ImportSharedTextureInternal<tag_texture_1d>(pDevice, share, &data.desc.desc1d, riid, ppTexture);
  case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
    return ImportSharedTextureInternal<tag_texture_2d>(pDevice, share, &data.desc.desc2d, riid, ppTexture);
  case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
    return ImportSharedTextureInternal<tag_texture_3d>(pDevice, share, &data.desc.desc3d, riid, ppTexture);
  default:
    ERR("ImportSharedTexture: Unsupported resource dimension");
    return E_INVALIDARG;
  }
}

// a legacy handle is the share's D3DKMT global handle, which names it in every process of the session for as long as
// a resource of the share lives anywhere: "If no resource objects exist on any devices that refer to this resource,
// the handle is no longer valid" (Microsoft Learn, IDXGIResource::GetSharedHandle)
HRESULT
ImportSharedTexture(MTLD3D11Device *pDevice, HANDLE hResource, REFIID riid, void **ppTexture) {
  InitReturnPtr(ppTexture);

  if (!IsKmtGlobalHandle(hResource)) {
    WARN("ImportSharedTexture: Invalid shared handle type");
    return E_INVALIDARG;
  }

  if (ppTexture == nullptr)
    return S_FALSE;

  Rc<TextureShare> share;
  if (FAILED(TextureShare::open(hResource, false, share)))
    return E_INVALIDARG;
  return ImportShare(pDevice, share, riid, ppTexture);
}

HRESULT
ImportSharedTextureFromNtHandle(MTLD3D11Device *pDevice, HANDLE hResource, REFIID riid, void **ppTexture) {
  InitReturnPtr(ppTexture);

  if (IsKmtGlobalHandle(hResource)) {
    WARN("ImportSharedTextureFromNtHandle: Invalid shared handle type");
    return E_INVALIDARG;
  }

  if (ppTexture == nullptr)
    return S_FALSE;

  Rc<TextureShare> share;
  if (FAILED(TextureShare::open(hResource, true, share)))
    return E_INVALIDARG;
  return ImportShare(pDevice, share, riid, ppTexture);
}

HRESULT
ImportSharedTextureByName(
    MTLD3D11Device *pDevice, LPCWSTR lpName, DWORD dwDesiredAccess, REFIID riid, void **ppTexture
) {
  // "opens a shared resource using a name of a shared resource that was created with the NT handle sharing flag"
  // (Microsoft Learn, IDXGIResource1::OpenSharedResourceByName)
  HANDLE handle = nullptr;
  if (HRESULT hr = OpenSharedResourceHandleByName(lpName, dwDesiredAccess, &handle); FAILED(hr)) {
    WARN("ImportSharedTextureByName: Failed to open shared texture by name");
    return hr;
  }
  HRESULT res = ImportSharedTextureFromNtHandle(pDevice, handle, riid, ppTexture);
  CloseHandle(handle);
  return res;
}

#pragma endregion

} // namespace mullion
