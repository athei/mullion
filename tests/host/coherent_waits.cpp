// contract: a loop that waits for a globallycoherent texel has a fence on its texture right before the read in a
// compute and a pixel shader, and none in a vertex, object or mesh function, where Metal aborts a long loop of fences
// after about 20 ms, a GPU hang (docs/workarounds.md). so this is checked in the converted module and not on a GPU,
// where d3d12_coherent_waits has the shaders with the fence. each case is a shader model 5.0 shader written here from
// the tokenized program format, which reads texel 0 of u0 until it is not zero or 1000 turns are over, and then stores
// to texel 1: a compute, pixel and vertex shader of its own, and a vertex and a geometry shader of one pipeline, which
// become an object and a mesh function. the converted function must still have the read in a loop.
// a pixel shader with [earlydepthstencil] whose pipeline tests nothing has no early tests in the converted module, so
// that Metal keeps its stores (SM50_SHADER_PSO_PIXEL_SHADER_DATA's late_stores). one that waits without a limit of turns
// must keep them, as a run that writes nothing would wait for ever
#include "DXBCParser/BlobContainer.h"
#include "airconv_public.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "converted.hpp"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace microsoft;

// the token macros give int
using Tokens = std::vector<long long>;

static const long long four = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT);
static const long long no_components = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_0_COMPONENT);
static const long long no_swizzle =
    four | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
    D3D10_SB_OPERAND_4_COMPONENT_NOSWIZZLE;

static long long
mask(long long components) {
  return four | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) | components;
}
static const long long all = mask(D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL);
static const long long to_x = mask(D3D10_SB_OPERAND_4_COMPONENT_MASK_X);

static long long
component(D3D10_SB_4_COMPONENT_NAME name) {
  return four | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE) |
         ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(name);
}
static const long long x = component(D3D10_SB_4_COMPONENT_X);

static Tokens
operand(D3D10_SB_OPERAND_TYPE type, long long selection, std::initializer_list<long long> index) {
  Tokens out{
      ENCODE_D3D10_SB_OPERAND_TYPE(type) | selection |
      ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(index.size() == 2 ? D3D10_SB_OPERAND_INDEX_2D : D3D10_SB_OPERAND_INDEX_1D)
  };
  out.insert(out.end(), index);
  return out;
}
static Tokens
temp(long long i, long long selection) {
  return operand(D3D10_SB_OPERAND_TYPE_TEMP, selection, {i});
}
static Tokens
uav(long long selection) {
  return operand(D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW, selection, {0});
}
static Tokens
output(long long selection) {
  return operand(D3D10_SB_OPERAND_TYPE_OUTPUT, selection, {0});
}
// l(a), and l(a, b, c, d)
static Tokens
scalar(long long a) {
  return {
      ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32) |
          ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_1_COMPONENT),
      a
  };
}
static Tokens
vector(long long a, long long b, long long c, long long d) {
  return {ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32) | four, a, b, c, d};
}

// adds an instruction: its opcode token, with its length, then its operands
static void
add(Tokens &program, long long opcode, std::initializer_list<Tokens> operands = {}) {
  size_t start = program.size();
  program.push_back(opcode);
  for (auto &o : operands)
    program.insert(program.end(), o.begin(), o.end());
  program[start] |= ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(program.size() - start);
}

enum Wait { no_wait, limited, unlimited };

static std::vector<uint32_t>
waiting_shader(D3D10_SB_TOKENIZED_PROGRAM_TYPE type, bool early_tests, Wait wait) {
  constexpr auto op = [](D3D10_SB_OPCODE_TYPE opcode) -> long long { return ENCODE_D3D10_SB_OPCODE_TYPE(opcode); };
  Tokens program{ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(type, 5, 0), 0};
  if (early_tests)
    add(program, op(D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS) | D3D11_SB_GLOBAL_FLAG_FORCE_EARLY_DEPTH_STENCIL);
  constexpr long long uint4 = ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 0) |
                              ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 1) |
                              ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 2) |
                              ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 3);
  add(program,
      op(D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED) |
          ENCODE_D3D10_SB_RESOURCE_DIMENSION(D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D) |
          ENCODE_D3D11_SB_RESOURCE_FLAGS(D3D11_SB_GLOBALLY_COHERENT_ACCESS),
      {uav(no_components), {uint4}});
  const bool positions = type == D3D10_SB_VERTEX_SHADER || type == D3D10_SB_GEOMETRY_SHADER;
  if (type == D3D10_SB_GEOMETRY_SHADER) {
    add(program, op(D3D10_SB_OPCODE_DCL_INPUT_SIV),
        {operand(D3D10_SB_OPERAND_TYPE_INPUT, all, {1, 0}), {ENCODE_D3D10_SB_NAME(D3D10_SB_NAME_POSITION)}});
    add(program,
        op(D3D10_SB_OPCODE_DCL_GS_INPUT_PRIMITIVE) | ENCODE_D3D10_SB_GS_INPUT_PRIMITIVE(D3D10_SB_PRIMITIVE_POINT));
    add(program, op(D3D10_SB_OPCODE_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY) |
                     ENCODE_D3D10_SB_GS_OUTPUT_PRIMITIVE_TOPOLOGY(D3D10_SB_PRIMITIVE_TOPOLOGY_POINTLIST));
  }
  if (positions)
    add(program, op(D3D10_SB_OPCODE_DCL_OUTPUT_SIV), {output(all), {ENCODE_D3D10_SB_NAME(D3D10_SB_NAME_POSITION)}});
  if (type == D3D10_SB_GEOMETRY_SHADER)
    add(program, op(D3D10_SB_OPCODE_DCL_MAX_OUTPUT_VERTEX_COUNT), {{1}});
  add(program, op(D3D10_SB_OPCODE_DCL_TEMPS), {{3}});
  if (type == D3D11_SB_COMPUTE_SHADER)
    add(program, op(D3D11_SB_OPCODE_DCL_THREAD_GROUP), {{1, 1, 1}});

  // r0.x counts the turns, r1.x is whether they are over, r2.x the texel
  constexpr auto if_not_zero = ENCODE_D3D10_SB_INSTRUCTION_TEST_BOOLEAN(D3D10_SB_INSTRUCTION_TEST_NONZERO);
  if (wait != no_wait) {
    add(program, op(D3D10_SB_OPCODE_MOV), {temp(0, to_x), scalar(0)});
    add(program, op(D3D10_SB_OPCODE_LOOP));
    add(program, op(D3D10_SB_OPCODE_UGE), {temp(1, to_x), temp(0, x), scalar(1000)});
    if (wait == limited)
      add(program, op(D3D10_SB_OPCODE_BREAKC) | if_not_zero, {temp(1, x)});
    add(program, op(D3D11_SB_OPCODE_LD_UAV_TYPED), {temp(2, to_x), vector(0, 0, 0, 0), uav(no_swizzle)});
    add(program, op(D3D10_SB_OPCODE_BREAKC) | if_not_zero, {temp(2, x)});
    add(program, op(D3D10_SB_OPCODE_IADD), {temp(0, to_x), temp(0, x), scalar(1)});
    add(program, op(D3D10_SB_OPCODE_ENDLOOP));
  }
  add(program, op(D3D11_SB_OPCODE_STORE_UAV_TYPED), {uav(all), vector(1, 0, 0, 0), vector(1, 1, 1, 1)});
  if (positions)
    add(program, op(D3D10_SB_OPCODE_MOV), {output(all), vector(0, 0, 0, 0x3f800000)});
  if (type == D3D10_SB_GEOMETRY_SHADER)
    add(program, op(D3D10_SB_OPCODE_EMIT));
  add(program, op(D3D10_SB_OPCODE_RET));
  program[1] = ENCODE_D3D10_SB_TOKENIZED_PROGRAM_LENGTH(program.size());
  return std::vector<uint32_t>(program.begin(), program.end());
}

// a container of the program and its signatures, each empty or of SV_Position in register 0
static std::vector<uint8_t>
container(D3D10_SB_TOKENIZED_PROGRAM_TYPE type, bool early_tests = false, Wait wait = limited) {
  const std::vector<uint32_t> empty{0, 8};
  // one element at 8: name at 32, index 0, D3D_NAME_POSITION, D3D_REGISTER_COMPONENT_FLOAT32, register 0, xyzw used
  std::vector<uint32_t> position{1, 8, 32, 0, 1, 3, 0, 0xf0f, 0, 0, 0};
  memcpy(position.data() + 8, "SV_Position", 12);
  const bool geometry = type == D3D10_SB_GEOMETRY_SHADER;
  const std::pair<DXBCFourCC, std::vector<uint32_t>> parts[] = {
      {DXBC_InputSignature, geometry ? position : empty},
      {DXBC_OutputSignature, geometry || type == D3D10_SB_VERTEX_SHADER ? position : empty},
      {DXBC_GenericShaderEx, waiting_shader(type, early_tests, wait)},
  };
  std::vector<uint8_t> out(sizeof(DXBCHeader) + std::size(parts) * sizeof(uint32_t));
  std::vector<uint32_t> offsets;
  for (auto &[fourcc, words] : parts) {
    offsets.push_back(out.size());
    DXBCBlobHeader header{fourcc, uint32_t(words.size() * sizeof(uint32_t))};
    out.insert(out.end(), (const uint8_t *)&header, (const uint8_t *)(&header + 1));
    out.insert(out.end(), (const uint8_t *)words.data(), (const uint8_t *)(words.data() + words.size()));
  }
  DXBCHeader header{};
  header.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  header.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  header.ContainerSizeInBytes = out.size();
  header.BlobCount = std::size(parts);
  memcpy(out.data(), &header, sizeof(header));
  memcpy(out.data() + sizeof(header), offsets.data(), offsets.size() * sizeof(uint32_t));
  return out;
}

// the module of one function of a pipeline with a vertex and a geometry shader that both wait
static std::string
convert_geometry(
    decltype(SM50CompileGeometryPipelineVertex) *compile, SM50_SHADER_METAL_VERSION version, std::string &message
) {
  sm50_shader_t shaders[2] = {};
  sm50_error_t error = nullptr;
  std::string library;
  auto failed = [&](const char *what) {
    char text[512] = "";
    SM50GetErrorMessage(error, text, sizeof(text));
    SM50FreeError(error);
    message = std::string(what) + text;
  };
  const D3D10_SB_TOKENIZED_PROGRAM_TYPE types[] = {D3D10_SB_VERTEX_SHADER, D3D10_SB_GEOMETRY_SHADER};
  for (unsigned i = 0; i < 2 && message.empty(); i++) {
    auto bytecode = container(types[i]);
    if (SM50Initialize(bytecode.data(), bytecode.size(), &shaders[i], nullptr, &error))
      failed("does not parse: ");
  }
  if (message.empty()) {
    SM50_SHADER_COMMON_DATA common{};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = version;
    SM50_SHADER_PSO_GEOMETRY_SHADER_DATA pso{};
    pso.next = &common;
    pso.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
    sm50_bitcode_t bitcode = nullptr;
    if (compile(shaders[0], shaders[1], (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&pso, "main", &bitcode, &error)) {
      failed("does not convert: ");
    } else {
      SM50_COMPILED_BITCODE compiled;
      SM50GetCompiledBitcode(bitcode, &compiled);
      library.assign((const char *)compiled.Data, compiled.Size);
      SM50DestroyBitcode(bitcode);
    }
  }
  for (auto shader : shaders)
    if (shader)
      SM50Destroy(shader);
  return module_of(library, message);
}

// whether the instruction right before the read is a texture fence on the read's texture
static bool
fenced(const llvm::CallInst &read) {
  auto fence = llvm::dyn_cast_or_null<llvm::CallInst>(read.getPrevNode());
  if (!fence || !fence->getCalledFunction() || !fence->getCalledFunction()->getName().starts_with("air.fence_texture"))
    return false;
  auto a = fence->getArgOperand(0), b = read.getArgOperand(0);
  auto x = llvm::dyn_cast<llvm::LoadInst>(a), y = llvm::dyn_cast<llvm::LoadInst>(b);
  return a == b || (x && y && x->getPointerOperand() == y->getPointerOperand());
}

int
main() {
  const struct {
    const char *stage; // the AIR metadata that names the module's function
    bool wanted;       // a fence
    std::string (*converted)(SM50_SHADER_METAL_VERSION, std::string &);
  } cases[] = {
      {"air.kernel", true,
       [](auto version, auto &message) { return convert(container(D3D11_SB_COMPUTE_SHADER), version, message); }},
      {"air.fragment", true,
       [](auto version, auto &message) { return convert(container(D3D10_SB_PIXEL_SHADER), version, message); }},
      {"air.vertex", false,
       [](auto version, auto &message) { return convert(container(D3D10_SB_VERTEX_SHADER), version, message); }},
      {"air.object", false,
       [](auto version, auto &message) {
         return convert_geometry(SM50CompileGeometryPipelineVertex, version, message);
       }},
      {"air.mesh", false, [](auto version, auto &message) {
         return convert_geometry(SM50CompileGeometryPipelineGeometry, version, message);
       }},
  };
  unsigned wrong = 0;
  for (auto &c : cases)
    for (auto [version, named] :
         {std::pair{SM50_SHADER_METAL_320, "Metal 3.2"}, std::pair{SM50_SHADER_METAL_400, "Metal 4"}}) {
      auto say = [&](const std::string &what) {
        printf("wrong: %s for %s: %s\n", c.stage, named, what.c_str());
        wrong++;
      };
      std::string message;
      auto bitcode = c.converted(version, message);
      if (bitcode.empty()) {
        say(message);
        continue;
      }
      llvm::LLVMContext context;
      auto module = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "converted"), context);
      if (!module) {
        say(llvm::toString(module.takeError()));
        continue;
      }
      auto functions = (*module)->getNamedMetadata(c.stage);
      if (!functions || !functions->getNumOperands()) {
        say("the module has no such function");
        continue;
      }
      unsigned reads = 0, fenced_reads = 0, fences = 0;
      for (auto &function : **module) {
        if (function.isDeclaration())
          continue;
        llvm::DominatorTree tree(function);
        llvm::LoopInfo loops(tree);
        for (auto &i : llvm::instructions(function)) {
          auto call = llvm::dyn_cast<llvm::CallInst>(&i);
          if (!call || !call->getCalledFunction() || !loops.getLoopFor(i.getParent()))
            continue;
          auto name = call->getCalledFunction()->getName();
          bool read = name.starts_with("air.read_texture") && name.contains(".device_coherent");
          reads += read;
          fenced_reads += read && fenced(*call);
          fences += name.contains("fence");
        }
      }
      if (reads != 1)
        say("coherent reads in a loop: " + std::to_string(reads) + ", not 1");
      if (c.wanted && !fenced_reads)
        say("no fence on the texture right before the read");
      if (!c.wanted && fences)
        say("fences in a loop: " + std::to_string(fences) + ", not 0");
    }
  for (auto [wait, named] : {std::pair{no_wait, "only stores"}, std::pair{limited, "waits for 1000 turns"},
                             std::pair{unlimited, "waits without a limit"}}) {
    SM50_SHADER_PSO_PIXEL_SHADER_DATA pso{};
    pso.type = SM50_SHADER_PSO_PIXEL_SHADER;
    pso.sample_mask = ~0u;
    pso.late_stores = true;
    std::string message;
    const auto bitcode = convert(container(D3D10_SB_PIXEL_SHADER, true, wait), SM50_SHADER_METAL_320, message, &pso);
    llvm::LLVMContext context;
    auto module = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "converted"), context);
    if (!module) {
      printf("wrong: a pixel shader with early tests that %s: %s %s\n", named, message.c_str(),
             llvm::toString(module.takeError()).c_str());
      wrong++;
      continue;
    }
    std::string said;
    llvm::raw_string_ostream out(said);
    (*module)->print(out, nullptr);
    const bool early = said.find("early_fragment_tests") != std::string::npos;
    if (early != (wait == unlimited)) {
      printf("wrong: a pixel shader with early tests that %s %s them\n", named, early ? "keeps" : "loses");
      wrong++;
    }
  }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
