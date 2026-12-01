// The instruction set as an enum plus a metadata table (see opcodes.def).
#pragma once

#include "base/common.h"

namespace pendulum {

enum class Op : u16 {
#define X(name, prefix, code, text, imm, arg, sig) name,
#include "wasm/opcodes.def"
#undef X
  // Internal instructions, never present in a binary.
  FuncEnd,  // the final `end` of a function body: returns to the caller
  Count,
};

inline constexpr u32 kNumOps = static_cast<u32>(Op::Count);

// The kind of immediate operands that follow an opcode in the binary.
enum class ImmKind : u8 {
  None,
  Block,         // block type
  TryTable,      // block type, catch clauses
  Label,         // label index
  BrTable,       // vector of labels, default label
  Func,          // function index
  CallIndirect,  // type index, table index
  Local,
  Global,
  Table,
  Mem,     // memarg (alignment, optional memory index, offset)
  MemIdx,  // memory index
  I32,
  I64,
  F32,
  F64,
  V128,     // 16 literal bytes
  Shuffle,  // 16 lane indices
  Lane,     // one lane index
  MemLane,  // memarg, lane index
  RefNull,  // heap type
  SelectT,  // vector of value types
  MemoryInit,  // data index, memory index
  DataDrop,    // data index
  MemoryCopy,  // destination memory, source memory
  TableInit,   // element index, table index
  ElemDrop,    // element index
  TableCopy,   // destination table, source table
  Tag,         // tag index
};

struct OpInfo {
  const char* name;
  u8 prefix;
  u32 code;
  ImmKind imm;
  u8 arg;
  const char* sig;
};

const OpInfo& op_info(Op op);

// The instruction with this encoding, or Op::Count if there is none.
Op lookup_op(u8 prefix, u32 code);

}  // namespace pendulum
