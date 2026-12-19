// contract: a typed buffer read through a root signature's descriptor table looks its element up in the sparse mapping
// table (BufferResidency) only when the instruction stores a status: the walk is a loop the optimizer cannot drop, and
// a read that takes no status would pay it on every raw, structured or reserved view it may be given. a cs_5_0 kernel
// of an ld_uav_typed of a typed buffer UAV in a table, written here from the tokenized program format, converts with no
// walk; the same kernel with ld_uav_typed_s, whose status it stores, converts with walks, which shows the walk is what
// the check finds. each is converted for Metal 3.2 and for Metal 4 and disassembled by Apple's verifier (the Metal
// toolchain's metal-opt)
#include "DXBCParser/BlobContainer.h"
#include "airconv_public.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "converted.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

using namespace microsoft;

// the token macros give int
using Tokens = std::vector<long long>;

static long long
operand(D3D10_SB_OPERAND_TYPE type, long long selection) {
  return ENCODE_D3D10_SB_OPERAND_TYPE(type) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) |
         selection;
}
static const long long none = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_0_COMPONENT);
static const long long all =
    ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
    ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
    D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL;
static const long long x = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
                           ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                           D3D10_SB_OPERAND_4_COMPONENT_MASK_X;
static const long long xyzw =
    ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
    ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
    D3D10_SB_OPERAND_4_COMPONENT_NOSWIZZLE;
static const long long xxxx =
    ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
    ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
    ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(0, 0, 0, 0);
static const long long uint4 = ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 0) |
                               ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 1) |
                               ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 2) |
                               ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_UINT, 3);

static Tokens
immediate(long long a) {
  return {
      ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32) |
          ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT),
      a, 0, 0, 0
  };
}
static Tokens
temp(unsigned i, long long selection) {
  return {operand(D3D10_SB_OPERAND_TYPE_TEMP, selection), i};
}
static Tokens
uav(long long selection) {
  return {operand(D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW, selection), 0};
}
static Tokens
instruction(long long opcode, std::initializer_list<Tokens> operands) {
  Tokens out{opcode};
  for (auto &o : operands)
    out.insert(out.end(), o.begin(), o.end());
  out[0] |= ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(out.size());
  return out;
}

// a kernel of one thread on u0, a typed buffer UAV of uint4: reads element 0 into r0, with its status in r1 when
// `status`, and writes r0 to element 1 and r1 to element 2
static std::vector<uint32_t>
kernel(bool status) {
  Tokens program{ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(D3D11_SB_COMPUTE_SHADER, 5, 0), 0};
  auto add = [&](const Tokens &t) { program.insert(program.end(), t.begin(), t.end()); };
  add(instruction(
      ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED) |
          ENCODE_D3D10_SB_RESOURCE_DIMENSION(D3D10_SB_RESOURCE_DIMENSION_BUFFER),
      {uav(none), {uint4}}
  ));
  add(instruction(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_TEMPS), {{2}}));
  add(instruction(ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_DCL_THREAD_GROUP), {{1, 1, 1}}));
  if (status)
    add(instruction(
        ENCODE_D3D10_SB_OPCODE_TYPE(D3DWDDM1_3_SB_OPCODE_LD_UAV_TYPED_FEEDBACK),
        {temp(0, all), temp(1, x), immediate(0), uav(xyzw)}
    ));
  else
    add(
        instruction(ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_LD_UAV_TYPED), {temp(0, all), immediate(0), uav(xyzw)})
    );
  add(
      instruction(ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_STORE_UAV_TYPED), {uav(all), immediate(1), temp(0, xyzw)})
  );
  if (status)
    add(instruction(
        ENCODE_D3D10_SB_OPCODE_TYPE(D3D11_SB_OPCODE_STORE_UAV_TYPED), {uav(all), immediate(2), temp(1, xxxx)}
    ));
  add(instruction(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_RET), {}));
  program[1] = ENCODE_D3D10_SB_TOKENIZED_PROGRAM_LENGTH(program.size());
  return std::vector<uint32_t>(program.begin(), program.end());
}

// a container of the given blobs
static std::vector<uint8_t>
container(std::initializer_list<std::pair<DXBCFourCC, std::vector<uint8_t>>> blobs) {
  std::vector<uint8_t> out(sizeof(DXBCHeader) + blobs.size() * sizeof(uint32_t));
  std::vector<uint32_t> offsets;
  for (auto &[fourcc, data] : blobs) {
    offsets.push_back(out.size());
    DXBCBlobHeader header{fourcc, uint32_t(data.size())};
    out.insert(out.end(), (const uint8_t *)&header, (const uint8_t *)&header + sizeof(header));
    out.insert(out.end(), data.begin(), data.end());
  }
  DXBCHeader header{};
  header.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  header.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  header.ContainerSizeInBytes = out.size();
  header.BlobCount = blobs.size();
  memcpy(out.data(), &header, sizeof(header));
  memcpy(out.data() + sizeof(header), offsets.data(), offsets.size() * sizeof(uint32_t));
  return out;
}

static std::vector<uint8_t>
bytes(const std::vector<uint32_t> &words) {
  return std::vector<uint8_t>((const uint8_t *)words.data(), (const uint8_t *)(words.data() + words.size()));
}

// a root signature 1.0 (RTS0) of one descriptor table, visible to all stages, of one UAV range at u0: its header (the
// version, the parameters and their offset, no static samplers, no flags), the parameter (a table), the table (one
// range at offset 36) and the range (UAV, one descriptor, register 0, space 0, at the table's start)
static const std::vector<uint32_t> root_signature = {1, 1, 24, 0, 0, 0, 0, 0, 36, 1, 44, 1, 1, 0, 0, 0};

// the module the kernel converts to, as Apple's verifier prints it; empty, with `message` saying why, when it does not
static std::string
disassemble(const std::vector<uint32_t> &program, SM50_SHADER_METAL_VERSION version, std::string &message) {
  auto root = container({{DXBC_RootSignature, bytes(root_signature)}});
  SM50_SHADER_ROOT_SIGNATURE_DATA rootsig{nullptr, SM50_SHADER_ROOT_SIGNATURE, root.data(), root.size()};
  const uint32_t empty[2] = {0, 8};
  auto shader = container(
      {{DXBC_InputSignature, bytes({empty[0], empty[1]})},
       {DXBC_OutputSignature, bytes({empty[0], empty[1]})},
       {DXBC_GenericShaderEx, bytes(program)}}
  );
  std::string module = convert(shader, version, message, &rootsig);
  if (module.empty())
    return "";
  char in[] = "/tmp/texel_residency.XXXXXX", out[] = "/tmp/texel_residency_ir.XXXXXX";
  int fd = mkstemp(in), outfd = mkstemp(out);
  if (fd < 0 || outfd < 0) {
    message = "the module could not be written for the verifier";
    return "";
  }
  close(outfd);
  const auto written = write(fd, module.data(), module.size());
  close(fd);
  std::string text;
  if (written == ssize_t(module.size())) {
    std::string command = verifier() + " -S '" + in + "' -o '" + out + "' </dev/null 2>&1";
    FILE *pipe = popen(command.c_str(), "r");
    char line[512];
    std::string said;
    while (pipe && fgets(line, sizeof(line), pipe))
      said += line;
    if (pipe && pclose(pipe) == 0) {
      if (FILE *f = fopen(out, "r")) {
        while (size_t n = fread(line, 1, sizeof(line), f))
          text.append(line, n);
        fclose(f);
      }
    } else {
      message = said.empty() ? "the verifier did not run" : said.substr(0, said.find('\n'));
    }
  } else {
    message = "the module could not be written for the verifier";
  }
  unlink(in);
  unlink(out);
  return text;
}

// the walks of the sparse mapping table in a module: each is a loop over the table's entries, which a phi of a
// pointer into the table (in the constant address space, to i64 or, as LLVM 23 steps it, to i8 in the verifier's typed
// pointers) steps
static unsigned
walks(const std::string &text) {
  unsigned count = 0;
  for (const std::string step : {"phi i64 addrspace(2)*", "phi i8 addrspace(2)*"})
    for (size_t at = text.find(step); at != std::string::npos; at = text.find(step, at + 1))
      count++;
  return count;
}

int
main() {
  unsigned wrong = 0;
  for (auto [version, named] :
       {std::pair{SM50_SHADER_METAL_320, "Metal 3.2"}, std::pair{SM50_SHADER_METAL_400, "Metal 4"}})
    for (bool status : {false, true}) {
      const char *read = status ? "ld_uav_typed_s" : "ld_uav_typed";
      std::string message, text = disassemble(kernel(status), version, message);
      if (text.empty()) {
        printf("wrong: %s for %s %s\n", read, named, message.c_str());
        wrong++;
        continue;
      }
      unsigned found = walks(text);
      printf("fact: %s for %s walks the sparse mapping table %u times\n", read, named, found);
      if (status ? !found : found != 0) {
        printf(
            "wrong: %s for %s %s\n", read, named,
            status ? "walks no sparse mapping table, so the check finds no walk" : "walks the sparse mapping table"
        );
        wrong++;
      }
    }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
