// The fast engine: register-style internal code, translated once per function.
//
// It runs on exactly the state the reference engine uses (docs/DESIGN.md
// section 3.1): the same slot stack, the same plain-data frames, the same
// store. What it changes is how a function body is executed between two
// "canonical points":
//
//   - operands are read from wherever they already are (a local's slot, or
//     the operand's own stack slot) instead of being copied to the top of the
//     stack first, so `local.get` costs nothing;
//   - constants and comparisons are fused into the instructions that use them;
//   - the step counter is advanced once per straight-line segment, by the
//     instruction that ends the segment.
//
// At every segment boundary (a branch, a label, a call, a return) all live
// operands are back in their own stack slots and the step count is exact, so
// the thread is in the state the reference engine would be in, and the two
// engines can hand over to each other there. Instructions without a native
// handler are executed by the reference engine, in place.
#pragma once

#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "runtime/fast_ops.def"
#include "runtime/store.h"
#include "runtime/thread.h"

namespace pendulum {

// One internal instruction, or one data word following an instruction.
// `op` is the internal opcode (switch dispatch) or the handler's address
// (threaded dispatch). a/b/c/d are frame slot numbers or small immediates; c
// and d together also serve as a 32-bit immediate.
struct FInstr {
  u64 op = 0;
  u16 a = 0, b = 0, c = 0, d = 0;

  u32 imm() const { return static_cast<u32>(c) | (static_cast<u32>(d) << 16); }
  void set_imm(u32 v) {
    c = static_cast<u16>(v);
    d = static_cast<u16>(v >> 16);
  }
};
static_assert(sizeof(FInstr) == 16);

// Internal opcodes. The families come from fast_ops.def; the base ones are
// listed here. "n" is the number of source instructions the segment has
// completed once this instruction completes; the instruction adds it to the
// step count. Branch targets are relative to the branching instruction.
//
//   Charge        n = imm. Ends a segment that falls through into a label.
//   Copy          fp[a] = fp[b]
//   Const         fp[a] = zero-extended imm
//   Const64       fp[a] = the next word's `op`
//   GlobalGet     fp[a] = global imm          GlobalSet: global imm = fp[a]
//   Select        fp[a] = fp[d] ? fp[b] : fp[c]
//   Br            n = a; ip += imm
//   BrIf          n = b; if (fp[a] != 0) ip += imm      BrUnless: if (fp[a] == 0)
//   BrTable       n = b; index fp[a]; imm entries follow, one word each, target in imm
//   Call          n = b; a = operand height at the call; imm = function index
//   CallIndirect  n = b; a = operand height (table index on top); c = type, d = table
//   TailCall      like Call, for return_call
//   Ret           n = a; results are already in fp[0..)
//   Unreachable   traps
//   Fallback      the next imm source instructions run on the reference engine
//   <Binop>       fp[a] = fp[b] op fp[c]          <Binop>Imm: fp[a] = fp[b] op imm
//   <Unop>        fp[a] = op fp[b]
//   <Load>        fp[a] = memory[fp[b] + imm]     <Store>: memory[fp[a] + imm] = fp[b]
//   Br<Cmp>       n = c; if (fp[a] cmp fp[b]) ip += d (signed 16 bits)
//   BrImm<Cmp>    n = c; if (fp[a] cmp b) ip += d (b and d signed 16 bits)
enum class FOp : u16 {
#define PEN_Y(Name) Name,
  PEN_FAST_ALL_OPS()
#undef PEN_Y
  Count,
};

enum class Dispatch : u8 {
  Switch,  // a loop around a switch: portable to every compiler
  Goto,    // computed goto ("labels as values"): GCC and Clang
  Tail,    // one function per handler, chained with guaranteed tail calls
};

// Whether this build contains the given dispatch variant.
bool dispatch_available(Dispatch d);
const char* dispatch_name(Dispatch d);
// The variant "fast" means in this build: computed goto, else tail calls,
// else the switch.
Dispatch best_dispatch();

struct FastOptions {
  Dispatch dispatch = Dispatch::Switch;
  // Fuse constants into immediate forms, comparisons into branches, and
  // results into the `local.set` that follows. Off = the plain register form.
  bool fusion = true;
};

inline constexpr u32 kNoEntry = 0xFFFF'FFFF;

// The translated form of one function.
struct FastCode {
  // False if the function cannot be run by the fast engine at all (its frame
  // needs slot numbers that do not fit in 16 bits). It then runs on the
  // reference engine.
  bool usable = false;
  bool bound = false;  // `op` fields hold handler addresses instead of FOp values
  const Code* source = nullptr;
  std::vector<FInstr> code;
  // For each internal instruction: the source instruction it implements and
  // the first source instruction of its segment. Their difference is the
  // number of steps the segment had completed when the instruction started,
  // which turns "trapped at this internal instruction" into an exact count.
  std::vector<u32> src_of;
  std::vector<u32> seg_start_of;
  // For each source instruction that starts a segment: the index of the
  // segment's first internal instruction; kNoEntry for every other one.
  std::vector<u32> entry_of;
  // Marks the words of `code` that are data (wide constants, branch tables)
  // rather than instructions; they are skipped when handlers are bound.
  std::vector<u8> is_data;
  // Segment heads currently replaced by Break, with the instruction each
  // one replaced (see fast_set_breakpoints).
  std::vector<std::pair<u32, u64>> patched;
};

// Per-store state of the fast engine: its options and the translated code.
// Code is cached per store because it depends on the options.
struct FastState {
  FastOptions options;
  std::unordered_map<const Code*, std::unique_ptr<FastCode>> by_code;
  std::vector<FastCode*> by_func;  // indexed by function address; null = not looked up yet
  // The source instructions that hold a breakpoint, per function body.
  std::unordered_map<const Code*, std::vector<u32>> breakpoints;
  // The engine only checks the step limit where control goes backwards or
  // changes frame, so it must stop this many steps short of the limit: the
  // longest run it can make between two checks, which is bounded by the
  // longest translated function. See run_engine.
  u64 slack = 1;
  // Statistics, for tests and reports.
  u64 functions_translated = 0;
  u64 functions_unusable = 0;
  u64 source_instrs = 0;
  u64 fast_instrs = 0;
  u64 fallback_instrs = 0;  // source instructions translated to Fallback
};

// Selects the fast engine for every later invocation on `store`. Returns
// false (and changes nothing) if this build lacks the requested dispatch.
bool use_fast_engine(Store& store, FastOptions options);

// Selects an engine by the name the tools accept: "reference"; "fast" (the
// best dispatch this build has); "fast-switch", "fast-goto", "fast-tail"; and
// any fast name followed by "-plain" for the form without fusion. Returns
// false for an unknown name or a dispatch this build lacks.
bool select_engine(Store& store, std::string_view name);

// Translates `code` (a function of `module`). Always returns an object; check
// `usable`. Handlers are not yet bound: `op` holds FOp values.
// `fallback_instrs`, if given, receives the number of source instructions
// that were left to the reference engine.
std::unique_ptr<FastCode> translate_fast(const Module& module, const Code& code, const FastOptions& options,
                                         u64* fallback_instrs = nullptr);

// Breakpoints (docs/DESIGN.md section 9.3). Declares that the source
// instructions `pcs` of `code` hold breakpoints, replacing any earlier set
// for that function. The engine does not stop *at* a breakpoint: it stops,
// with RunStatus::Break, at the head of any segment that contains one, and
// code without breakpoints is untouched. Requires the fast engine.
void fast_set_breakpoints(Store& store, const Code* code, std::vector<u32> pcs);

// True if the thread's top frame is at the head of a segment of a function
// the fast engine runs, i.e. the fast engine would start right here.
bool fast_at_segment_head(Store& store, const Thread& thread);

// The translated code of function `func_addr`, translating it on first use.
// Must not be called for a host function.
FastCode* fast_code_for(Store& store, u32 func_addr);

// Runs the top frame of `thread`, which must be at the segment head `entry`
// with more than FastState::slack steps to go before `step_limit`, until a
// RunStatus condition. Returns Reenter or NeedPrecise where the driver must
// decide how to continue; never returns Paused.
RunResult run_fast(Store& store, Thread& thread, u64 step_limit, FastCode& code, u32 entry);

// The engine-independent entry point used by the driver: runs on the engine
// the store is configured for, switching engines where one cannot continue.
// Returns only Finished, Trapped, Paused or HostCall, and Break if
// breakpoints have been declared.
RunResult run_engine(Store& store, Thread& thread, u64 step_limit);

}  // namespace pendulum
