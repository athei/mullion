#include "dxgi_interfaces.h"
#ifndef MULLION_NO_NGX_CERTIFICATE
#include "dxgi_ngx_certificate.h"
#endif
#include <wincrypt.h>
#include "log/log.hpp"
#include "util_env.hpp"
#include "config/config.hpp"
#include <algorithm>
#include "winemetal.h"
#include <mutex>
#include <utility>

namespace mullion {
Logger Logger::s_instance("dxgi.log");

VendorExtension g_extension_enabled = VendorExtension::None;

#ifdef _WIN32
std::once_flag nvext_init;

#ifndef MULLION_NO_NGX_CERTIFICATE
// trusts the certificate Mullion's nvngx.dll is signed with, in the prefix's Root store (NGX loads only a core whose
// signature chains to a trusted root). not in DllMain: opening Wine's Root store syncs it with the host's roots, once a
// process, behind a semaphore other processes share, and crypt32 is loaded only for the processes that ask for NVEXT
static void TrustNGXCertificate() {
  HMODULE crypt32 = LoadLibraryW(L"crypt32.dll");
  if (!crypt32)
    return;
  auto open = (decltype(&CertOpenStore))GetProcAddress(crypt32, "CertOpenStore");
  auto add = (decltype(&CertAddEncodedCertificateToStore))GetProcAddress(crypt32, "CertAddEncodedCertificateToStore");
  auto close = (decltype(&CertCloseStore))GetProcAddress(crypt32, "CertCloseStore");
  if (open && add && close) {
    if (HCERTSTORE store = open(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"Root")) {
      if (!add(store, X509_ASN_ENCODING, mullion_ngx_certificate, sizeof(mullion_ngx_certificate),
               CERT_STORE_ADD_USE_EXISTING, nullptr))
        Logger::warn("NVEXT: failed to trust the NGX core's certificate");
      close(store, 0);
    }
  }
  FreeLibrary(crypt32);
}
#endif

// NVEXT is on with MULLION_ENABLE_NVEXT=1, or where the configuration shows the program an NVIDIA GPU
// (dxgi.customVendorId = 10de), unless MULLION_ENABLE_NVEXT=0: a launcher that rewrites the environment it starts a
// game with leaves the configuration's per-program section alone
static bool NvidiaExtensionRequested() {
  auto env = env::getEnvVar("MULLION_ENABLE_NVEXT");
  if (env == "1" || env == "0")
    return env == "1";
  auto vendor = Config::getInstance().getOption<std::string>("dxgi.customVendorId");
  std::transform(vendor.begin(), vendor.end(), vendor.begin(), [](unsigned char c) { return std::tolower(c); });
  return vendor == "10de" || vendor == "0x10de";
}

// whether a subkey of the display class key is an adapter's driver key, named by four digits: the adapter's index in
// Wine's win32u ("%04X"), the first free number in Wine's setupapi and on Windows ("%04u"). a subkey of another name
// belongs to no adapter, and its values are left alone
static bool IsAdapterDriverKey(const WCHAR *name, DWORD length) {
  if (length != 4)
    return false;
  for (DWORD i = 0; i < length; i++) {
    WCHAR c = name[i];
    if (!((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'F') || (c >= L'a' && c <= L'f')))
      return false;
  }
  return true;
}

// with NVEXT the adapter reports NVIDIA's vendor ID, and a game compares the DriverVersion of the display adapter's
// driver key with its minimum for NVIDIA's driver, converted to NVIDIA's numbering only when ProviderName says NVIDIA.
// Wine writes the version of Apple's GPU and no ProviderName there, and writes the key again whenever a process
// rebuilds its display devices; this covers the key as the process found it, built before this DXGI loaded. written in
// DllMain, so that a program that only loads DXGI finds them too: registry calls only, which take no loader lock
static void SetNvidiaDriverValues() {
  static const WCHAR version[] = L"35.0.15.6094"; // Wine's for an NVIDIA GPU
  static const WCHAR provider[] = L"NVIDIA";
  HKEY klass, adapter;
  WCHAR name[256];

  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                    L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}", 0,
                    KEY_ENUMERATE_SUB_KEYS, &klass))
    return;
  for (DWORD i = 0;; i++) {
    DWORD size = ARRAYSIZE(name);
    if (RegEnumKeyExW(klass, i, name, &size, nullptr, nullptr, nullptr, nullptr))
      break;
    if (!IsAdapterDriverKey(name, size) || RegOpenKeyExW(klass, name, 0, KEY_SET_VALUE, &adapter))
      continue;
    RegSetValueExW(adapter, L"DriverVersion", 0, REG_SZ, (const BYTE *)version, sizeof(version));
    RegSetValueExW(adapter, L"ProviderName", 0, REG_SZ, (const BYTE *)provider, sizeof(provider));
    RegCloseKey(adapter);
  }
  RegCloseKey(klass);
}

static bool nvext_requested = false;
static WCHAR nvext_folder[MAX_PATH] = L"C:\\Windows\\System32";

// decided in DllMain, under the loader lock this thread holds already: GetModuleFileNameW, and the configuration's
// first use (the executable's name, the logger), take that lock. nvapi64.dll's and nvngx.dll's DllMain ask for NVEXT
// while their loading thread holds it, and wait for nvext_init: its body must not wait for the lock in turn
static void DecideVendorExtensionNV(HINSTANCE instance) {
#ifdef __i386__
  return;
#endif
  if (!NvidiaExtensionRequested())
    return;
  nvext_requested = true;
  WCHAR path[MAX_PATH];
  DWORD length = GetModuleFileNameW(instance, path, MAX_PATH);
  WCHAR *slash = length && length < MAX_PATH ? wcsrchr(path, L'\\') : nullptr;
  if (slash) {
    *slash = 0;
    wcscpy(nvext_folder, path);
  }
}

// NVEXT: an NVIDIA GPU's driver registry values, where NGX looks for its core: NVIDIA
// Corporation\Global\NGXCore FullPath and nvlddmkm\NGXCore NGXPath, both the folder this DXGI was loaded from, which
// has Mullion's nvngx.dll. A process without it leaves them as they are: they are the prefix's, and another process's
// (Steam's, which loads this DXGI too) removal raced the game's. registry calls only, see DecideVendorExtensionNV
static void InitializeVendorExtensionNV() {
  if (!nvext_requested)
    return;
  HKEY key1 = nullptr, key2 = nullptr, key3 = nullptr, key4 = nullptr;
  auto name1 = L"{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}";
  const WCHAR *folder = nvext_folder;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\NVIDIA Corporation\\Global", 0, nullptr, 0,
                      KEY_ALL_ACCESS, nullptr, &key1, nullptr) ||
      RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\ControlSet001\\Services\\nvlddmkm", 0, nullptr,
                      0, KEY_ALL_ACCESS, nullptr, &key2, nullptr) ||
      RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", 0,
                      nullptr, 0, KEY_ALL_ACCESS, nullptr, &key3, nullptr) ||
      RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\ControlSet001\\Services\\nvlddmkm\\NGXCore", 0,
                      nullptr, 0, KEY_ALL_ACCESS, nullptr, &key4, nullptr)) {
    goto cleanup;
  }
  {
    DWORD _1 = 1, size = DWORD((wcslen(folder) + 1) * sizeof(WCHAR));
    RegSetValueExW(key1, name1, 0, REG_DWORD, (const BYTE *)&_1, sizeof(_1));
    RegSetValueExW(key2, name1, 0, REG_DWORD, (const BYTE *)&_1, sizeof(_1));
    RegSetValueExW(key3, L"FullPath", 0, REG_SZ, (const BYTE *)folder, size);
    RegSetValueExW(key4, L"NGXPath", 0, REG_SZ, (const BYTE *)folder, size);
    g_extension_enabled = VendorExtension::Nvidia;
  }
  cleanup:
  if (key1) RegCloseKey(key1);
  if (key2) RegCloseKey(key2);
  if (key3) RegCloseKey(key3);
  if (key4) RegCloseKey(key4);
};

static void InitializeMetalCachePath() {
  if (env::getEnvVar("MULLION_USE_DEFAULT_METAL_CACHE") == "1")
    return;
  // This is the framework cache (mainly for PSOs), not managed by Mullion
  auto metal_cache_path = str::format(env::CacheDir, env::getExeName(), "/com.apple.metal");
  if (!WMTSetMetalShaderCachePath(metal_cache_path.c_str())) {
    Logger::info("Failed to set Metal cache path, fallback to system default");
  }
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason,
                               LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);

  InitializeMetalCachePath();
  DecideVendorExtensionNV(instance);
  if (nvext_requested)
    SetNvidiaDriverValues();
  return TRUE;
}

#endif

void InitializeVendorExtension() {
#ifdef _WIN32
  std::call_once(nvext_init, InitializeVendorExtensionNV);
  static std::once_flag once;
  if (g_extension_enabled == VendorExtension::Nvidia)
    std::call_once(once, [] {
      // here, not in nvext_init's body: the logger's first line takes the loader lock
      Logger::info("Vendor extension enabled: NVEXT");
#ifndef MULLION_NO_NGX_CERTIFICATE
      TrustNGXCertificate();
#endif
    });
#endif
}

extern "C" HRESULT __stdcall DXGIGetDebugInterface1(UINT Flags, REFIID riid,
                                                    void **ppDebug) {
#ifdef _WIN32
  // it's a Mullion implementation detail
  if (riid == MULLION_NVEXT_GUID) {
    std::call_once(nvext_init, InitializeVendorExtensionNV);
    return g_extension_enabled == VendorExtension::Nvidia ? S_OK : E_NOINTERFACE;
  }
#endif

  return E_NOINTERFACE;
}

extern "C" HRESULT __stdcall DXGIDeclareAdapterRemovalSupport() {
  static bool enabled = false;

  if (std::exchange(enabled, true))
    return FAIL(DXGI_ERROR_ALREADY_EXISTS);

  Logger::warn("DXGIDeclareAdapterRemovalSupport: stub");
  return S_OK;
}

} // namespace mullion