// A decoded and validated module: immutable, shareable between instances.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/common.h"
#include "wasm/opcodes.h"
#include "wasm/types.h"

namespace pendulum {

// One pre-decoded instruction. The validator emits exactly one per source
// instruction, in source order, so an index into a function's `instrs` is a
// position that means the same thing to every engine.
//
// Field use by instruction (anything not listed leaves the fields zero):
//   br, br_if            a = target index, b = (height << 32) | carried slots
//   br_table             a = first entry in Code::branches, b = entry count
//                        (the last entry is the default)
//   if                   a = index to continue at when the condition is false
//   else                 a = index after the matching end
//   call, return_call    a = function index
//   call_indirect, ...   a = type index, b = table index
//   local.*              a = slot offset from the frame base, b = slot width
//   global.*             a = global index, b = slot width
//   drop, select         a = slot width
//   memory access        a = memory index, b = offset, x = lane (lane forms)
//   memory.size/grow/fill a = memory index
//   memory.init          a = data index, b = memory index
//   memory.copy          a = destination memory, b = source memory
//   table.init           a = element index, b = table index
//   table.copy           a = destination table, b = source table
//   other table ops      a = table index
//   data.drop, elem.drop a = segment index
//   i32/i64/f32/f64.const b = the value's bits
//   v128.const, shuffle  a = index into Code::v128s
//   lane ops             x = lane index
//   ref.func             a = function index
struct Instr {
  u16 op = 0;
  u8 x = 0;
  u8 y = 0;
  u32 a = 0;
  u64 b = 0;

  Op opcode() const { return static_cast<Op>(op); }
};
static_assert(sizeof(Instr) == 16);

// A resolved branch: continue at `target` after moving the top `arity` slots
// down to frame-relative slot `height`.
struct BranchTarget {
  u32 target = 0;
  u32 arity = 0;
  u32 height = 0;
};

// One clause of a try_table. `branch` indexes Code::branches: where to
// continue, and at which height the exception's values are placed.
struct CatchEntry {
  u8 kind = 0;  // CatchClause::Kind: bit 0 = also push the exception reference, bit 1 = catch all
  u32 tag = 0;  // module tag index, for the kinds that name one
  u32 branch = 0;
};

// The instructions strictly between `begin` (a try_table) and `end` (its
// end) are protected by the clauses [first_catch, first_catch + num_catches).
// Handlers are stored in source order, so of two handlers covering the same
// instruction the later one is the inner one.
struct Handler {
  u32 begin = 0;
  u32 end = 0;
  u32 first_catch = 0;
  u32 num_catches = 0;
};

// A run of consecutive locals of one type. Locals are kept run-length
// encoded because a function may legally declare up to 2^32-1 of them.
struct LocalGroup {
  u32 first_index = 0;
  u32 count = 0;
  ValType type;
  u64 first_slot = 0;
};

// Frames larger than this cannot be called (the call traps with stack
// exhaustion); it keeps every slot offset inside 32 bits.
inline constexpr u64 kMaxFrameSlots = 0x7FFF'FFFF;

inline constexpr u32 kUnreachableHeight = 0xFFFF'FFFF;

// The executable form of one function, produced by the validator.
struct Code {
  std::vector<Instr> instrs;
  std::vector<u32> offsets;  // byte offset of each instruction in the binary
  // Frame-relative height of the operand stack (in slots, locals included)
  // just before each instruction, or kUnreachableHeight for an instruction
  // the validator found unreachable. The fast engine's translator and its
  // exits rely on it; the validator is the only place that computes it.
  std::vector<u32> heights;
  std::vector<BranchTarget> branches;  // br_table entries and catch clauses
  std::vector<Handler> handlers;       // exception handlers, see Handler
  std::vector<CatchEntry> catches;
  std::vector<V128> v128s;
  std::vector<LocalGroup> locals;  // parameters first
  u32 param_slots = 0;
  u32 result_slots = 0;
  u32 local_slots = 0;  // parameters and locals; saturates at kMaxFrameSlots + 1
  u32 max_slots = 0;    // locals plus the deepest operand stack; saturates too
};

// A constant expression (global initialiser, segment offset, element item).
struct ConstExpr {
  std::vector<Instr> instrs;  // without the terminating end
  std::vector<V128> v128s;
  std::size_t offset = 0;
};

struct Import {
  std::string module;
  std::string name;
  ExternKind kind = ExternKind::Func;
  u32 index = 0;  // position in the corresponding index space
};

struct Export {
  std::string name;
  ExternKind kind = ExternKind::Func;
  u32 index = 0;
};

struct ElemSegment {
  enum class Mode : u8 { Active, Passive, Declarative };
  Mode mode = Mode::Passive;
  ValType type = ValType::funcref();
  u32 table = 0;
  ConstExpr offset;
  std::vector<ConstExpr> items;
};

struct DataSegment {
  enum class Mode : u8 { Active, Passive };
  Mode mode = Mode::Passive;
  u32 memory = 0;
  ConstExpr offset;
  u32 bytes_offset = 0;  // range in Module::bytes
  u32 bytes_size = 0;
};

struct FuncBody {
  u32 offset = 0;  // of the first instruction, in Module::bytes
  u32 size = 0;    // of the instruction sequence including the final end
  std::vector<LocalGroup> locals;  // declared locals only; slots not yet assigned
};

struct Module {
  std::vector<u8> bytes;  // the binary this module was decoded from
  Features features;

  std::vector<FuncType> types;
  std::vector<Import> imports;

  // Index spaces. Imports come first in each.
  std::vector<u32> funcs;  // type index of every function
  std::vector<TableType> tables;
  std::vector<MemType> memories;
  std::vector<GlobalType> globals;
  std::vector<u32> tags;  // type index of every tag
  u32 num_imported_funcs = 0;
  u32 num_imported_tables = 0;
  u32 num_imported_memories = 0;
  u32 num_imported_globals = 0;
  u32 num_imported_tags = 0;

  std::vector<ConstExpr> global_inits;  // one per defined global
  // One per defined table: the initial value of every element. An empty
  // expression (no instructions) means null.
  std::vector<ConstExpr> table_inits;
  std::vector<Export> exports;
  std::optional<u32> start;
  std::vector<ElemSegment> elems;
  std::vector<DataSegment> datas;
  std::optional<u32> data_count;

  std::vector<FuncBody> bodies;  // one per defined function
  std::vector<Code> code;        // one per defined function, set by validation

  // Functions that may be the operand of ref.func inside a function body.
  std::vector<bool> declared_funcs;

  // From the name section, when present and well formed.
  std::string name;
  std::unordered_map<u32, std::string> func_names;

  bool validated = false;

  const FuncType& func_type(u32 func_index) const { return types[funcs[func_index]]; }
  const Export* find_export(std::string_view export_name) const {
    for (const Export& e : exports)
      if (e.name == export_name) return &e;
    return nullptr;
  }
};

// Decodes and validates a binary. On success the module is ready to
// instantiate; on failure the Error says whether the binary was malformed
// (could not be decoded) or invalid (decoded, but ill-typed).
Result<std::shared_ptr<const Module>> load_module(Bytes binary, Features features = Features::wasm3());

// The two phases of load_module, exposed for tests and tools.
std::shared_ptr<Module> decode_module(Bytes binary, Features features);  // throws ModuleError
void validate_module(Module& module);                                   // throws ModuleError

}  // namespace pendulum
