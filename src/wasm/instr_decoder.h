// Decoding of single instructions and of the types that appear inside them.
// Shared by the module decoder (constant expressions) and the validator
// (function bodies).
#pragma once

#include <vector>

#include "base/reader.h"
#include "wasm/opcodes.h"
#include "wasm/types.h"

namespace pendulum {

struct BlockType {
  enum class Kind : u8 { Empty, Value, TypeIndex };
  Kind kind = Kind::Empty;
  ValType value;
  u32 type_index = 0;
};

struct CatchClause {
  enum class Kind : u8 { Catch = 0, CatchRef = 1, CatchAll = 2, CatchAllRef = 3 };
  Kind kind = Kind::Catch;
  u32 tag = 0;
  u32 label = 0;
};

// One instruction with its immediates, as found in the binary.
struct DecodedInstr {
  Op op = Op::Nop;
  std::size_t offset = 0;  // absolute byte offset of the opcode
  u32 index = 0;   // label, function, local, global, table, type, segment, tag or memory index
  u32 index2 = 0;  // the second index, where there is one
  u64 value = 0;   // constant bits, or the memarg offset
  u32 align = 0;   // memarg alignment exponent
  u8 lane = 0;
  V128 v128;       // v128.const bytes or shuffle lanes
  BlockType block;
  std::vector<u32> labels;     // br_table, default last
  std::vector<ValType> types;  // typed select
  std::vector<CatchClause> catches;
};

ValType read_valtype(Reader& r, const Features& features);
ValType read_reftype(Reader& r, const Features& features);

// Reads one instruction. Throws ModuleError(Malformed) on a bad encoding or
// an opcode that does not exist at this feature level.
void decode_instr(Reader& r, const Features& features, DecodedInstr& out);

}  // namespace pendulum
