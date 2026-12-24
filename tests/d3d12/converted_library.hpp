// the converted shaders in some bytes, such as a pipeline library, as LLVM assembly: the converter's tool prints each
// Metal library it finds in a file
#pragma once
#include "d3d12_test.hpp"
#include "../../src/airconv/airconv_public.h"
#include "../../src/winemetal/winemetal.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <utility>

inline std::string
converted_calls(const std::string &code) {
  auto unix_name = reinterpret_cast<char *(__cdecl *)(const WCHAR *)>(
      GetProcAddress(GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name")
  );
  auto spawn = reinterpret_cast<LONG(WINAPI *)(char *const *, int)>(
      GetProcAddress(GetModuleHandleA("ntdll.dll"), "__wine_unix_spawnvp")
  );
  WCHAR exe[MAX_PATH], temporary[MAX_PATH], name[MAX_PATH];
  if (!expect(unix_name && spawn && GetModuleFileNameW(nullptr, exe, std::size(exe)) &&
                  GetTempPathW(std::size(temporary), temporary) && GetTempFileNameW(temporary, L"mm", 0, name),
              "converter paths or process launch unavailable"))
    return {};
  std::filesystem::path source(name), output(source.wstring() + L".ll");
  auto tool = std::filesystem::path(exe).parent_path().parent_path().parent_path() / "src" / "airconv" / "darwin" /
              "airconv";
  {
    std::ofstream file(source, std::ios::binary);
    file.write(code.data(), code.size());
    if (!expect(bool(file), "pipeline library was not written")) {
      DeleteFileW(source.c_str());
      return {};
    }
  }
  char *paths[] = {unix_name(tool.c_str()), unix_name(source.c_str()), unix_name(output.c_str())};
  std::string calls;
  if (expect(paths[0] && paths[1] && paths[2], "no Unix converter paths")) {
    const char *args[] = {paths[0], "-S", paths[1], "-o", paths[2], nullptr};
    if (expect(spawn(const_cast<char *const *>(args), TRUE) == 0, "library disassembly failed: %ls", tool.c_str())) {
      std::ifstream file(output);
      calls.assign(std::istreambuf_iterator<char>(file), {});
      expect(!calls.empty(), "no converted instructions");
    }
  }
  for (auto path : paths)
    if (path)
      HeapFree(GetProcessHeap(), 0, path);
  DeleteFileW(source.c_str());
  DeleteFileW(output.c_str());
  return calls;
}

// the Metal libraries of the shaders converted since it was last empty
inline std::mutex converted_mutex;
inline std::string converted;
inline decltype(&SM50GetCompiledBitcode) bitcode_bytes;
inline decltype(&DispatchData_takeBitcode) original_take;

// the bridge frees the bitcode it takes
inline obj_handle_t
observe_bitcode(uint64_t bitcode) {
  SM50_COMPILED_BITCODE compiled;
  bitcode_bytes((sm50_bitcode_t)bitcode, &compiled);
  {
    std::lock_guard lock(converted_mutex);
    converted.append((const char *)compiled.Data, compiled.Size);
  }
  return original_take(bitcode);
}

// has Direct3D 12 take converted shaders through observe_bitcode
inline bool
observe_shaders() {
  auto module = (BYTE *)GetModuleHandleA("d3d12core.dll");
  bitcode_bytes = reinterpret_cast<decltype(bitcode_bytes)>(
      GetProcAddress(GetModuleHandleA("mullionmetal.dll"), "SM50GetCompiledBitcode")
  );
  if (!module || !bitcode_bytes)
    return false;
  auto nt = (IMAGE_NT_HEADERS *)(module + ((IMAGE_DOS_HEADER *)module)->e_lfanew);
  auto imports = (IMAGE_IMPORT_DESCRIPTOR *)(module +
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
  for (; imports->Name; imports++) {
    auto names = (IMAGE_THUNK_DATA *)(module + imports->OriginalFirstThunk);
    auto functions = (IMAGE_THUNK_DATA *)(module + imports->FirstThunk);
    for (; names->u1.AddressOfData; names++, functions++) {
      if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) ||
          strcmp(((IMAGE_IMPORT_BY_NAME *)(module + names->u1.AddressOfData))->Name, "DispatchData_takeBitcode"))
        continue;
      auto &function = functions->u1.Function;
      DWORD protection;
      if (!VirtualProtect(&function, sizeof(function), PAGE_READWRITE, &protection))
        return false;
      original_take = reinterpret_cast<decltype(original_take)>(function);
      function = uintptr_t(observe_bitcode);
      return VirtualProtect(&function, sizeof(function), protection, &protection);
    }
  }
  return false;
}

// how many texture stores and texture fences the shaders in converted have, or those in some LLVM assembly
inline std::pair<UINT, UINT>
converted_stores(const std::string &code = converted_calls(converted)) {
  UINT stores = 0, fences = 0;
  std::istringstream assembly(code);
  for (std::string line; std::getline(assembly, line);)
    if (line.find(" call ") != line.npos) {
      stores += line.find("@air.write_texture") != line.npos;
      fences += line.find("@air.fence_texture") != line.npos;
    }
  return {stores, fences};
}
