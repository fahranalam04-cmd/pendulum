// The fast engine's run loop, in three dispatch variants generated from one
// set of handlers (fast_ops.inc), and the driver that moves a thread between
// the fast engine and the reference engine.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "runtime/fast.h"
#include "runtime/numeric.h"
#include "runtime/slot_conv.h"

// Which dispatch variants this compiler can build. The switch is always
// there; it is the portable fallback (MSVC has neither of the others).
#if defined(__GNUC__) && !defined(PENDULUM_PORTABLE_DISPATCH_ONLY)
#define PEN_HAVE_GOTO 1
#else
#define PEN_HAVE_GOTO 0
#endif

// (WebAssembly itself only has guaranteed tail calls when the tail-call
// feature is switched on: Emscripten's -mtail-call.)
#if defined(PENDULUM_PORTABLE_DISPATCH_ONLY) || (defined(__wasm__) && !defined(__wasm_tail_call__))
#define PEN_HAVE_TAIL 0
#elif defined(__clang__) && defined(__has_cpp_attribute) && __has_cpp_attribute(clang::musttail)
#define PEN_HAVE_TAIL 1
#define PEN_MUSTTAIL [[clang::musttail]]
#elif defined(__GNUC__) && !defined(__clang__) && defined(__has_cpp_attribute) && __has_cpp_attribute(gnu::musttail)
#define PEN_HAVE_TAIL 1
#define PEN_MUSTTAIL [[gnu::musttail]]
#else
#define PEN_HAVE_TAIL 0
#endif

namespace pendulum {

namespace {

// What a handler needs beyond `ip` and `fp`.
struct FastCtx {
  Store* store = nullptr;
  Thread* t = nullptr;
  FastState* state = nullptr;
  u64* slots = nullptr;

  // The current frame's function and instance.
  FastCode* cur = nullptr;
  const FInstr* code = nullptr;
  Instance* inst = nullptr;
  Global* const* globals = nullptr;
  // Memory 0 of the instance. The base and size are cached; they are read
  // again whenever something that could grow a memory has run.
  Memory* mem = nullptr;
  const u8* mem_base = nullptr;
  u64 mem_size = 0;

  // Handlers keep `fp` and `left` in registers; helpers that change them
  // pass the new values back here.
  u64* fp = nullptr;
  i64 left = 0;
  // The step count is `steps_base - left`: handlers only ever subtract from
  // `left`, and stop to let the driver decide when it reaches zero.
  u64 steps_base = 0;
  u64 limit = 0;

  RunResult result;
};

inline u64 steps_now(const FastCtx* cx) { return cx->steps_base - static_cast<u64>(cx->left); }

// Sets `left` from the step limit and the current slack. Called on entry and
// whenever the slack grows (a longer function was translated).
void set_budget(FastCtx* cx, u64 now) {
  const u64 slack = cx->state->slack;
  const u64 soft = cx->limit > slack ? cx->limit - slack : 0;
  const u64 room = soft > now ? soft - now : 0;
  cx->left = static_cast<i64>(std::min<u64>(room, u64{1} << 62));
  cx->steps_base = now + static_cast<u64>(cx->left);
}

inline void refresh_memory(FastCtx* cx) {
  if (cx->mem) {
    cx->mem_base = cx->mem->data();
    cx->mem_size = cx->mem->size();
  }
}

void set_instance(FastCtx* cx, Instance* inst) {
  cx->inst = inst;
  cx->globals = inst->global_ptrs.data();
  cx->mem = inst->memory_ptrs.empty() ? nullptr : inst->memory_ptrs[0];
  cx->mem_base = nullptr;
  cx->mem_size = 0;
  refresh_memory(cx);
}

inline u32 index_of(const FastCtx* cx, const FInstr* ip) { return static_cast<u32>(ip - cx->code); }
inline u32 base_of(const FastCtx* cx, const u64* fp) { return static_cast<u32>(fp - cx->slots); }

// The translated code of a function, translating it now if this is its
// first call.
FastCode* code_of(FastCtx* cx, u32 func_addr) {
  FastState& fs = *cx->state;
  if (func_addr < fs.by_func.size()) {
    if (FastCode* fc = fs.by_func[func_addr]) return fc;
  }
  const u64 slack = fs.slack;
  FastCode* fc = fast_code_for(*cx->store, func_addr);
  if (fs.slack != slack) set_budget(cx, steps_now(cx));
  return fc;
}

// ---- leaving the engine ----
//
// Each of these writes the thread back in canonical form: the top frame's pc
// is a source instruction index, sp is the height the validator computed for
// that instruction, steps is exact.

// Stops at the head of the segment `ip` begins.
void fast_stop_at_head(FastCtx* cx, const FInstr* ip, const u64* fp) {
  Thread& t = *cx->t;
  const u32 pc = cx->cur->seg_start_of[index_of(cx, ip)];
  t.frames.back().pc = pc;
  t.sp = base_of(cx, fp) + cx->cur->source->heights[pc];
  t.steps = steps_now(cx);
  cx->result = RunResult{RunStatus::NeedPrecise, Trap::None};
}

// Stops at the head of the segment `ip` begins because it holds a breakpoint.
void fast_break(FastCtx* cx, const FInstr* ip, const u64* fp) {
  fast_stop_at_head(cx, ip, fp);
  cx->result = RunResult{RunStatus::Break, Trap::None};
}

// The instruction at `ip` traps. Its segment has not been charged yet, so
// the instructions the segment completed before it are added here.
//
// The operand slots of the trapping frame are not canonical: an operand that
// was never copied out of its local is not in its stack slot. Everything
// else (frames, locals, memories, globals, tables, steps) is exact.
void fast_trap(FastCtx* cx, const FInstr* ip, const u64* fp, Trap trap) {
  Thread& t = *cx->t;
  const u32 i = index_of(cx, ip);
  const u32 pc = cx->cur->src_of[i];
  t.frames.back().pc = pc;
  t.sp = base_of(cx, fp) + cx->cur->source->heights[pc];
  t.steps = steps_now(cx) + (pc - cx->cur->seg_start_of[i]);
  cx->result = RunResult{RunStatus::Trapped, trap};
}

// Makes `fc`, a function of `inst` whose frame starts at slot `base`, the
// current frame.
inline void switch_frame(FastCtx* cx, FastCode* fc, Instance* inst, u32 base) {
  cx->cur = fc;
  cx->code = fc->code.data();
  cx->fp = cx->slots + base;
  if (inst != cx->inst) set_instance(cx, inst);
}

// call / return_call of `callee_addr`, whose arguments are the slots just
// below frame height `height`. The call instruction is the last of its
// segment and carries the segment's step count in `b`.
const FInstr* fast_call(FastCtx* cx, const FInstr* ip, u64* fp, u32 callee_addr, u32 height, bool tail) {
  Thread& t = *cx->t;
  const FuncInst& callee = cx->store->funcs[callee_addr];
  const u32 i = index_of(cx, ip);
  const u32 pc = cx->cur->src_of[i];
  const u32 n = ip->b;
  const u32 frame_base = base_of(cx, fp);
  const u32 sp = frame_base + height;
  const u32 ps = callee.param_slots;
  Frame& fr = t.frames.back();

  if (callee.is_host()) {
    // The driver performs the call and counts it; everything before it in
    // the segment is counted here.
    cx->left -= static_cast<i64>(n) - 1;
    if (tail) {
      if (ps) std::memmove(fp, cx->slots + sp - ps, ps * sizeof(u64));
      t.frames.pop_back();
      t.sp = frame_base + ps;
    } else {
      fr.pc = pc;
      t.sp = sp;
    }
    t.steps = steps_now(cx);
    t.pending_host = callee_addr;
    t.pending_host_tail = tail;
    t.pending_host_caller = cx->inst;
    cx->result = RunResult{RunStatus::HostCall, Trap::None};
    return nullptr;
  }

  const Code& c = *callee.code;
  const u32 base = tail ? frame_base : sp - ps;
  if ((!tail && t.frames.size() >= t.max_frames) || static_cast<u64>(base) + c.max_slots > t.slot_cap) {
    fast_trap(cx, ip, fp, Trap::StackExhausted);
    return nullptr;
  }
  if (tail) {
    if (ps) std::memmove(fp, cx->slots + sp - ps, ps * sizeof(u64));
    t.frames.pop_back();
  } else {
    fr.pc = pc + 1;  // the return address
  }
  u64* const nfp = cx->slots + base;
  std::fill(nfp + ps, nfp + c.local_slots, u64{0});  // locals start as zero / null
  t.frames.push_back(Frame{callee_addr, 0, base});
  cx->left -= n;

  FastCode* fc = code_of(cx, callee_addr);
  if (!fc->usable || cx->left <= 0) {
    // The callee's frame is complete; the driver continues from its start.
    t.sp = base + c.local_slots;
    t.steps = steps_now(cx);
    cx->result = RunResult{fc->usable ? RunStatus::NeedPrecise : RunStatus::Reenter, Trap::None};
    return nullptr;
  }
  switch_frame(cx, fc, callee.instance, base);
  return cx->code;
}

// call_indirect: the table index is the top operand.
const FInstr* fast_call_indirect(FastCtx* cx, const FInstr* ip, u64* fp) {
  const Table& table = *cx->inst->table_ptrs[ip->d];
  const u64 index = fp[ip->a - 1];
  Trap trap = Trap::None;
  u32 callee_addr = 0;
  if (index >= table.elems.size()) {
    trap = Trap::UndefinedElement;
  } else if (const u64 ref = table.elems[static_cast<std::size_t>(index)]; ref == kNullRef) {
    trap = Trap::UninitializedElement;
  } else {
    callee_addr = static_cast<u32>(ref - 1);
    if (cx->store->funcs[callee_addr].type_id != cx->inst->type_ids[ip->c]) trap = Trap::IndirectCallTypeMismatch;
  }
  if (trap != Trap::None) {
    fast_trap(cx, ip, fp, trap);
    return nullptr;
  }
  return fast_call(cx, ip, fp, callee_addr, static_cast<u32>(ip->a) - 1, false);
}

// The function's results are in fp[0..). Continues in the caller.
const FInstr* fast_return(FastCtx* cx, const FInstr* ip, u64* fp) {
  Thread& t = *cx->t;
  const u32 top = base_of(cx, fp) + cx->cur->source->result_slots;
  cx->left -= ip->a;
  t.frames.pop_back();
  t.min_depth = std::min(t.min_depth, static_cast<u32>(t.frames.size()));
  if (t.frames.empty()) {
    t.sp = top;
    t.steps = steps_now(cx);
    cx->result = RunResult{RunStatus::Finished, Trap::None};
    return nullptr;
  }
  const Frame& fr = t.frames.back();
  FastCode* fc = code_of(cx, fr.func);
  const u32 entry = fc->usable ? fc->entry_of[fr.pc] : kNoEntry;
  if (entry == kNoEntry || cx->left <= 0) {
    t.sp = top;
    t.steps = steps_now(cx);
    cx->result = RunResult{entry == kNoEntry ? RunStatus::Reenter : RunStatus::NeedPrecise, Trap::None};
    return nullptr;
  }
  switch_frame(cx, fc, cx->store->funcs[fr.func].instance, fr.base);
  return cx->code + entry;
}

// Runs the source instructions of a Fallback on the reference engine, which
// works on the same thread, and continues after them if control is still in
// this frame.
const FInstr* fast_fallback(FastCtx* cx, const FInstr* ip, u64* fp) {
  Thread& t = *cx->t;
  const u32 pc = cx->cur->seg_start_of[index_of(cx, ip)];
  const u64 now = steps_now(cx);
  t.frames.back().pc = pc;
  t.sp = base_of(cx, fp) + cx->cur->source->heights[pc];
  t.steps = now;
  const std::size_t depth = t.frames.size();
  const u32 func = t.frames.back().func;

  const RunResult r = run_reference(*cx->store, t, now + ip->imm());
  cx->left -= static_cast<i64>(t.steps - now);
  if (r.status != RunStatus::Paused) {
    cx->result = r;  // finished, trapped or at a host call: the thread is as the reference engine left it
    return nullptr;
  }
  refresh_memory(cx);  // the instructions may have grown a memory
  if (t.frames.size() == depth && t.frames.back().func == func && cx->left > 0) {
    const u32 entry = cx->cur->entry_of[t.frames.back().pc];
    if (entry != kNoEntry) return cx->code + entry;
  }
  cx->result = RunResult{cx->left > 0 ? RunStatus::Reenter : RunStatus::NeedPrecise, Trap::None};
  return nullptr;
}

// ---- the three run loops ----

void run_switch(const FInstr* ip, u64* fp, FastCtx* cx, i64 left) {
  for (;;) {
    switch (static_cast<FOp>(ip->op)) {
#define FOP(Name) case FOp::Name:
#define DISPATCH() continue
#define LEAVE() return
#include "runtime/fast_ops.inc"
#undef FOP
#undef DISPATCH
#undef LEAVE
      case FOp::Count:
        return;
    }
  }
}

#if PEN_HAVE_GOTO
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
// With a null `ip`, returns the table of handler addresses instead of running.
const void* const* run_goto(const FInstr* ip, u64* fp, FastCtx* cx, i64 left) {
  static const void* const labels[] = {
#define PEN_Y(Name) &&L_##Name,
      PEN_FAST_ALL_OPS()
#undef PEN_Y
  };
  if (ip == nullptr) return labels;
#define FOP(Name) L_##Name:
#define DISPATCH() goto *reinterpret_cast<void*>(static_cast<std::uintptr_t>(ip->op))
#define LEAVE() return nullptr
  DISPATCH();
#include "runtime/fast_ops.inc"
#undef FOP
#undef DISPATCH
#undef LEAVE
  return nullptr;  // not reached: every handler dispatches or leaves
}
#pragma GCC diagnostic pop
#endif

#if PEN_HAVE_TAIL
using TailHandler = void (*)(const FInstr*, u64*, FastCtx*, i64);
#define FOP(Name) void tail_##Name(const FInstr* ip, u64* fp, FastCtx* cx, i64 left)
#define DISPATCH() \
  PEN_MUSTTAIL return reinterpret_cast<TailHandler>(static_cast<std::uintptr_t>(ip->op))(ip, fp, cx, left)
#define LEAVE() return
#include "runtime/fast_ops.inc"
#undef FOP
#undef DISPATCH
#undef LEAVE

const TailHandler kTailHandlers[] = {
#define PEN_Y(Name) &tail_##Name,
    PEN_FAST_ALL_OPS()
#undef PEN_Y
};
#endif

// What the `op` field holds for internal opcode `op` under `dispatch`: the
// opcode itself for the switch, the handler's address otherwise.
u64 bound_op(FOp op, Dispatch dispatch) {
  const std::size_t index = static_cast<std::size_t>(op);
#if PEN_HAVE_GOTO
  if (dispatch == Dispatch::Goto)
    return static_cast<u64>(reinterpret_cast<std::uintptr_t>(run_goto(nullptr, nullptr, nullptr, 0)[index]));
#endif
#if PEN_HAVE_TAIL
  if (dispatch == Dispatch::Tail) return static_cast<u64>(reinterpret_cast<std::uintptr_t>(kTailHandlers[index]));
#endif
  (void)dispatch;
  return static_cast<u64>(index);
}

// Replaces the opcodes of `fc` with handler addresses for threaded dispatch.
void bind(FastCode& fc, Dispatch dispatch) {
  if (fc.bound || dispatch == Dispatch::Switch) return;
  for (std::size_t i = 0; i < fc.code.size(); ++i)
    if (!fc.is_data[i]) fc.code[i].op = bound_op(static_cast<FOp>(fc.code[i].op), dispatch);
  fc.bound = true;
}

// Makes the Break instructions in `fc` match the breakpoints declared for
// its function: the head of every segment that contains one is replaced.
void apply_breakpoints(FastState& fs, FastCode& fc) {
  for (const auto& [index, original] : fc.patched) fc.code[index].op = original;
  fc.patched.clear();
  const auto it = fs.breakpoints.find(fc.source);
  if (it == fs.breakpoints.end() || !fc.usable) return;
  for (u32 pc : it->second) {
    if (pc >= fc.entry_of.size()) continue;
    // The segment containing pc starts at the nearest head at or before it.
    // (A breakpoint in dead code has a head before it too; harmless.)
    u32 head = pc;
    while (head > 0 && fc.entry_of[head] == kNoEntry) --head;
    const u32 index = fc.entry_of[head];
    if (index == kNoEntry) continue;
    const bool already = std::any_of(fc.patched.begin(), fc.patched.end(), [&](const auto& p) { return p.first == index; });
    if (already) continue;
    fc.patched.emplace_back(index, fc.code[index].op);
    fc.code[index].op = bound_op(FOp::Break, fs.options.dispatch);
  }
}

}  // namespace

bool dispatch_available(Dispatch d) {
  switch (d) {
    case Dispatch::Switch: return true;
    case Dispatch::Goto: return PEN_HAVE_GOTO != 0;
    case Dispatch::Tail: return PEN_HAVE_TAIL != 0;
  }
  return false;
}

const char* dispatch_name(Dispatch d) {
  switch (d) {
    case Dispatch::Switch: return "switch";
    case Dispatch::Goto: return "goto";
    case Dispatch::Tail: return "tail";
  }
  return "?";
}

// Computed goto first: on the one machine this was measured on (GCC, x86-64
// Windows) it ran CoreMark 6% and the SQLite workload 3% faster than tail
// calls (reports/ablation.json). The order is a default, not a claim about
// other compilers.
Dispatch best_dispatch() {
  if (dispatch_available(Dispatch::Goto)) return Dispatch::Goto;
  if (dispatch_available(Dispatch::Tail)) return Dispatch::Tail;
  return Dispatch::Switch;
}

bool use_fast_engine(Store& store, FastOptions options) {
  if (!dispatch_available(options.dispatch)) return false;
  store.fast = std::make_unique<FastState>();
  store.fast->options = options;
  return true;
}

bool select_engine(Store& store, std::string_view name) {
  if (name == "reference") {
    store.fast.reset();
    return true;
  }
  FastOptions options;
  constexpr std::string_view plain = "-plain";
  if (name.size() > plain.size() && name.substr(name.size() - plain.size()) == plain) {
    options.fusion = false;
    name.remove_suffix(plain.size());
  }
  if (name == "fast") options.dispatch = best_dispatch();
  else if (name == "fast-switch") options.dispatch = Dispatch::Switch;
  else if (name == "fast-goto") options.dispatch = Dispatch::Goto;
  else if (name == "fast-tail") options.dispatch = Dispatch::Tail;
  else return false;
  return use_fast_engine(store, options);
}

FastCode* fast_code_for(Store& store, u32 func_addr) {
  FastState& fs = *store.fast;
  if (fs.by_func.size() < store.funcs.size()) fs.by_func.resize(store.funcs.size(), nullptr);
  if (FastCode* fc = fs.by_func[func_addr]) return fc;
  const FuncInst& f = store.funcs[func_addr];
  std::unique_ptr<FastCode>& slot = fs.by_code[f.code];
  if (!slot) {
    u64 fallbacks = 0;
    slot = translate_fast(*f.instance->module, *f.code, fs.options, &fallbacks);
    ++fs.functions_translated;
    if (slot->usable) {
      bind(*slot, fs.options.dispatch);
      apply_breakpoints(fs, *slot);
      fs.slack = std::max<u64>(fs.slack, f.code->instrs.size() + 1);
      fs.source_instrs += f.code->instrs.size();
      fs.fast_instrs += slot->code.size();
      fs.fallback_instrs += fallbacks;
    } else {
      ++fs.functions_unusable;
    }
  }
  fs.by_func[func_addr] = slot.get();
  return slot.get();
}

void fast_set_breakpoints(Store& store, const Code* code, std::vector<u32> pcs) {
  FastState& fs = *store.fast;
  if (pcs.empty()) fs.breakpoints.erase(code);
  else fs.breakpoints[code] = std::move(pcs);
  const auto it = fs.by_code.find(code);
  if (it != fs.by_code.end() && it->second) apply_breakpoints(fs, *it->second);
}

bool fast_at_segment_head(Store& store, const Thread& thread) {
  if (!store.fast || thread.frames.empty()) return false;
  const Frame& fr = thread.frames.back();
  const FastCode* fc = fast_code_for(store, fr.func);
  return fc->usable && fr.pc < fc->entry_of.size() && fc->entry_of[fr.pc] != kNoEntry;
}

RunResult run_fast(Store& store, Thread& t, u64 step_limit, FastCode& fc, u32 entry) {
  FastCtx cx;
  cx.store = &store;
  cx.t = &t;
  cx.state = store.fast.get();
  cx.slots = t.slots.get();
  cx.limit = step_limit;
  const Frame& fr = t.frames.back();
  cx.cur = &fc;
  cx.code = fc.code.data();
  cx.fp = cx.slots + fr.base;
  set_instance(&cx, store.funcs[fr.func].instance);
  set_budget(&cx, t.steps);
  if (cx.left <= 0) return RunResult{RunStatus::NeedPrecise, Trap::None};

  const FInstr* ip = cx.code + entry;
  switch (cx.state->options.dispatch) {
    case Dispatch::Switch:
      run_switch(ip, cx.fp, &cx, cx.left);
      break;
    case Dispatch::Goto:
#if PEN_HAVE_GOTO
      run_goto(ip, cx.fp, &cx, cx.left);
#endif
      break;
    case Dispatch::Tail:
#if PEN_HAVE_TAIL
      reinterpret_cast<TailHandler>(static_cast<std::uintptr_t>(ip->op))(ip, cx.fp, &cx, cx.left);
#endif
      break;
  }
  return cx.result;
}

RunResult run_engine(Store& store, Thread& t, u64 step_limit) {
  FastState* fs = store.fast.get();
  if (!fs) return run_reference(store, t, step_limit);
  // With breakpoints declared, nothing may run on the reference engine
  // unseen: wherever this driver would use it for more than the caller asked
  // for, it returns Break instead and the caller steps, looking as it goes.
  const bool armed = !fs->breakpoints.empty();
  for (;;) {
    if (t.steps >= step_limit) return RunResult{RunStatus::Paused, Trap::None};
    const Frame& fr = t.frames.back();
    FastCode* fc = fast_code_for(store, fr.func);
    RunResult r;
    if (!fc->usable) {
      if (armed) return RunResult{RunStatus::Break, Trap::None};
      // This function runs on the reference engine, until it returns to (or
      // an exception unwinds to) its caller.
      t.yield_depth = static_cast<u32>(t.frames.size() - 1);
      r = run_reference(store, t, step_limit);
      t.yield_depth = 0;
      if (r.status == RunStatus::Yielded) continue;
      return r;
    }
    if (step_limit - t.steps <= fs->slack) {
      if (armed) return RunResult{RunStatus::Break, Trap::None};
      // Too close to the limit for an engine that only checks it now and
      // then: the reference engine stops on the exact step.
      return run_reference(store, t, step_limit);
    }
    const u32 entry = fc->entry_of[fr.pc];
    if (entry == kNoEntry) {
      if (armed) return RunResult{RunStatus::Break, Trap::None};
      // In the middle of a segment (a run was paused here earlier): single
      // steps on the reference engine reach the next segment head.
      r = run_reference(store, t, t.steps + 1);
      if (r.status == RunStatus::Paused) continue;
      return r;
    }
    r = run_fast(store, t, step_limit, *fc, entry);
    if (r.status == RunStatus::Reenter || r.status == RunStatus::NeedPrecise) continue;
    return r;  // including Break: the caller owns breakpoints
  }
}

}  // namespace pendulum
