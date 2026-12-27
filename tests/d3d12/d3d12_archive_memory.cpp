// contract: a pipeline the program has released is held by nothing once the pipeline archive has added it. Metal adds a
// pipeline to an archive (MTLBinaryArchive) on the thread that asks, and what that thread autoreleases stays until its
// pool drains: a thread with no pool drains it only as it ends. so two batches of 256 pipelines of their own shaders
// are made, released, and written by the archive, and the second leaves no class of Objective-C objects grown by half a
// batch more than the same batch made without an archive. nor is an archive left over once its file is written: one that
// pipelines were added to holds its own copy of all of them, as does one opened from its file (Phantom Blade Zero: 395
// files, 1.9 GB of the process's memory). the first batch also takes what the archive takes once, its thread and what
// Metal loads for it. objects are counted and not bytes: Metal's shader validation gives back more memory during a batch
// than a batch's descriptors take. each arm is a process of its own (`child <arm> <folder>`) with Metal's cache in a
// folder of its own, so both compile alike, and is measured with its device alive: the device's end ends the archive's
// thread, and with it that thread's pool
#include "d3d12_test.hpp"
#include "../../src/winemetal/winemetal.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <vector>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
float4 ps() : SV_Target { return float4(K / 1024.0, 0, 0, 1); }
)hlsl";

constexpr unsigned kPipelines = 256;

using Objects = std::map<std::string, INT64>;

// the process's Objective-C objects by class, read with heap through a unix shell (ntdll's __wine_unix_spawnvp), whose
// parent is this process. empty if unread
static Objects
objects() {
  using Spawn = LONG(WINAPI *)(char *const *, int);
  using UnixName = char *(CDECL *)(const WCHAR *);
  auto spawn = (Spawn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "__wine_unix_spawnvp");
  auto unix_name = (UnixName)GetProcAddress(GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name");
  WCHAR dir[MAX_PATH], path[MAX_PATH];
  if (!spawn || !unix_name || !GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"objects", 0, path))
    return {};
  char *unix_path = unix_name(path);
  if (!unix_path)
    return {};
  std::string command = std::string("/usr/bin/heap $PPID > '") + unix_path + "'";
  HeapFree(GetProcessHeap(), 0, unix_path);
  char *argv[] = {(char *)"/bin/sh", (char *)"-c", command.data(), nullptr};
  LONG status = spawn(argv, 1);
  Objects found;
  std::ifstream file(path);
  for (std::string line; std::getline(file, line);) {
    std::istringstream words(line);
    std::vector<std::string> word{std::istream_iterator<std::string>(words), {}};
    // "<count> <bytes> <average> <class name> <type> <binary>", whose name can have spaces
    if (word.size() < 6 || word[word.size() - 2] != "ObjC")
      continue;
    std::string name = word[3];
    for (size_t i = 4; i < word.size() - 2; i++)
      name += "_" + word[i];
    found[name] += atoll(word[0].c_str());
  }
  file.close();
  DeleteFileW(path);
  return status ? Objects{} : found;
}

// the bytes of the archive's files in `cache`, and whether one is being written (its ".new")
static std::pair<INT64, bool>
written(const std::filesystem::path &cache) {
  INT64 bytes = 0;
  bool writing = false;
  std::error_code error;
  for (auto &file : std::filesystem::directory_iterator(cache, error)) {
    auto name = file.path().filename().string();
    if (!name.starts_with("pipelines_"))
      continue;
    if (name.ends_with(".new"))
      writing = true;
    else
      bytes += INT64(file.file_size(error));
  }
  return {bytes, writing};
}

static int
child(Compiler &compiler, const std::string &arm, const std::filesystem::path &folder) {
  auto unix_name =
      (char *(__cdecl *)(const WCHAR *))GetProcAddress(GetModuleHandleA("kernel32"), "wine_get_unix_file_name");
  auto unix_path = [&](const std::filesystem::path &path) { return std::string(unix_name(path.wstring().c_str())); };
  auto metal = folder / ("metal-" + arm), cache = folder / ("cache-" + arm);
  std::filesystem::create_directories(metal), std::filesystem::create_directories(cache);
  auto set = (decltype(&WMTSetMetalShaderCachePath))GetProcAddress(
      GetModuleHandleA("mullionmetal.dll"), "WMTSetMetalShaderCachePath"
  );
  if (!set(unix_path(metal).c_str()))
    return printf("failed: the Metal cache folder was not taken\n"), 100;
  bool archive = arm == "archive";
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", archive ? "1" : "0");
  SetEnvironmentVariableA("MULLION_SHADER_CACHE_PATH", unix_path(cache).c_str());
  SetEnvironmentVariableA("MULLION_D3D12_DEFER_PIPELINES", "0");
  // one more shader than measured: the first pipeline opens the archive and Metal's compiler, which stay
  std::vector<std::string> shaders;
  for (unsigned i = 0; i <= 2 * kPipelines; i++)
    shaders.push_back(compiler.compile(hlsl, "ps", "ps", {"K=" + std::to_string(i)}));
  auto vs = compiler.compile(hlsl, "vs", "vs", {"K=0"});
  ComPtr<ID3D12Device> device;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {});
  auto make = [&](const std::string &ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.pRootSignature = rs.Get(), .VS = bytecode(vs), .PS = bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    return SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
  };
  if (!make(shaders[2 * kPipelines]))
    return printf("failed: the first pipeline\n"), 1;
  Objects grown;
  INT64 bytes[2];
  for (unsigned batch = 0; batch < 2; batch++) {
    auto before = objects();
    for (unsigned i = batch * kPipelines; i < (batch + 1) * kPipelines; i++)
      if (!make(shaders[i]))
        return printf("failed: pipeline %u\n", i), 1;
    // the archive is written once additions stop for as long as its last write took: done once its files stay as
    // they are for 3 s, none being written
    auto last = written(cache);
    for (unsigned still = 0, waited = 0; archive && still < 3000 && waited < 120000; waited += 100) {
      Sleep(100);
      auto now = written(cache);
      still = now == last && !now.second ? still + 100 : 0;
      last = now;
    }
    grown = objects();
    if (before.empty() || grown.empty())
      return printf("failed: heap did not say which objects the process has\n"), 1;
    for (auto &[name, count] : before)
      grown[name] -= count;
    bytes[batch] = last.first;
  }
  std::ofstream out(folder / (arm + ".txt"));
  out << bytes[1] - bytes[0] << '\n';
  for (auto &[name, count] : grown)
    out << name << ' ' << count << '\n';
  return 0;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  if (argc > 4 && !strcmp(argv[2], "child"))
    return child(compiler, argv[3], argv[4]);

  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  GetModuleFileNameA(nullptr, exe, sizeof(exe));
  GetTempPathA(sizeof(temporary), temporary);
  if (!temporary_directory(temporary, "am", directory))
    return printf("failed: no temporary directory\n"), 1;
  // the processes take their own folder as Metal's cache folder, where a program's own is taken as its libraries load:
  // Mullion's DXGI and DXMT's each have a variable to leave that to the process
  SetEnvironmentVariableA("MULLION_USE_DEFAULT_METAL_CACHE", "1");
  SetEnvironmentVariableA("DXMT_USE_DEFAULT_METAL_CACHE", "1");
  auto run = [&](const char *arm) {
    std::string command =
        std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " child " + arm + " \"" + directory + "\"";
    STARTUPINFOA startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    DWORD status = ~0u;
    if (!CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
      return status;
    if (WaitForSingleObject(process.hProcess, 300000) != WAIT_OBJECT_0)
      TerminateProcess(process.hProcess, ~0u), WaitForSingleObject(process.hProcess, 60000);
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread), CloseHandle(process.hProcess);
    return status;
  };
  Objects grown[2];
  INT64 bytes[2] = {};
  const char *arms[2] = {"none", "archive"};
  for (unsigned i = 0; i < 2; i++) {
    step("two batches of %u pipelines made and released, %s", kPipelines,
         i ? "through the archive" : "without an archive");
    auto status = run(arms[i]);
    std::ifstream measured(std::filesystem::path(directory) / (std::string(arms[i]) + ".txt"));
    expect(!status && measured >> bytes[i], "the process counted its objects (exit %lu)", status);
    std::string name;
    for (INT64 count; measured >> name >> count;)
      grown[i][name] = count;
  }
  step("the objects the archive's process has of the second batch beside the other");
  expect(bytes[1] > 0, "the archive wrote no file for the second batch");
  std::pair<INT64, std::string> most;
  INT64 archives = 0;
  for (auto &[name, count] : grown[1]) {
    most = std::max(most, {count - grown[0][name], name});
    if (name.find("BinaryArchive") != std::string::npos)
      archives += count;
  }
  printf("fact: %lld %s and %lld archives more, archive files of %lld bytes\n", most.first, most.second.c_str(),
         archives, bytes[1]);
  expect(most.first < kPipelines / 2, "the second batch of %u left %lld %s more with the archive than without",
         kPipelines, most.first, most.second.c_str());
  expect(archives <= 0, "%lld archives are left of the second batch", archives);
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  expect(!error, "test folder removed: %s", error.message().c_str());
  return verdict();
}
