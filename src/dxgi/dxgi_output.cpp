#include <algorithm>
#include <numeric>
#include <map>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "dxgi_interfaces.h"
#include "dxgi_output.hpp"
#include "dxgi_options.hpp"
#include "mullion_format.hpp"
#include "mullion_presenter.hpp"
#include "log/log.hpp"
#include "util_string.hpp"
#include "wsi_monitor.hpp"

namespace mullion {

DXGI_MODE_DESC1 ConvertDisplayMode(const wsi::WsiMode &WsiMode) {
  DXGI_MODE_DESC1 dxgiMode = {};
  dxgiMode.Width = WsiMode.width;
  dxgiMode.Height = WsiMode.height;
  dxgiMode.RefreshRate = DXGI_RATIONAL{WsiMode.refreshRate.numerator,
                                       WsiMode.refreshRate.denominator};
  dxgiMode.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; // FIXME
  dxgiMode.ScanlineOrdering = WsiMode.interlaced
                                  ? DXGI_MODE_SCANLINE_ORDER_UPPER_FIELD_FIRST
                                  : DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
  dxgiMode.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
  dxgiMode.Stereo = FALSE;
  return dxgiMode;
}

void FilterModesByDesc(std::vector<DXGI_MODE_DESC1> &Modes,
                       const DXGI_MODE_DESC1 &TargetMode) {
  // Filter modes based on format properties
  bool testScanlineOrder = false;
  bool testScaling = false;
  bool testFormat = false;

  for (const auto &mode : Modes) {
    testScanlineOrder |=
        TargetMode.ScanlineOrdering != DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED &&
        TargetMode.ScanlineOrdering == mode.ScanlineOrdering;
    testScaling |= TargetMode.Scaling != DXGI_MODE_SCALING_UNSPECIFIED &&
                   TargetMode.Scaling == mode.Scaling;
    testFormat |= TargetMode.Format != DXGI_FORMAT_UNKNOWN &&
                  TargetMode.Format == mode.Format;
  }

  for (auto it = Modes.begin(); it != Modes.end();) {
    bool skipMode = it->Stereo != TargetMode.Stereo;

    if (testScanlineOrder)
      skipMode |= it->ScanlineOrdering != TargetMode.ScanlineOrdering;

    if (testScaling)
      skipMode |= it->Scaling != TargetMode.Scaling;

    if (testFormat)
      skipMode |= it->Format != TargetMode.Format;

    it = skipMode ? Modes.erase(it) : ++it;
  }

  // Filter by closest resolution
  uint32_t minDiffResolution = 0;

  if (TargetMode.Width) {
    minDiffResolution = std::accumulate(
        Modes.begin(), Modes.end(), std::numeric_limits<uint32_t>::max(),
        [&TargetMode](uint32_t current, const DXGI_MODE_DESC1 &mode) {
          uint32_t diff = std::abs(int32_t(TargetMode.Width - mode.Width)) +
                          std::abs(int32_t(TargetMode.Height - mode.Height));
          return std::min(current, diff);
        });

    for (auto it = Modes.begin(); it != Modes.end();) {
      uint32_t diff = std::abs(int32_t(TargetMode.Width - it->Width)) +
                      std::abs(int32_t(TargetMode.Height - it->Height));

      bool skipMode = diff != minDiffResolution;
      it = skipMode ? Modes.erase(it) : ++it;
    }
  }

  // Filter by closest refresh rate
  uint64_t minDiffRefreshRate = 0;

  if (TargetMode.RefreshRate.Numerator && TargetMode.RefreshRate.Denominator) {
    minDiffRefreshRate = std::accumulate(
        Modes.begin(), Modes.end(), std::numeric_limits<uint64_t>::max(),
        [&TargetMode](uint64_t current, const DXGI_MODE_DESC1 &mode) {
          uint64_t rate = uint64_t(mode.RefreshRate.Numerator) *
                          uint64_t(TargetMode.RefreshRate.Denominator) /
                          uint64_t(mode.RefreshRate.Denominator);
          uint64_t diff = std::abs(
              int64_t(rate - uint64_t(TargetMode.RefreshRate.Numerator)));
          return std::min(current, diff);
        });

    for (auto it = Modes.begin(); it != Modes.end();) {
      uint64_t rate = uint64_t(it->RefreshRate.Numerator) *
                      uint64_t(TargetMode.RefreshRate.Denominator) /
                      uint64_t(it->RefreshRate.Denominator);
      uint64_t diff =
          std::abs(int64_t(rate - uint64_t(TargetMode.RefreshRate.Numerator)));

      bool skipMode = diff != minDiffRefreshRate;
      it = skipMode ? Modes.erase(it) : ++it;
    }
  }
}

// a monitor's gamma ramp is the monitor's, whichever output object set it: the identity until one does
struct DXGIMonitorState {
  MullionGammaRamp gamma;
  std::atomic_uint fullscreens{0};
};

static DXGIMonitorState &
MonitorState(HMONITOR monitor) {
  static mullion::mutex mutex;
  static std::map<HMONITOR, DXGIMonitorState> ramps;
  std::lock_guard<mullion::mutex> lock(mutex);
  auto [ramp, added] = ramps.try_emplace(monitor);
  if (added)
    for (uint32_t i = 0; i < MULLION_GAMMA_CP_COUNT; i++)
      ramp->second.gamma.red[i] = ramp->second.gamma.green[i] = ramp->second.gamma.blue[i] =
          float(i) / float(MULLION_GAMMA_CP_COUNT - 1);
  return ramp->second;
}

// gdi32's D3DKMT calls for output ownership, looked up as GetAdapterLuid (dxgi_adapter.cpp) looks up its own: a gdi32
// without one of them fails TakeOwnership, and dxgi.dll still loads
struct KmtOwnershipCalls {
  NTSTATUS(WINAPI *open)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *);
  NTSTATUS(WINAPI *create)(D3DKMT_CREATEDEVICE *);
  NTSTATUS(WINAPI *destroy)(const D3DKMT_DESTROYDEVICE *);
  NTSTATUS(WINAPI *set_owner)(const D3DKMT_SETVIDPNSOURCEOWNER *);
};

static const KmtOwnershipCalls &
KmtOwnership() {
  static const KmtOwnershipCalls calls = [] {
    KmtOwnershipCalls calls{};
    if (auto gdi = GetModuleHandleA("gdi32.dll")) {
      calls.open = reinterpret_cast<decltype(calls.open)>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName"));
      calls.create = reinterpret_cast<decltype(calls.create)>(GetProcAddress(gdi, "D3DKMTCreateDevice"));
      calls.destroy = reinterpret_cast<decltype(calls.destroy)>(GetProcAddress(gdi, "D3DKMTDestroyDevice"));
      calls.set_owner = reinterpret_cast<decltype(calls.set_owner)>(GetProcAddress(gdi, "D3DKMTSetVidPnSourceOwner"));
    }
    return calls;
  }();
  return calls;
}

class MTLDXGIOutputImpl : public MTLDXGIOutput {
public:
  MTLDXGIOutputImpl(IMTLDXGIAdapter *adapter, HMONITOR monitor, DxgiOptions &options)
      : adapter_(adapter), monitor_(monitor), options_(options), monitor_state_(MonitorState(monitor)) {}

  ~MTLDXGIOutputImpl() {
    // destroying the device releases its ownership
    if (kmt_device_) {
      D3DKMT_DESTROYDEVICE destroy = {};
      destroy.hDevice = kmt_device_;
      KmtOwnership().destroy(&destroy); // CreateKmtDevice made the device only with this call there
      D3DKMT_CLOSEADAPTER close = {};
      close.hAdapter = kmt_adapter_;
      D3DKMTCloseAdapter(&close);
    }
  }

  const MullionGammaRamp *
  STDMETHODCALLTYPE
  GetGammaRamp() override {
    return &monitor_state_.gamma;
  }

  void STDMETHODCALLTYPE SetFullscreen(bool fullscreen) override {
    if (fullscreen)
      monitor_state_.fullscreens++;
    else
      monitor_state_.fullscreens--;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {

    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIOutput) || riid == __uuidof(IDXGIOutput1) ||
        riid == __uuidof(IDXGIOutput2) || riid == __uuidof(IDXGIOutput3) ||
        riid == __uuidof(IDXGIOutput4) || riid == __uuidof(IDXGIOutput5) ||
        riid == __uuidof(IDXGIOutput6)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDXGIOutput), riid)) {
      WARN("DXGIOutput: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetParent(REFIID riid, void **ppParent) final {
    return adapter_->QueryInterface(riid, ppParent);
  }

  HRESULT
  STDMETHODCALLTYPE
  GetDesc(DXGI_OUTPUT_DESC *pDesc) final {
    if (pDesc == nullptr)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    if (!wsi::getDesktopCoordinates(monitor_, &pDesc->DesktopCoordinates)) {
      ERR("Failed to query monitor coords");
      return E_FAIL;
    }

    if (!wsi::getDisplayName(monitor_, pDesc->DeviceName)) {
      ERR("Failed to query monitor name");
      return E_FAIL;
    }

    pDesc->AttachedToDesktop = 1;
    pDesc->Rotation = DXGI_MODE_ROTATION_UNSPECIFIED;
    pDesc->Monitor = monitor_;
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetDisplayModeList(DXGI_FORMAT EnumFormat, UINT Flags, UINT *pNumModes,
                     DXGI_MODE_DESC *pDesc) final {
    if (pNumModes == nullptr)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    std::vector<DXGI_MODE_DESC1> modes;

    if (pDesc)
      modes.resize(std::max(1u, *pNumModes));

    HRESULT hr = GetDisplayModeList1(EnumFormat, Flags, pNumModes,
                                     pDesc ? modes.data() : nullptr);

    if (pDesc) {
      for (uint32_t i = 0; i < *pNumModes && i < modes.size(); i++) {
        pDesc[i].Width = modes[i].Width;
        pDesc[i].Height = modes[i].Height;
        pDesc[i].RefreshRate = modes[i].RefreshRate;
        pDesc[i].Format = modes[i].Format;
        pDesc[i].ScanlineOrdering = modes[i].ScanlineOrdering;
        pDesc[i].Scaling = modes[i].Scaling;
      }
    }

    return hr;
  }

  HRESULT
  STDMETHODCALLTYPE
  FindClosestMatchingMode(const DXGI_MODE_DESC *pModeToMatch,
                          DXGI_MODE_DESC *pClosestMatch,
                          IUnknown *pConcernedDevice) final {
    if (!pModeToMatch || !pClosestMatch)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    DXGI_MODE_DESC1 modeToMatch;
    modeToMatch.Width = pModeToMatch->Width;
    modeToMatch.Height = pModeToMatch->Height;
    modeToMatch.RefreshRate = pModeToMatch->RefreshRate;
    modeToMatch.Format = pModeToMatch->Format;
    modeToMatch.ScanlineOrdering = pModeToMatch->ScanlineOrdering;
    modeToMatch.Scaling = pModeToMatch->Scaling;
    modeToMatch.Stereo = FALSE;

    DXGI_MODE_DESC1 closestMatch = {};

    HRESULT hr =
        FindClosestMatchingMode1(&modeToMatch, &closestMatch, pConcernedDevice);

    if (FAILED(hr))
      return hr;

    pClosestMatch->Width = closestMatch.Width;
    pClosestMatch->Height = closestMatch.Height;
    pClosestMatch->RefreshRate = closestMatch.RefreshRate;
    pClosestMatch->Format = closestMatch.Format;
    pClosestMatch->ScanlineOrdering = closestMatch.ScanlineOrdering;
    pClosestMatch->Scaling = closestMatch.Scaling;
    return hr;
  }

  HRESULT
  STDMETHODCALLTYPE
  WaitForVBlank() final {
    // "Halt a thread until the next vertical blank occurs" (Microsoft Learn, IDXGIOutput::WaitForVBlank). the
    // display's refreshes are not told to a Windows thread, so the next one is estimated, as DXVK does: refreshes
    // come once a period of the current mode's refresh rate, counted from the steady clock's epoch
    wsi::WsiMode mode = {};
    double hz = 0;
    if (wsi::getCurrentDisplayMode(monitor_, &mode) && mode.refreshRate.denominator)
      hz = double(mode.refreshRate.numerator) / double(mode.refreshRate.denominator);
    // 0 or 1 is "the display hardware's default" (DEVMODE, dmDisplayFrequency)
    if (hz <= 1)
      hz = 60;
    const std::chrono::duration<double> period(1.0 / hz);
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    auto next = std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        (std::floor(now / period) + 1) * period
    ));
    std::this_thread::sleep_until(next);
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  TakeOwnership(IUnknown *device, BOOL exclusive) final {
    if (!device)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    // the output owns its video present source through a D3DKMT device of its
    // own, as in Wine's wined3d_output_take_ownership
    if (!KmtOwnership().set_owner)
      return E_NOINTERFACE; // as for STATUS_PROCEDURE_NOT_FOUND below
    std::lock_guard<mullion::mutex> lock(kmt_mutex_);
    if (!kmt_device_ && !CreateKmtDevice())
      return E_FAIL;

    D3DKMT_VIDPNSOURCEOWNER_TYPE type =
        exclusive ? D3DKMT_VIDPNSOURCEOWNER_EXCLUSIVE : D3DKMT_VIDPNSOURCEOWNER_SHARED;
    D3DKMT_SETVIDPNSOURCEOWNER owner = {};
    owner.hDevice = kmt_device_;
    owner.pType = &type;
    owner.pVidPnSourceId = &vidpn_source_id_;
    owner.VidPnSourceCount = 1;
    switch (NTSTATUS status = KmtOwnership().set_owner(&owner)) {
    case 0:
      return S_OK;
    case NTSTATUS(0xC01E0342): // STATUS_GRAPHICS_VIDPN_SOURCE_IN_USE
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    case NTSTATUS(0xC000000D): // STATUS_INVALID_PARAMETER
      return E_INVALIDARG;
    case NTSTATUS(0xC000007A): // STATUS_PROCEDURE_NOT_FOUND
      return E_NOINTERFACE;
    default:
      WARN("TakeOwnership: D3DKMTSetVidPnSourceOwner failed with ", status);
      return E_FAIL;
    }
  }

  void STDMETHODCALLTYPE ReleaseOwnership() final {
    std::lock_guard<mullion::mutex> lock(kmt_mutex_);
    if (!kmt_device_)
      return;
    D3DKMT_SETVIDPNSOURCEOWNER owner = {};
    owner.hDevice = kmt_device_;
    KmtOwnership().set_owner(&owner);
  }

  HRESULT
  STDMETHODCALLTYPE
  GetGammaControlCapabilities(
      DXGI_GAMMA_CONTROL_CAPABILITIES *gamma_caps) final {
    if (gamma_caps == nullptr || !monitor_state_.fullscreens)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    gamma_caps->ScaleAndOffsetSupported = false;
    gamma_caps->MaxConvertedValue = 1.0f;
    gamma_caps->MinConvertedValue = 0.0f;
    gamma_caps->NumGammaControlPoints = MULLION_GAMMA_CP_COUNT;
    for (uint32_t i = 0; i < gamma_caps->NumGammaControlPoints; i++)
      gamma_caps->ControlPointPositions[i] = float(i) / float(MULLION_GAMMA_CP_COUNT - 1);
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  SetGammaControl(const DXGI_GAMMA_CONTROL *gamma_control) final {
    if (gamma_control == nullptr || !monitor_state_.fullscreens)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    for (uint32_t i = 0; i < MULLION_GAMMA_CP_COUNT; i++) {
      monitor_state_.gamma.red[i] = gamma_control->GammaCurve[i].Red;
      monitor_state_.gamma.green[i] = gamma_control->GammaCurve[i].Green;
      monitor_state_.gamma.blue[i] = gamma_control->GammaCurve[i].Blue;
    }
    monitor_state_.gamma.version++;
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetGammaControl(DXGI_GAMMA_CONTROL *gamma_control) final {
    if (gamma_control == nullptr || !monitor_state_.fullscreens)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    gamma_control->Scale = { 1.0f, 1.0f, 1.0f };
    gamma_control->Offset = { 0.0f, 0.0f, 0.0f };
    for (uint32_t i = 0; i < MULLION_GAMMA_CP_COUNT; i++) {
      gamma_control->GammaCurve[i].Red = monitor_state_.gamma.red[i];
      gamma_control->GammaCurve[i].Green = monitor_state_.gamma.green[i];
      gamma_control->GammaCurve[i].Blue = monitor_state_.gamma.blue[i];
    }
  
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  SetDisplaySurface(IDXGISurface *surface) final {
    ERR("Not implemented");
    return E_NOTIMPL;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetDisplaySurfaceData(IDXGISurface *surface) final {
    ERR("Not implemented");
    return E_NOTIMPL;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) final {
    ERR("Not implemented");
    return E_NOTIMPL;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetDisplayModeList1(DXGI_FORMAT EnumFormat, UINT Flags, UINT *pNumModes,
                      DXGI_MODE_DESC1 *pDesc) final {
    if (pNumModes == nullptr)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    // Special case, just return zero modes
    if (EnumFormat == DXGI_FORMAT_UNKNOWN) {
      *pNumModes = 0;
      return S_OK;
    }
    MTL_DXGI_FORMAT_DESC formatDesc;
    if (FAILED(MTLQueryDXGIFormat(this->adapter_->GetMTLDevice(), EnumFormat, formatDesc))
      || !(formatDesc.Flag & MTL_DXGI_FORMAT_BACKBUFFER)) {
      *pNumModes = 0;
      return S_OK;
    }

    // Walk over all modes that the display supports and
    // return those that match the requested format etc.
    wsi::WsiMode devMode = {};

    uint32_t srcModeId = 0;
    uint32_t dstModeId = 0;

    std::vector<DXGI_MODE_DESC1> modeList;

    while (wsi::getDisplayMode(monitor_, srcModeId++, &devMode)) {
      // Only enumerate interlaced modes if requested.
      if (devMode.interlaced && !(Flags & DXGI_ENUM_MODES_INTERLACED))
        continue;

      // Skip modes with incompatible formats
      if (devMode.bitsPerPixel != GetMonitorFormatBpp(EnumFormat))
        continue;

      if (pDesc != nullptr) {
        DXGI_MODE_DESC1 mode = ConvertDisplayMode(devMode);
        // Fix up the DXGI_FORMAT to match what we were enumerating.
        mode.Format = EnumFormat;

        modeList.push_back(mode);
      }

      dstModeId += 1;
    }

    // Sort display modes by width, height and refresh rate,
    // in that order. Some games rely on correct ordering.
    std::sort(modeList.begin(), modeList.end(),
              [](const DXGI_MODE_DESC1 &a, const DXGI_MODE_DESC1 &b) {
                if (a.Width < b.Width)
                  return true;
                if (a.Width > b.Width)
                  return false;

                if (a.Height < b.Height)
                  return true;
                if (a.Height > b.Height)
                  return false;

                return (a.RefreshRate.Numerator / a.RefreshRate.Denominator) <
                       (b.RefreshRate.Numerator / b.RefreshRate.Denominator);
              });

    // If requested, write out the first set of display
    // modes to the destination array.
    if (pDesc != nullptr) {
      for (uint32_t i = 0; i < *pNumModes && i < dstModeId; i++)
        pDesc[i] = modeList[i];

      if (dstModeId > *pNumModes)
        return DXGI_ERROR_MORE_DATA;
    }

    *pNumModes = dstModeId;
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  FindClosestMatchingMode1(const DXGI_MODE_DESC1 *pModeToMatch,
                           DXGI_MODE_DESC1 *pClosestMatch,
                           IUnknown *pConcernedDevice) final {
    if (!pModeToMatch || !pClosestMatch)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    if (pModeToMatch->Format == DXGI_FORMAT_UNKNOWN && !pConcernedDevice)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    // Both or neither must be zero
    if ((pModeToMatch->Width == 0) ^ (pModeToMatch->Height == 0))
      return FAIL(DXGI_ERROR_INVALID_CALL);

    wsi::WsiMode activeWsiMode = {};
    wsi::getCurrentDisplayMode(monitor_, &activeWsiMode);

    DXGI_MODE_DESC1 activeMode = ConvertDisplayMode(activeWsiMode);

    DXGI_MODE_DESC1 defaultMode;
    defaultMode.Width = 0;
    defaultMode.Height = 0;
    defaultMode.RefreshRate = {0, 0};
    defaultMode.Format = DXGI_FORMAT_UNKNOWN;
    defaultMode.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
    defaultMode.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
    defaultMode.Stereo = pModeToMatch->Stereo;

    if (pModeToMatch->ScanlineOrdering == DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED)
      defaultMode.ScanlineOrdering = activeMode.ScanlineOrdering;

    if (pModeToMatch->Scaling == DXGI_MODE_SCALING_UNSPECIFIED)
      defaultMode.Scaling = activeMode.Scaling;

    DXGI_FORMAT targetFormat = pModeToMatch->Format;

    if (pModeToMatch->Format == DXGI_FORMAT_UNKNOWN) {
      defaultMode.Format = activeMode.Format;
      targetFormat = activeMode.Format;
    }

    if (!pModeToMatch->Width) {
      defaultMode.Width = activeMode.Width;
      defaultMode.Height = activeMode.Height;
    }

    if (!pModeToMatch->RefreshRate.Numerator ||
        !pModeToMatch->RefreshRate.Denominator) {
      defaultMode.RefreshRate.Numerator = activeMode.RefreshRate.Numerator;
      defaultMode.RefreshRate.Denominator = activeMode.RefreshRate.Denominator;
    }

    UINT modeCount = 0;
    GetDisplayModeList1(targetFormat, DXGI_ENUM_MODES_SCALING | DXGI_ENUM_MODES_INTERLACED, &modeCount,
                        nullptr);

    if (modeCount == 0) {
      ERR("No modes found");
      return DXGI_ERROR_NOT_FOUND;
    }

    std::vector<DXGI_MODE_DESC1> modes(modeCount);
    GetDisplayModeList1(targetFormat, DXGI_ENUM_MODES_SCALING | DXGI_ENUM_MODES_INTERLACED, &modeCount,
                        modes.data());

    FilterModesByDesc(modes, *pModeToMatch);
    FilterModesByDesc(modes, defaultMode);

    if (modes.empty())
      return DXGI_ERROR_NOT_FOUND;

    *pClosestMatch = modes[0];

    Logger::debug(str::format("DXGI: For mode ", pModeToMatch->Width, "x",
                              pModeToMatch->Height, "@",
                              pModeToMatch->RefreshRate.Denominator
                                  ? (pModeToMatch->RefreshRate.Numerator /
                                     pModeToMatch->RefreshRate.Denominator)
                                  : 0,
                              " found closest mode ", pClosestMatch->Width, "x",
                              pClosestMatch->Height, "@",
                              pClosestMatch->RefreshRate.Denominator
                                  ? (pClosestMatch->RefreshRate.Numerator /
                                     pClosestMatch->RefreshRate.Denominator)
                                  : 0));
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetDisplaySurfaceData1(IDXGIResource *destination) final {
    ERR("Not implemented");
    return E_NOTIMPL;
  }

  HRESULT
  STDMETHODCALLTYPE
  DuplicateOutput(IUnknown *pDevice,
                  IDXGIOutputDuplication **ppOutputDuplication) final {
    const DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
    return DuplicateOutput1(pDevice, 0, 1, &format, ppOutputDuplication);
  }

  HRESULT
  STDMETHODCALLTYPE
  CheckOverlaySupport(DXGI_FORMAT enum_format,
                              IUnknown *concerned_device,
                              UINT *flags) override {
    if (flags) {
      *flags = 0;
    }
    return S_OK;
  }

  WINBOOL STDMETHODCALLTYPE SupportsOverlays() override { return FALSE; }

  HRESULT STDMETHODCALLTYPE CheckOverlayColorSpaceSupport(DXGI_FORMAT format,
                                        DXGI_COLOR_SPACE_TYPE colour_space,
                                        IUnknown *device,
                                        UINT *flags) override {
    if (flags) {
      *flags = 0;
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_OUTPUT_DESC1 *pDesc) override {
    // a DXGI_OUTPUT_DESC is the start of a DXGI_OUTPUT_DESC1
    static_assert(offsetof(DXGI_OUTPUT_DESC1, Monitor) ==
                  offsetof(DXGI_OUTPUT_DESC, Monitor));
    if (HRESULT hr = GetDesc(reinterpret_cast<DXGI_OUTPUT_DESC *>(pDesc));
        FAILED(hr))
      return hr;

    WMTDisplayDescription native_desc{};
    WMTGetDisplayDescription(monitor_ == wsi::getDefaultMonitor()
                                 ? WMTGetPrimaryDisplayId()
                                 : WMTGetSecondaryDisplayId(),
                             &native_desc);
    if (options_.forceSDR) {
      pDesc->BitsPerColor = 8;
      pDesc->ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    } else {
      pDesc->BitsPerColor =
          native_desc.maximum_potential_edr_color_component_value > 1 ? 10 : 8;
      pDesc->ColorSpace =
          native_desc.maximum_potential_edr_color_component_value > 1
              ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
              : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
    memcpy(pDesc->RedPrimary, native_desc.red_primaries, 8);
    memcpy(pDesc->GreenPrimary, native_desc.green_primaries, 8);
    memcpy(pDesc->BluePrimary, native_desc.blue_primaries, 8);
    memcpy(pDesc->WhitePoint, native_desc.white_points, 8);
    pDesc->MinLuminance = 0.0f;
    pDesc->MaxLuminance = native_desc.maximum_potential_edr_color_component_value * 100.0f;
    pDesc->MaxFullFrameLuminance = pDesc->MaxLuminance;
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  CheckHardwareCompositionSupport(UINT *flags) override {
    if (flags) {
      *flags = 0;
    }
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  DuplicateOutput1(IUnknown *pDevice, UINT flags, UINT format_count,
                   const DXGI_FORMAT *formats,
                   IDXGIOutputDuplication **ppOutputDuplication) override {
    InitReturnPtr(ppOutputDuplication);
    Com<IDXGIDevice> device;
    if (!ppOutputDuplication || !pDevice || FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&device))))
      return FAIL(E_INVALIDARG);
    Com<IDXGIAdapter> adapter;
    Com<IDXGIFactory1> factory;
    DXGI_ADAPTER_DESC desc{}, own_desc{};
    if (FAILED(device->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) ||
        FAILED(adapter->GetDesc(&desc)) || FAILED(adapter_->GetDesc(&own_desc)) ||
        desc.AdapterLuid.LowPart != own_desc.AdapterLuid.LowPart ||
        desc.AdapterLuid.HighPart != own_desc.AdapterLuid.HighPart)
      return FAIL(E_INVALIDARG);

    ERR("Not implemented");

    return DXGI_ERROR_UNSUPPORTED;
  }

private:
  // the adapter of the output's GDI display name gives the video present
  // source, and a device on it owns that source
  bool CreateKmtDevice() {
    auto &kmt = KmtOwnership();
    D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open = {};
    if (!kmt.open || !kmt.create || !kmt.destroy || !wsi::getDisplayName(monitor_, open.DeviceName) ||
        kmt.open(&open)) {
      WARN("TakeOwnership: Failed to open the D3DKMT adapter of the output");
      return false;
    }
    D3DKMT_CREATEDEVICE create = {};
    create.hAdapter = open.hAdapter;
    if (kmt.create(&create)) {
      WARN("TakeOwnership: Failed to create a D3DKMT device");
      D3DKMT_CLOSEADAPTER close = {};
      close.hAdapter = open.hAdapter;
      D3DKMTCloseAdapter(&close);
      return false;
    }
    kmt_adapter_ = open.hAdapter;
    kmt_device_ = create.hDevice;
    vidpn_source_id_ = open.VidPnSourceId;
    return true;
  }

  Com<IMTLDXGIAdapter> adapter_ = nullptr;
  HMONITOR monitor_ = nullptr;
  DxgiOptions &options_;
  DXGIMonitorState &monitor_state_;
  // made at the first TakeOwnership. ownership is this output object's, and
  // EnumOutputs makes a new one each time where Wine keeps one per output;
  // the owners are the process's own, so that matters only within it
  mullion::mutex kmt_mutex_;
  D3DKMT_HANDLE kmt_adapter_ = 0;
  D3DKMT_HANDLE kmt_device_ = 0;
  D3DDDI_VIDEO_PRESENT_SOURCE_ID vidpn_source_id_ = 0;
};

Com<IDXGIOutput> CreateOutput(IMTLDXGIAdapter *pAadapter, HMONITOR monitor, DxgiOptions &options) {
  return Com<IDXGIOutput>::transfer(new MTLDXGIOutputImpl(pAadapter, monitor, options));
};

} // namespace mullion