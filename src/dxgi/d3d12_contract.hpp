#pragma once

/*
 * What DXMT's DXGI and D3D11 and Mullion's D3D12, NGX and NVAPI ask of each
 * other when one process loads both. This file is the same, byte for byte, in
 * both projects.
 *
 * A changed method or structure gets a new interface ID: a partner built with
 * another version of this file then fails in QueryInterface, instead of calling
 * a method that is not the one it means.
 */

#include <d3d11.h>
#include <dxgi1_2.h>
#include "com/com_guid.hpp"

/* On a D3D12 command queue: makes the swap chain of the queue on a window.
   The factory passes the size of the window where the application gave none
   and a fullscreen description; the queue validates the rest. */
DEFINE_COM_INTERFACE("3c13ee5b-9772-4c9c-91eb-3a06ec7869da", IMTLContractSwapChainFactory)
    : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
  ) = 0;
};

/* On the DXGI factory, which keeps the swap chains it made for Alt+Enter
   without a reference: a swap chain calls this first in its destructor. */
DEFINE_COM_INTERFACE("b4b633a1-3ae8-4337-adfe-3e36421230e0", IMTLContractSwapChainRegistry)
    : public IUnknown {
  virtual void STDMETHODCALLTYPE UnregisterSwapChain(IDXGISwapChain *pSwapChain) = 0;
};

/* What DXGIGetDebugInterface1 answers with S_OK, and no interface, where the
   process is shown an NVIDIA GPU: nvngx.dll and nvapi64.dll start only there. */
static constexpr IID MTL_CONTRACT_NVEXT_GUID = {
    0xdfd74971, 0xcfd8, 0x49ab, {0xb8, 0x5a, 0xf0, 0x47, 0x05, 0x8b, 0x46, 0xb5}
};

struct MTL_CONTRACT_TEMPORAL_UPSCALE_DESC {
  UINT InputContentWidth; // can be 0, which means full width
  UINT InputContentHeight; // can be 0, which means full height
  BOOL AutoExposure;
  BOOL InReset;
  BOOL DepthReversed;
  BOOL MotionVectorInDisplayRes;
  ID3D11Resource *Color;
  ID3D11Resource *Depth;
  ID3D11Resource *MotionVector;
  ID3D11Resource *Output;
  FLOAT MotionVectorScaleX;
  FLOAT MotionVectorScaleY;
  FLOAT PreExposure;
  ID3D11Resource *ExposureTexture;
  FLOAT JitterOffsetX;
  FLOAT JitterOffsetY;
};

/* On a D3D11 device context: NGX's upscaling and NVAPI's UAV overlap. */
DEFINE_COM_INTERFACE("88bc436b-10bc-47fb-ab55-467f5ae14fa1", IMTLContractD3D11Context)
    : public IUnknown {
  virtual BOOL STDMETHODCALLTYPE SupportsTemporalUpscale() = 0;
  virtual void STDMETHODCALLTYPE TemporalUpscale(const MTL_CONTRACT_TEMPORAL_UPSCALE_DESC *pDesc) = 0;
  virtual void STDMETHODCALLTYPE BeginUAVOverlap() = 0;
  virtual void STDMETHODCALLTYPE EndUAVOverlap() = 0;
};

/* On a D3D11 device: NVAPI's shader extension slot. */
DEFINE_COM_INTERFACE("77acb894-a880-4660-9275-7325122b3888", IMTLContractD3D11Device)
    : public IUnknown {
  virtual void STDMETHODCALLTYPE SetShaderExtensionSlot(UINT Slot) = 0;
};
