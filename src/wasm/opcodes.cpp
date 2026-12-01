#include "wasm/opcodes.h"

#include <array>

namespace pendulum {

namespace {

constexpr OpInfo kInfo[] = {
#define X(name, prefix, code, text, imm, arg, sig) {text, prefix, code, ImmKind::imm, arg, sig},
#include "wasm/opcodes.def"
#undef X
    {"end", 0x00, 0x0B, ImmKind::None, 0, "*"},  // FuncEnd
};
static_assert(sizeof(kInfo) / sizeof(kInfo[0]) == kNumOps);

struct Tables {
  std::array<u16, 256> plain;
  std::array<u16, 256> fc;
  std::array<u16, 256> fd;
};

constexpr Tables build_tables() {
  Tables t{};
  for (auto& e : t.plain) e = static_cast<u16>(Op::Count);
  for (auto& e : t.fc) e = static_cast<u16>(Op::Count);
  for (auto& e : t.fd) e = static_cast<u16>(Op::Count);
  for (u32 i = 0; i < static_cast<u32>(Op::FuncEnd); ++i) {
    const OpInfo& info = kInfo[i];
    auto& table = info.prefix == 0xFC ? t.fc : info.prefix == 0xFD ? t.fd : t.plain;
    table[info.code] = static_cast<u16>(i);
  }
  return t;
}

constexpr Tables kTables = build_tables();

}  // namespace

const OpInfo& op_info(Op op) { return kInfo[static_cast<u32>(op)]; }

Op lookup_op(u8 prefix, u32 code) {
  if (code > 0xFF) return Op::Count;
  switch (prefix) {
    case 0x00: return static_cast<Op>(kTables.plain[code]);
    case 0xFC: return static_cast<Op>(kTables.fc[code]);
    case 0xFD: return static_cast<Op>(kTables.fd[code]);
    default: return Op::Count;
  }
}

}  // namespace pendulum
