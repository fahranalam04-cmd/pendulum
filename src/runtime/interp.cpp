// The reference engine: a plain switch over the pre-decoded instructions.
//
// It is written to be read against the specification, not to be fast. Three
// conventions hold throughout:
//   - an instruction checks everything that can trap before it changes any
//     state, so a trap leaves the thread exactly as it was before the
//     instruction (and `steps` does not count it);
//   - `break` out of the switch means "completed, go to the next
//     instruction"; control instructions account for themselves and
//     `continue`;
//   - no wasm call uses the host stack: calls push a Frame.
#include <algorithm>
#include <bit>
#include <cmath>

#include "runtime/numeric.h"
#include "runtime/planted.h"
#include "runtime/simd.h"
#include "runtime/slot_conv.h"
#include "runtime/thread.h"

namespace pendulum {

namespace planted {
#if defined(PENDULUM_PLANTED_BUGS)
bool min_ignores_zero_sign = false;
bool load16_s_zero_extends = false;
bool br_table_wrong_default = false;
bool fast_branch_signedness = false;
bool fast_fused_branch_steps = false;
bool dirty_page_not_tracked = false;
bool host_writes_not_logged = false;
bool thinning_drops_pages = false;
bool catch_all_receives_values = false;
bool deterministic_dir_metadata_passthrough = false;
Observability observed;
bool enable(const char* name) {
  const std::string_view n(name);
  if (n == "min-zero-sign") return min_ignores_zero_sign = true;
  if (n == "load16-s-zero-extends") return load16_s_zero_extends = true;
  if (n == "br-table-default") return br_table_wrong_default = true;
  if (n == "fast-branch-signedness") return fast_branch_signedness = true;
  if (n == "fast-fused-branch-steps") return fast_fused_branch_steps = true;
  if (n == "dirty-page-not-tracked") return dirty_page_not_tracked = true;
  if (n == "host-writes-not-logged") return host_writes_not_logged = true;
  if (n == "thinning-drops-pages") return thinning_drops_pages = true;
  if (n == "catch-all-receives-values") return catch_all_receives_values = true;
  if (n == "deterministic-dir-metadata-passthrough") return deterministic_dir_metadata_passthrough = true;
  return false;
}
#else
bool enable(const char*) { return false; }
#endif
}  // namespace planted

namespace {

inline V128 v128_at(const u64* p) {
  V128 v;
  std::memcpy(v.bytes, p, 16);
  return v;
}
inline void set_v128(u64* p, const V128& v) { std::memcpy(p, v.bytes, 16); }

template <class F>
inline F min_op(F a, F b) {
#if defined(PENDULUM_PLANTED_BUGS)
  ++planted::observed.min_executed;
  if (a == b && std::signbit(a) != std::signbit(b)) ++planted::observed.min_zeros_of_opposite_sign;
#endif
  if (planted::min_ignores_zero_sign && a == b) return a;
  return num::fmin(a, b);
}

// Converts the first `n` lanes of type From; the remaining bytes are zero.
template <class From, class To, class Fn>
inline V128 convert_lanes(const V128& a, unsigned n, Fn fn) {
  V128 r;
  for (unsigned i = 0; i < n; ++i) simd::set_lane<To>(r, i, static_cast<To>(fn(simd::lane<From>(a, i))));
  return r;
}

// Where an exception will be caught.
struct HandlerMatch {
  bool found = false;
  std::size_t frame = 0;            // index of the frame whose try_table catches it
  const BranchTarget* target = nullptr;
  bool with_ref = false;            // the clause also wants the exception reference
  bool with_values = false;         // the clause names a tag and receives the exception's values
};

// Searches the frame stack, innermost first, for a clause that catches an
// exception with tag `tag_addr` raised at instruction `pc` of the top frame.
// A caller is "at" the call instruction, one before its saved return address.
// Read-only: nothing is unwound until a handler is known to exist.
HandlerMatch find_handler(const Thread& t, const FuncInst* funcs, u32 pc, u32 tag_addr) {
  HandlerMatch m;
  for (std::size_t fi = t.frames.size(); fi-- > 0;) {
    const Frame& f = t.frames[fi];
    const FuncInst& fn = funcs[f.func];
    const Code& c = *fn.code;
    const u32 at = fi + 1 == t.frames.size() ? pc : f.pc - 1;
    for (std::size_t h = c.handlers.size(); h-- > 0;) {
      const Handler& hd = c.handlers[h];
      if (at <= hd.begin || at >= hd.end) continue;
      for (u32 k = 0; k < hd.num_catches; ++k) {
        const CatchEntry& ce = c.catches[hd.first_catch + k];
        if ((ce.kind & 2) || fn.instance->tags[ce.tag] == tag_addr) {
          m.found = true;
          m.frame = fi;
          m.target = &c.branches[ce.branch];
          m.with_ref = ce.kind & 1;
          m.with_values = !(ce.kind & 2);  // catch_all and catch_all_ref receive no values
          return m;
        }
      }
    }
  }
  return m;
}

}  // namespace

Trap enter_function(Store& store, Thread& t, u32 func_addr) {
  const Code& c = *store.funcs[func_addr].code;
  const u32 base = t.sp - c.param_slots;
  if (t.frames.size() >= t.max_frames) return Trap::StackExhausted;
  if (static_cast<u64>(base) + c.max_slots > t.slot_cap) return Trap::StackExhausted;
  u64* slots = t.slots.get();
  std::fill(slots + t.sp, slots + base + c.local_slots, u64{0});  // locals start as zero / null
  t.frames.push_back(Frame{func_addr, 0, base});
  t.sp = base + c.local_slots;
  return Trap::None;
}

RunResult run_reference(Store& store, Thread& t, u64 step_limit) {
  u64* const slots = t.slots.get();
  const FuncInst* const funcs = store.funcs.data();

  // The current frame, cached in locals and written back on every exit.
  Frame* fr = nullptr;
  const Code* code = nullptr;
  const Instr* instrs = nullptr;
  Instance* inst = nullptr;
  u64* fp = nullptr;
  u64* sp = slots + t.sp;
  u32 pc = 0;
  u64 steps = t.steps;

  auto load_frame = [&]() {
    fr = &t.frames.back();
    const FuncInst& f = funcs[fr->func];
    code = f.code;
    instrs = code->instrs.data();
    inst = f.instance;
    fp = slots + fr->base;
    pc = fr->pc;
  };
  load_frame();

  u32 callee_addr = 0;
  const BranchTarget* branch = nullptr;
  BranchTarget inline_branch;
  // The exception being thrown: its tag, its values, and its reference if it
  // already exists as an object (throw_ref).
  u32 exn_tag = 0;
  const u64* exn_payload = nullptr;
  u32 exn_slots = 0;
  u64 exn_ref = kNullRef;

#define SAVE() (fr->pc = pc, t.sp = static_cast<u32>(sp - slots), t.steps = steps)
#define TRAP(kind)                             \
  do {                                         \
    SAVE();                                    \
    return RunResult{RunStatus::Trapped, kind}; \
  } while (0)

// R r = expr(a, b) for operands of type T.
#define BIN(OP, T, R, expr)                           \
  case Op::OP: {                                      \
    const T b = from_slot<T>(sp[-1]);                 \
    const T a = from_slot<T>(sp[-2]);                 \
    sp[-2] = to_slot<R>(static_cast<R>(expr));        \
    --sp;                                             \
    break;                                            \
  }
#define UN(OP, T, R, expr)                            \
  case Op::OP: {                                      \
    const T a = from_slot<T>(sp[-1]);                 \
    sp[-1] = to_slot<R>(static_cast<R>(expr));        \
    break;                                            \
  }
// Integer division family: fn returns a Trap.
#define DIV(OP, U, fn)                                \
  case Op::OP: {                                      \
    const U b = from_slot<U>(sp[-1]);                 \
    const U a = from_slot<U>(sp[-2]);                 \
    U r;                                              \
    if (const Trap tr = fn(a, b, r); tr != Trap::None) TRAP(tr); \
    sp[-2] = to_slot<U>(r);                           \
    --sp;                                             \
    break;                                            \
  }
// Trapping float-to-integer truncation.
#define TRUNC(OP, F, I)                               \
  case Op::OP: {                                      \
    I r;                                              \
    if (const Trap tr = num::trunc<I, F>(from_slot<F>(sp[-1]), r); tr != Trap::None) TRAP(tr); \
    sp[-1] = to_slot<I>(r);                           \
    break;                                            \
  }

// Effective address of a memory access of `size` bytes; traps if any byte is
// outside the memory. The address operand is a zero-extended i32 or an i64,
// so one 64-bit addition with an overflow check covers both.
#define EFFECTIVE_ADDRESS(mem, addr_slot, size)                         \
  Memory& mem = *inst->memory_ptrs[ins.a];                              \
  const u64 ea_base = (addr_slot);                                      \
  const u64 ea = ea_base + ins.b;                                       \
  if (ea < ea_base || !mem.in_bounds(ea, (size))) TRAP(Trap::MemoryOutOfBounds)

// Load a value of memory type MT and extend it to slot type R.
#define LOAD(OP, MT, R)                                \
  case Op::OP: {                                       \
    EFFECTIVE_ADDRESS(mem, sp[-1], sizeof(MT));        \
    MT v;                                              \
    std::memcpy(&v, mem.read_ptr(ea), sizeof(MT));     \
    sp[-1] = to_slot<R>(static_cast<R>(v));            \
    break;                                             \
  }
#define STORE(OP, MT)                                           \
  case Op::OP: {                                                \
    EFFECTIVE_ADDRESS(mem, sp[-2], sizeof(MT));                 \
    const MT v = static_cast<MT>(sp[-1]);                       \
    std::memcpy(mem.write_ptr(ea, sizeof(MT)), &v, sizeof(MT)); \
    sp -= 2;                                                    \
    break;                                                      \
  }

// v128 helpers. A v128 occupies two slots, low half first.
#define VBIN(OP, expr) /* expr uses va, vb */  \
  case Op::OP: {                               \
    const V128 vb = v128_at(sp - 2);           \
    const V128 va = v128_at(sp - 4);           \
    set_v128(sp - 4, (expr));                  \
    sp -= 2;                                   \
    break;                                     \
  }
#define VUN(OP, expr) /* expr uses va */       \
  case Op::OP: {                               \
    const V128 va = v128_at(sp - 2);           \
    set_v128(sp - 2, (expr));                  \
    break;                                     \
  }
#define VZIP(OP, T, expr) /* expr uses lanes a, b of type T */ \
  VBIN(OP, simd::zip<T>(va, vb, [](T a, T b) { return (expr); }))
#define VMAP(OP, T, expr) /* expr uses lane a of type T */ \
  VUN(OP, simd::map<T>(va, [](T a) { return (expr); }))
#define VCMP(OP, T, expr) \
  VBIN(OP, simd::compare<T>(va, vb, [](T a, T b) { return (expr); }))
#define VTEST(OP, expr) /* v128 -> i32; expr uses va */ \
  case Op::OP: {                                        \
    const V128 va = v128_at(sp - 2);                    \
    sp[-2] = static_cast<u32>(expr);                    \
    --sp;                                               \
    break;                                              \
  }
#define VSHIFT(OP, expr) /* v128, i32 -> v128; expr uses va, count */ \
  case Op::OP: {                                                      \
    const u32 count = static_cast<u32>(sp[-1]);                       \
    const V128 va = v128_at(sp - 3);                                  \
    set_v128(sp - 3, (expr));                                         \
    --sp;                                                             \
    break;                                                            \
  }
#define VSPLAT(OP, T)                                   \
  case Op::OP: {                                        \
    const V128 r = simd::splat<T>(from_slot<T>(sp[-1])); \
    set_v128(sp - 1, r);                                \
    ++sp;                                               \
    break;                                              \
  }
#define VEXTRACT(OP, T, R)                                               \
  case Op::OP: {                                                         \
    const V128 va = v128_at(sp - 2);                                     \
    sp[-2] = to_slot<R>(static_cast<R>(simd::lane<T>(va, ins.x)));       \
    --sp;                                                                \
    break;                                                               \
  }
#define VREPLACE(OP, T)                                 \
  case Op::OP: {                                        \
    V128 va = v128_at(sp - 3);                          \
    simd::set_lane<T>(va, ins.x, from_slot<T>(sp[-1])); \
    set_v128(sp - 3, va);                               \
    --sp;                                               \
    break;                                              \
  }
// Load `nbytes` bytes and build a v128 from them with `expr` (uses raw).
#define VLOAD(OP, nbytes, expr)                            case Op::OP: {                                             EFFECTIVE_ADDRESS(mem, sp[-1], (nbytes));                V128 raw;                                                std::memcpy(raw.bytes, mem.read_ptr(ea), (nbytes));      set_v128(sp - 1, (expr));                                ++sp;                                                    break;                                                 }
#define VLOAD_LANE(OP, T)                               \
  case Op::OP: {                                        \
    EFFECTIVE_ADDRESS(mem, sp[-3], sizeof(T));          \
    T v;                                                \
    std::memcpy(&v, mem.read_ptr(ea), sizeof(T));       \
    V128 va = v128_at(sp - 2);                          \
    simd::set_lane<T>(va, ins.x, v);                    \
    set_v128(sp - 3, va);                               \
    --sp;                                               \
    break;                                              \
  }
#define VSTORE_LANE(OP, T)                                     \
  case Op::OP: {                                               \
    EFFECTIVE_ADDRESS(mem, sp[-3], sizeof(T));                 \
    const T v = simd::lane<T>(v128_at(sp - 2), ins.x);         \
    std::memcpy(mem.write_ptr(ea, sizeof(T)), &v, sizeof(T));  \
    sp -= 3;                                                   \
    break;                                                     \
  }

  for (;;) {
    if (steps >= step_limit) {
      SAVE();
      return RunResult{RunStatus::Paused, Trap::None};
    }
    const Instr& ins = instrs[pc];
    switch (ins.opcode()) {
      // ------------------------------------------------------------ control
      case Op::Unreachable: TRAP(Trap::Unreachable);
      case Op::Nop:
      case Op::Block:
      case Op::Loop:
      case Op::TryTable:
      case Op::End:
        break;
      case Op::Throw:
        exn_tag = inst->tags[ins.a];
        exn_slots = store.tags[exn_tag].param_slots;
        exn_payload = sp - exn_slots;
        exn_ref = kNullRef;
        goto do_throw;
      case Op::ThrowRef: {
        exn_ref = sp[-1];
        if (exn_ref == kNullRef) TRAP(Trap::NullReference);
        // Validation makes this an exception reference, which always names
        // an object the store holds. Only a planted bug (catch_all pushing
        // values) puts something else here; refuse it rather than read
        // outside the store.
        if (exn_ref - 1 >= store.exns.size()) TRAP(Trap::NullReference);
        const ExnObject& e = store.exns[static_cast<std::size_t>(exn_ref - 1)];
        exn_tag = e.tag;
        exn_slots = static_cast<u32>(e.payload.size());
        exn_payload = e.payload.data();
        goto do_throw;
      }
      case Op::If:
        if (static_cast<u32>(*--sp) == 0) {
          pc = ins.a;
          ++steps;
          continue;
        }
        break;
      case Op::Else:
        pc = ins.a;
        ++steps;
        continue;
      case Op::Br:
        inline_branch = BranchTarget{ins.a, static_cast<u32>(ins.b), static_cast<u32>(ins.b >> 32)};
        branch = &inline_branch;
        goto do_branch;
      case Op::BrIf:
        if (static_cast<u32>(*--sp) != 0) {
          inline_branch = BranchTarget{ins.a, static_cast<u32>(ins.b), static_cast<u32>(ins.b >> 32)};
          branch = &inline_branch;
          goto do_branch;
        }
        break;
      case Op::BrTable: {
        const u32 index = static_cast<u32>(*--sp);
        const u32 count = static_cast<u32>(ins.b);  // labels plus the default
        u32 chosen = index < count - 1 ? index : count - 1;
#if defined(PENDULUM_PLANTED_BUGS)
        ++planted::observed.br_table_executed;
        if (index >= count - 1 && count >= 2) ++planted::observed.br_table_index_out_of_range;
#endif
        if (planted::br_table_wrong_default && index >= count - 1 && count >= 2) chosen = count - 2;
        branch = &code->branches[ins.a + chosen];
        goto do_branch;
      }
      case Op::Return:
      case Op::FuncEnd:
        goto do_return;
      case Op::Call:
        callee_addr = inst->funcs[ins.a];
        goto do_call;
      case Op::ReturnCall:
        callee_addr = inst->funcs[ins.a];
        goto do_tail_call;
      case Op::CallIndirect:
      case Op::ReturnCallIndirect: {
        const Table& table = *inst->table_ptrs[static_cast<std::size_t>(ins.b)];
        const u64 index = sp[-1];
        if (index >= table.elems.size()) TRAP(Trap::UndefinedElement);
        const u64 ref = table.elems[static_cast<std::size_t>(index)];
        if (ref == kNullRef) TRAP(Trap::UninitializedElement);
        callee_addr = static_cast<u32>(ref - 1);
        if (funcs[callee_addr].type_id != inst->type_ids[ins.a]) TRAP(Trap::IndirectCallTypeMismatch);
        --sp;
        if (ins.opcode() == Op::CallIndirect) goto do_call;
        goto do_tail_call;
      }

      // --------------------------------------------------------- parametric
      case Op::Drop: sp -= ins.a; break;
      case Op::Select:
      case Op::SelectT: {
        const bool first = static_cast<u32>(sp[-1]) != 0;
        if (ins.a == 1) {
          if (!first) sp[-3] = sp[-2];
          sp -= 2;
        } else {
          if (!first) {
            sp[-5] = sp[-3];
            sp[-4] = sp[-2];
          }
          sp -= 3;
        }
        break;
      }

      // ---------------------------------------------------------- variables
      case Op::LocalGet:
        sp[0] = fp[ins.a];
        if (ins.b == 2) sp[1] = fp[ins.a + 1];
        sp += ins.b;
        break;
      case Op::LocalSet:
        sp -= ins.b;
        fp[ins.a] = sp[0];
        if (ins.b == 2) fp[ins.a + 1] = sp[1];
        break;
      case Op::LocalTee:
        fp[ins.a] = sp[-static_cast<std::ptrdiff_t>(ins.b)];
        if (ins.b == 2) fp[ins.a + 1] = sp[-1];
        break;
      case Op::GlobalGet: {
        const Global& g = *inst->global_ptrs[ins.a];
        *sp++ = g.lo;
        if (ins.b == 2) *sp++ = g.hi;
        break;
      }
      case Op::GlobalSet: {
        Global& g = *inst->global_ptrs[ins.a];
        if (ins.b == 2) g.hi = *--sp;
        g.lo = *--sp;
        break;
      }

      // ------------------------------------------------------------- tables
      case Op::TableGet: {
        const Table& table = *inst->table_ptrs[ins.a];
        const u64 index = sp[-1];
        if (index >= table.elems.size()) TRAP(Trap::TableOutOfBounds);
        sp[-1] = table.elems[static_cast<std::size_t>(index)];
        break;
      }
      case Op::TableSet: {
        Table& table = *inst->table_ptrs[ins.a];
        const u64 index = sp[-2];
        if (index >= table.elems.size()) TRAP(Trap::TableOutOfBounds);
        table.elems[static_cast<std::size_t>(index)] = sp[-1];
        sp -= 2;
        break;
      }
      case Op::TableSize:
        *sp++ = inst->table_ptrs[ins.a]->elems.size();
        break;
      case Op::TableGrow: {  // [ref, n] -> [old size or -1]
        Table& table = *inst->table_ptrs[ins.a];
        const u64 n = sp[-1];
        const u64 ref = sp[-2];
        const u64 old = table.elems.size();
        sp[-2] = store.grow_table(table, n, ref) ? old : table.type.limits.is64 ? ~u64{0} : u64{0xFFFF'FFFF};
        --sp;
        break;
      }
      case Op::TableFill: {  // [i, ref, n]
        Table& table = *inst->table_ptrs[ins.a];
        const u64 n = sp[-1], ref = sp[-2], i = sp[-3];
        const u64 size = table.elems.size();
        if (n > size || i > size - n) TRAP(Trap::TableOutOfBounds);
        std::fill_n(table.elems.begin() + static_cast<std::ptrdiff_t>(i), n, ref);
        sp -= 3;
        break;
      }
      case Op::TableCopy: {  // [d, s, n]
        Table& dst = *inst->table_ptrs[ins.a];
        const Table& src = *inst->table_ptrs[static_cast<std::size_t>(ins.b)];
        const u64 n = sp[-1], s = sp[-2], d = sp[-3];
        if (n > src.elems.size() || s > src.elems.size() - n) TRAP(Trap::TableOutOfBounds);
        if (n > dst.elems.size() || d > dst.elems.size() - n) TRAP(Trap::TableOutOfBounds);
        if (n) std::memmove(dst.elems.data() + d, src.elems.data() + s, static_cast<std::size_t>(n) * sizeof(u64));
        sp -= 3;
        break;
      }
      case Op::TableInit: {  // [d, s, n]
        Table& table = *inst->table_ptrs[static_cast<std::size_t>(ins.b)];
        const ElemInst& seg = inst->elems[ins.a];
        const u64 n = static_cast<u32>(sp[-1]), s = static_cast<u32>(sp[-2]), d = sp[-3];
        if (s + n > seg.refs.size()) TRAP(Trap::TableOutOfBounds);
        if (n > table.elems.size() || d > table.elems.size() - n) TRAP(Trap::TableOutOfBounds);
        if (n) std::memcpy(table.elems.data() + d, seg.refs.data() + s, static_cast<std::size_t>(n) * sizeof(u64));
        sp -= 3;
        break;
      }
      case Op::ElemDrop:
        inst->elems[ins.a].refs = {};
        break;

      // ------------------------------------------------------------- memory
      LOAD(I32Load, u32, u32)
      LOAD(I64Load, u64, u64)
      LOAD(F32Load, u32, u32)
      LOAD(F64Load, u64, u64)
      LOAD(I32Load8S, i8, i32)
      LOAD(I32Load8U, u8, u32)
      LOAD(I32Load16U, u16, u32)
      LOAD(I64Load8S, i8, i64)
      LOAD(I64Load8U, u8, u64)
      LOAD(I64Load16S, i16, i64)
      LOAD(I64Load16U, u16, u64)
      LOAD(I64Load32S, i32, i64)
      LOAD(I64Load32U, u32, u64)
      case Op::I32Load16S: {
        EFFECTIVE_ADDRESS(mem, sp[-1], 2);
        i16 v;
        std::memcpy(&v, mem.read_ptr(ea), 2);
#if defined(PENDULUM_PLANTED_BUGS)
        ++planted::observed.load16_s_executed;
        if (v < 0) ++planted::observed.load16_s_top_bit_set;
#endif
        sp[-1] = planted::load16_s_zero_extends ? to_slot<u32>(static_cast<u16>(v))
                                                : to_slot<i32>(static_cast<i32>(v));
        break;
      }
      STORE(I32Store, u32)
      STORE(I64Store, u64)
      STORE(F32Store, u32)
      STORE(F64Store, u64)
      STORE(I32Store8, u8)
      STORE(I32Store16, u16)
      STORE(I64Store8, u8)
      STORE(I64Store16, u16)
      STORE(I64Store32, u32)
      case Op::MemorySize:
        *sp++ = inst->memory_ptrs[ins.a]->pages();
        break;
      case Op::MemoryGrow: {
        Memory& mem = *inst->memory_ptrs[ins.a];
        const u64 old = mem.grow(sp[-1]);
        sp[-1] = old != Memory::kGrowFailed ? old : mem.is64() ? ~u64{0} : u64{0xFFFF'FFFF};
        break;
      }
      case Op::MemoryFill: {  // [d, value, n]
        Memory& mem = *inst->memory_ptrs[ins.a];
        const u64 n = sp[-1], d = sp[-3];
        if (!mem.in_bounds(d, n)) TRAP(Trap::MemoryOutOfBounds);
        std::memset(mem.write_ptr(d, n), static_cast<u8>(sp[-2]), static_cast<std::size_t>(n));
        sp -= 3;
        break;
      }
      case Op::MemoryCopy: {  // [d, s, n]
        Memory& dst = *inst->memory_ptrs[ins.a];
        const Memory& src = *inst->memory_ptrs[static_cast<std::size_t>(ins.b)];
        const u64 n = sp[-1], s = sp[-2], d = sp[-3];
        if (!src.in_bounds(s, n) || !dst.in_bounds(d, n)) TRAP(Trap::MemoryOutOfBounds);
        std::memmove(dst.write_ptr(d, n), src.read_ptr(s), static_cast<std::size_t>(n));
        sp -= 3;
        break;
      }
      case Op::MemoryInit: {  // [d, s, n]
        Memory& mem = *inst->memory_ptrs[static_cast<std::size_t>(ins.b)];
        const DataInst& seg = inst->datas[ins.a];
        const u64 n = static_cast<u32>(sp[-1]), s = static_cast<u32>(sp[-2]), d = sp[-3];
        if (s + n > seg.size || !mem.in_bounds(d, n)) TRAP(Trap::MemoryOutOfBounds);
        if (n) std::memcpy(mem.write_ptr(d, n), seg.bytes + s, static_cast<std::size_t>(n));
        sp -= 3;
        break;
      }
      case Op::DataDrop:
        inst->datas[ins.a].size = 0;
        break;

      // ---------------------------------------------------------- constants
      case Op::I32Const:
      case Op::I64Const:
      case Op::F32Const:
      case Op::F64Const:
        *sp++ = ins.b;
        break;

      // --------------------------------------------------------- references
      case Op::RefNull: *sp++ = kNullRef; break;
      case Op::RefIsNull: sp[-1] = sp[-1] == kNullRef ? 1 : 0; break;
      case Op::RefFunc: *sp++ = static_cast<u64>(inst->funcs[ins.a]) + 1; break;

      // -------------------------------------------------------- comparisons
      UN(I32Eqz, u32, u32, a == 0)
      BIN(I32Eq, u32, u32, a == b)
      BIN(I32Ne, u32, u32, a != b)
      BIN(I32LtS, i32, u32, a < b)
      BIN(I32LtU, u32, u32, a < b)
      BIN(I32GtS, i32, u32, a > b)
      BIN(I32GtU, u32, u32, a > b)
      BIN(I32LeS, i32, u32, a <= b)
      BIN(I32LeU, u32, u32, a <= b)
      BIN(I32GeS, i32, u32, a >= b)
      BIN(I32GeU, u32, u32, a >= b)
      UN(I64Eqz, u64, u32, a == 0)
      BIN(I64Eq, u64, u32, a == b)
      BIN(I64Ne, u64, u32, a != b)
      BIN(I64LtS, i64, u32, a < b)
      BIN(I64LtU, u64, u32, a < b)
      BIN(I64GtS, i64, u32, a > b)
      BIN(I64GtU, u64, u32, a > b)
      BIN(I64LeS, i64, u32, a <= b)
      BIN(I64LeU, u64, u32, a <= b)
      BIN(I64GeS, i64, u32, a >= b)
      BIN(I64GeU, u64, u32, a >= b)
      BIN(F32Eq, f32, u32, a == b)
      BIN(F32Ne, f32, u32, a != b)
      BIN(F32Lt, f32, u32, a < b)
      BIN(F32Gt, f32, u32, a > b)
      BIN(F32Le, f32, u32, a <= b)
      BIN(F32Ge, f32, u32, a >= b)
      BIN(F64Eq, f64, u32, a == b)
      BIN(F64Ne, f64, u32, a != b)
      BIN(F64Lt, f64, u32, a < b)
      BIN(F64Gt, f64, u32, a > b)
      BIN(F64Le, f64, u32, a <= b)
      BIN(F64Ge, f64, u32, a >= b)

      // -------------------------------------------------- integer arithmetic
      UN(I32Clz, u32, u32, std::countl_zero(a))
      UN(I32Ctz, u32, u32, std::countr_zero(a))
      UN(I32Popcnt, u32, u32, std::popcount(a))
      BIN(I32Add, u32, u32, a + b)
      BIN(I32Sub, u32, u32, a - b)
      BIN(I32Mul, u32, u32, a * b)
      DIV(I32DivS, u32, num::div_s<i32>)
      DIV(I32DivU, u32, num::div_u<u32>)
      DIV(I32RemS, u32, num::rem_s<i32>)
      DIV(I32RemU, u32, num::rem_u<u32>)
      BIN(I32And, u32, u32, a & b)
      BIN(I32Or, u32, u32, a | b)
      BIN(I32Xor, u32, u32, a ^ b)
      BIN(I32Shl, u32, u32, num::shl(a, b))
      BIN(I32ShrS, u32, u32, num::shr_s(a, b))
      BIN(I32ShrU, u32, u32, num::shr_u(a, b))
      BIN(I32Rotl, u32, u32, std::rotl(a, static_cast<int>(b & 31)))
      BIN(I32Rotr, u32, u32, std::rotr(a, static_cast<int>(b & 31)))
      UN(I64Clz, u64, u64, std::countl_zero(a))
      UN(I64Ctz, u64, u64, std::countr_zero(a))
      UN(I64Popcnt, u64, u64, std::popcount(a))
      BIN(I64Add, u64, u64, a + b)
      BIN(I64Sub, u64, u64, a - b)
      BIN(I64Mul, u64, u64, a * b)
      DIV(I64DivS, u64, num::div_s<i64>)
      DIV(I64DivU, u64, num::div_u<u64>)
      DIV(I64RemS, u64, num::rem_s<i64>)
      DIV(I64RemU, u64, num::rem_u<u64>)
      BIN(I64And, u64, u64, a & b)
      BIN(I64Or, u64, u64, a | b)
      BIN(I64Xor, u64, u64, a ^ b)
      BIN(I64Shl, u64, u64, num::shl(a, b))
      BIN(I64ShrS, u64, u64, num::shr_s(a, b))
      BIN(I64ShrU, u64, u64, num::shr_u(a, b))
      BIN(I64Rotl, u64, u64, std::rotl(a, static_cast<int>(b & 63)))
      BIN(I64Rotr, u64, u64, std::rotr(a, static_cast<int>(b & 63)))

      // ---------------------------------------------------- float arithmetic
      // abs, neg and copysign are defined on the bit pattern.
      UN(F32Abs, u32, u32, a & 0x7FFF'FFFFu)
      UN(F32Neg, u32, u32, a ^ 0x8000'0000u)
      UN(F32Ceil, f32, f32, num::fceil(a))
      UN(F32Floor, f32, f32, num::ffloor(a))
      UN(F32Trunc, f32, f32, num::ftrunc(a))
      UN(F32Nearest, f32, f32, num::fnearest(a))
      UN(F32Sqrt, f32, f32, num::fsqrt(a))
      BIN(F32Add, f32, f32, num::fadd(a, b))
      BIN(F32Sub, f32, f32, num::fsub(a, b))
      BIN(F32Mul, f32, f32, num::fmul(a, b))
      BIN(F32Div, f32, f32, num::fdiv(a, b))
      BIN(F32Min, f32, f32, min_op(a, b))
      BIN(F32Max, f32, f32, num::fmax(a, b))
      BIN(F32Copysign, u32, u32, (a & 0x7FFF'FFFFu) | (b & 0x8000'0000u))
      UN(F64Abs, u64, u64, a & 0x7FFF'FFFF'FFFF'FFFFull)
      UN(F64Neg, u64, u64, a ^ 0x8000'0000'0000'0000ull)
      UN(F64Ceil, f64, f64, num::fceil(a))
      UN(F64Floor, f64, f64, num::ffloor(a))
      UN(F64Trunc, f64, f64, num::ftrunc(a))
      UN(F64Nearest, f64, f64, num::fnearest(a))
      UN(F64Sqrt, f64, f64, num::fsqrt(a))
      BIN(F64Add, f64, f64, num::fadd(a, b))
      BIN(F64Sub, f64, f64, num::fsub(a, b))
      BIN(F64Mul, f64, f64, num::fmul(a, b))
      BIN(F64Div, f64, f64, num::fdiv(a, b))
      BIN(F64Min, f64, f64, min_op(a, b))
      BIN(F64Max, f64, f64, num::fmax(a, b))
      BIN(F64Copysign, u64, u64, (a & 0x7FFF'FFFF'FFFF'FFFFull) | (b & 0x8000'0000'0000'0000ull))

      // --------------------------------------------------------- conversions
      UN(I32WrapI64, u64, u32, a)
      TRUNC(I32TruncF32S, f32, i32)
      TRUNC(I32TruncF32U, f32, u32)
      TRUNC(I32TruncF64S, f64, i32)
      TRUNC(I32TruncF64U, f64, u32)
      UN(I64ExtendI32S, i32, i64, a)
      UN(I64ExtendI32U, u32, u64, a)
      TRUNC(I64TruncF32S, f32, i64)
      TRUNC(I64TruncF32U, f32, u64)
      TRUNC(I64TruncF64S, f64, i64)
      TRUNC(I64TruncF64U, f64, u64)
      UN(F32ConvertI32S, i32, f32, a)
      UN(F32ConvertI32U, u32, f32, a)
      UN(F32ConvertI64S, i64, f32, a)
      UN(F32ConvertI64U, u64, f32, a)
      UN(F32DemoteF64, f64, f32, num::demote(a))
      UN(F64ConvertI32S, i32, f64, a)
      UN(F64ConvertI32U, u32, f64, a)
      UN(F64ConvertI64S, i64, f64, a)
      UN(F64ConvertI64U, u64, f64, a)
      UN(F64PromoteF32, f32, f64, num::promote(a))
      // Reinterpretation changes the type, not the bits; slots hold bits.
      case Op::I32ReinterpretF32:
      case Op::I64ReinterpretF64:
      case Op::F32ReinterpretI32:
      case Op::F64ReinterpretI64:
        break;
      UN(I32Extend8S, u32, i32, static_cast<i8>(a))
      UN(I32Extend16S, u32, i32, static_cast<i16>(a))
      UN(I64Extend8S, u64, i64, static_cast<i8>(a))
      UN(I64Extend16S, u64, i64, static_cast<i16>(a))
      UN(I64Extend32S, u64, i64, static_cast<i32>(a))
      UN(I32TruncSatF32S, f32, i32, (num::trunc_sat<i32, f32>(a)))
      UN(I32TruncSatF32U, f32, u32, (num::trunc_sat<u32, f32>(a)))
      UN(I32TruncSatF64S, f64, i32, (num::trunc_sat<i32, f64>(a)))
      UN(I32TruncSatF64U, f64, u32, (num::trunc_sat<u32, f64>(a)))
      UN(I64TruncSatF32S, f32, i64, (num::trunc_sat<i64, f32>(a)))
      UN(I64TruncSatF32U, f32, u64, (num::trunc_sat<u64, f32>(a)))
      UN(I64TruncSatF64S, f64, i64, (num::trunc_sat<i64, f64>(a)))
      UN(I64TruncSatF64U, f64, u64, (num::trunc_sat<u64, f64>(a)))

      // ================================================================ SIMD
      // ---- loads, stores, constants ----
      VLOAD(V128Load, 16, raw)
      VLOAD(V128Load8x8S, 8, (simd::extend<i8, i16>(raw, false)))
      VLOAD(V128Load8x8U, 8, (simd::extend<u8, u16>(raw, false)))
      VLOAD(V128Load16x4S, 8, (simd::extend<i16, i32>(raw, false)))
      VLOAD(V128Load16x4U, 8, (simd::extend<u16, u32>(raw, false)))
      VLOAD(V128Load32x2S, 8, (simd::extend<i32, i64>(raw, false)))
      VLOAD(V128Load32x2U, 8, (simd::extend<u32, u64>(raw, false)))
      VLOAD(V128Load8Splat, 1, simd::splat<u8>(simd::lane<u8>(raw, 0)))
      VLOAD(V128Load16Splat, 2, simd::splat<u16>(simd::lane<u16>(raw, 0)))
      VLOAD(V128Load32Splat, 4, simd::splat<u32>(simd::lane<u32>(raw, 0)))
      VLOAD(V128Load64Splat, 8, simd::splat<u64>(simd::lane<u64>(raw, 0)))
      VLOAD(V128Load32Zero, 4, raw)  // raw is zero-initialised beyond the loaded bytes
      VLOAD(V128Load64Zero, 8, raw)
      case Op::V128Store: {
        EFFECTIVE_ADDRESS(mem, sp[-3], 16);
        std::memcpy(mem.write_ptr(ea, 16), sp - 2, 16);
        sp -= 3;
        break;
      }
      VLOAD_LANE(V128Load8Lane, u8)
      VLOAD_LANE(V128Load16Lane, u16)
      VLOAD_LANE(V128Load32Lane, u32)
      VLOAD_LANE(V128Load64Lane, u64)
      VSTORE_LANE(V128Store8Lane, u8)
      VSTORE_LANE(V128Store16Lane, u16)
      VSTORE_LANE(V128Store32Lane, u32)
      VSTORE_LANE(V128Store64Lane, u64)
      case Op::V128Const:
        set_v128(sp, code->v128s[ins.a]);
        sp += 2;
        break;
      VBIN(I8x16Shuffle, simd::shuffle(va, vb, code->v128s[ins.a]))
      VBIN(I8x16Swizzle, simd::swizzle(va, vb))

      // ---- splat, extract, replace ----
      VSPLAT(I8x16Splat, u8)
      VSPLAT(I16x8Splat, u16)
      VSPLAT(I32x4Splat, u32)
      VSPLAT(F32x4Splat, u32)  // by bit pattern
      case Op::I64x2Splat:
      case Op::F64x2Splat:
        sp[0] = sp[-1];
        ++sp;
        break;
      VEXTRACT(I8x16ExtractLaneS, i8, i32)
      VEXTRACT(I8x16ExtractLaneU, u8, u32)
      VEXTRACT(I16x8ExtractLaneS, i16, i32)
      VEXTRACT(I16x8ExtractLaneU, u16, u32)
      VEXTRACT(I32x4ExtractLane, u32, u32)
      VEXTRACT(I64x2ExtractLane, u64, u64)
      VEXTRACT(F32x4ExtractLane, u32, u32)
      VEXTRACT(F64x2ExtractLane, u64, u64)
      VREPLACE(I8x16ReplaceLane, u8)
      VREPLACE(I16x8ReplaceLane, u16)
      VREPLACE(I32x4ReplaceLane, u32)
      VREPLACE(I64x2ReplaceLane, u64)
      VREPLACE(F32x4ReplaceLane, u32)
      VREPLACE(F64x2ReplaceLane, u64)

      // ---- comparisons ----
      VCMP(I8x16Eq, u8, a == b)
      VCMP(I8x16Ne, u8, a != b)
      VCMP(I8x16LtS, i8, a < b)
      VCMP(I8x16LtU, u8, a < b)
      VCMP(I8x16GtS, i8, a > b)
      VCMP(I8x16GtU, u8, a > b)
      VCMP(I8x16LeS, i8, a <= b)
      VCMP(I8x16LeU, u8, a <= b)
      VCMP(I8x16GeS, i8, a >= b)
      VCMP(I8x16GeU, u8, a >= b)
      VCMP(I16x8Eq, u16, a == b)
      VCMP(I16x8Ne, u16, a != b)
      VCMP(I16x8LtS, i16, a < b)
      VCMP(I16x8LtU, u16, a < b)
      VCMP(I16x8GtS, i16, a > b)
      VCMP(I16x8GtU, u16, a > b)
      VCMP(I16x8LeS, i16, a <= b)
      VCMP(I16x8LeU, u16, a <= b)
      VCMP(I16x8GeS, i16, a >= b)
      VCMP(I16x8GeU, u16, a >= b)
      VCMP(I32x4Eq, u32, a == b)
      VCMP(I32x4Ne, u32, a != b)
      VCMP(I32x4LtS, i32, a < b)
      VCMP(I32x4LtU, u32, a < b)
      VCMP(I32x4GtS, i32, a > b)
      VCMP(I32x4GtU, u32, a > b)
      VCMP(I32x4LeS, i32, a <= b)
      VCMP(I32x4LeU, u32, a <= b)
      VCMP(I32x4GeS, i32, a >= b)
      VCMP(I32x4GeU, u32, a >= b)
      VCMP(I64x2Eq, u64, a == b)
      VCMP(I64x2Ne, u64, a != b)
      VCMP(I64x2LtS, i64, a < b)
      VCMP(I64x2GtS, i64, a > b)
      VCMP(I64x2LeS, i64, a <= b)
      VCMP(I64x2GeS, i64, a >= b)
      VCMP(F32x4Eq, f32, a == b)
      VCMP(F32x4Ne, f32, a != b)
      VCMP(F32x4Lt, f32, a < b)
      VCMP(F32x4Gt, f32, a > b)
      VCMP(F32x4Le, f32, a <= b)
      VCMP(F32x4Ge, f32, a >= b)
      VCMP(F64x2Eq, f64, a == b)
      VCMP(F64x2Ne, f64, a != b)
      VCMP(F64x2Lt, f64, a < b)
      VCMP(F64x2Gt, f64, a > b)
      VCMP(F64x2Le, f64, a <= b)
      VCMP(F64x2Ge, f64, a >= b)

      // ---- bitwise ----
      VMAP(V128Not, u64, ~a)
      VZIP(V128And, u64, a & b)
      VZIP(V128AndNot, u64, a & ~b)
      VZIP(V128Or, u64, a | b)
      VZIP(V128Xor, u64, a ^ b)
      case Op::V128Bitselect: {  // [v1, v2, mask]
        const V128 mask = v128_at(sp - 2);
        const V128 v2 = v128_at(sp - 4);
        const V128 v1 = v128_at(sp - 6);
        set_v128(sp - 6, simd::bitselect(v1, v2, mask));
        sp -= 4;
        break;
      }
      VTEST(V128AnyTrue, simd::any_true(va))

      // ---- i8x16 ----
      VMAP(I8x16Abs, i8, simd::abs(a))
      VMAP(I8x16Neg, u8, 0 - a)
      VMAP(I8x16Popcnt, u8, std::popcount(a))
      VTEST(I8x16AllTrue, simd::all_true<u8>(va))
      VTEST(I8x16Bitmask, simd::bitmask<u8>(va))
      VBIN(I8x16NarrowI16x8S, (simd::narrow<i16, i8>(va, vb)))
      VBIN(I8x16NarrowI16x8U, (simd::narrow<i16, u8>(va, vb)))
      VSHIFT(I8x16Shl, simd::shl<u8>(va, count))
      VSHIFT(I8x16ShrS, simd::shr<i8>(va, count))
      VSHIFT(I8x16ShrU, simd::shr<u8>(va, count))
      VZIP(I8x16Add, u8, a + b)
      VZIP(I8x16AddSatS, i8, simd::add_sat(a, b))
      VZIP(I8x16AddSatU, u8, simd::add_sat(a, b))
      VZIP(I8x16Sub, u8, a - b)
      VZIP(I8x16SubSatS, i8, simd::sub_sat(a, b))
      VZIP(I8x16SubSatU, u8, simd::sub_sat(a, b))
      VZIP(I8x16MinS, i8, std::min(a, b))
      VZIP(I8x16MinU, u8, std::min(a, b))
      VZIP(I8x16MaxS, i8, std::max(a, b))
      VZIP(I8x16MaxU, u8, std::max(a, b))
      VZIP(I8x16AvgrU, u8, simd::avgr(a, b))

      // ---- i16x8 ----
      VUN(I16x8ExtaddPairwiseI8x16S, (simd::extadd_pairwise<i8, i16>(va)))
      VUN(I16x8ExtaddPairwiseI8x16U, (simd::extadd_pairwise<u8, u16>(va)))
      VMAP(I16x8Abs, i16, simd::abs(a))
      VMAP(I16x8Neg, u16, 0 - a)
      VZIP(I16x8Q15mulrSatS, i16, simd::q15mulr_sat(a, b))
      VTEST(I16x8AllTrue, simd::all_true<u16>(va))
      VTEST(I16x8Bitmask, simd::bitmask<u16>(va))
      VBIN(I16x8NarrowI32x4S, (simd::narrow<i32, i16>(va, vb)))
      VBIN(I16x8NarrowI32x4U, (simd::narrow<i32, u16>(va, vb)))
      VUN(I16x8ExtendLowI8x16S, (simd::extend<i8, i16>(va, false)))
      VUN(I16x8ExtendHighI8x16S, (simd::extend<i8, i16>(va, true)))
      VUN(I16x8ExtendLowI8x16U, (simd::extend<u8, u16>(va, false)))
      VUN(I16x8ExtendHighI8x16U, (simd::extend<u8, u16>(va, true)))
      VSHIFT(I16x8Shl, simd::shl<u16>(va, count))
      VSHIFT(I16x8ShrS, simd::shr<i16>(va, count))
      VSHIFT(I16x8ShrU, simd::shr<u16>(va, count))
      VZIP(I16x8Add, u16, a + b)
      VZIP(I16x8AddSatS, i16, simd::add_sat(a, b))
      VZIP(I16x8AddSatU, u16, simd::add_sat(a, b))
      VZIP(I16x8Sub, u16, a - b)
      VZIP(I16x8SubSatS, i16, simd::sub_sat(a, b))
      VZIP(I16x8SubSatU, u16, simd::sub_sat(a, b))
      VZIP(I16x8Mul, u16, static_cast<u32>(a) * static_cast<u32>(b))
      VZIP(I16x8MinS, i16, std::min(a, b))
      VZIP(I16x8MinU, u16, std::min(a, b))
      VZIP(I16x8MaxS, i16, std::max(a, b))
      VZIP(I16x8MaxU, u16, std::max(a, b))
      VZIP(I16x8AvgrU, u16, simd::avgr(a, b))
      VBIN(I16x8ExtmulLowI8x16S, (simd::extmul<i8, i16>(va, vb, false)))
      VBIN(I16x8ExtmulHighI8x16S, (simd::extmul<i8, i16>(va, vb, true)))
      VBIN(I16x8ExtmulLowI8x16U, (simd::extmul<u8, u16>(va, vb, false)))
      VBIN(I16x8ExtmulHighI8x16U, (simd::extmul<u8, u16>(va, vb, true)))

      // ---- i32x4 ----
      VUN(I32x4ExtaddPairwiseI16x8S, (simd::extadd_pairwise<i16, i32>(va)))
      VUN(I32x4ExtaddPairwiseI16x8U, (simd::extadd_pairwise<u16, u32>(va)))
      VMAP(I32x4Abs, i32, simd::abs(a))
      VMAP(I32x4Neg, u32, 0 - a)
      VTEST(I32x4AllTrue, simd::all_true<u32>(va))
      VTEST(I32x4Bitmask, simd::bitmask<u32>(va))
      VUN(I32x4ExtendLowI16x8S, (simd::extend<i16, i32>(va, false)))
      VUN(I32x4ExtendHighI16x8S, (simd::extend<i16, i32>(va, true)))
      VUN(I32x4ExtendLowI16x8U, (simd::extend<u16, u32>(va, false)))
      VUN(I32x4ExtendHighI16x8U, (simd::extend<u16, u32>(va, true)))
      VSHIFT(I32x4Shl, simd::shl<u32>(va, count))
      VSHIFT(I32x4ShrS, simd::shr<i32>(va, count))
      VSHIFT(I32x4ShrU, simd::shr<u32>(va, count))
      VZIP(I32x4Add, u32, a + b)
      VZIP(I32x4Sub, u32, a - b)
      VZIP(I32x4Mul, u32, a * b)
      VZIP(I32x4MinS, i32, std::min(a, b))
      VZIP(I32x4MinU, u32, std::min(a, b))
      VZIP(I32x4MaxS, i32, std::max(a, b))
      VZIP(I32x4MaxU, u32, std::max(a, b))
      VBIN(I32x4DotI16x8S, simd::dot_i16x8(va, vb))
      VBIN(I32x4ExtmulLowI16x8S, (simd::extmul<i16, i32>(va, vb, false)))
      VBIN(I32x4ExtmulHighI16x8S, (simd::extmul<i16, i32>(va, vb, true)))
      VBIN(I32x4ExtmulLowI16x8U, (simd::extmul<u16, u32>(va, vb, false)))
      VBIN(I32x4ExtmulHighI16x8U, (simd::extmul<u16, u32>(va, vb, true)))

      // ---- i64x2 ----
      VMAP(I64x2Abs, i64, simd::abs(a))
      VMAP(I64x2Neg, u64, 0 - a)
      VTEST(I64x2AllTrue, simd::all_true<u64>(va))
      VTEST(I64x2Bitmask, simd::bitmask<u64>(va))
      VUN(I64x2ExtendLowI32x4S, (simd::extend<i32, i64>(va, false)))
      VUN(I64x2ExtendHighI32x4S, (simd::extend<i32, i64>(va, true)))
      VUN(I64x2ExtendLowI32x4U, (simd::extend<u32, u64>(va, false)))
      VUN(I64x2ExtendHighI32x4U, (simd::extend<u32, u64>(va, true)))
      VSHIFT(I64x2Shl, simd::shl<u64>(va, count))
      VSHIFT(I64x2ShrS, simd::shr<i64>(va, count))
      VSHIFT(I64x2ShrU, simd::shr<u64>(va, count))
      VZIP(I64x2Add, u64, a + b)
      VZIP(I64x2Sub, u64, a - b)
      VZIP(I64x2Mul, u64, a * b)
      VBIN(I64x2ExtmulLowI32x4S, (simd::extmul<i32, i64>(va, vb, false)))
      VBIN(I64x2ExtmulHighI32x4S, (simd::extmul<i32, i64>(va, vb, true)))
      VBIN(I64x2ExtmulLowI32x4U, (simd::extmul<u32, u64>(va, vb, false)))
      VBIN(I64x2ExtmulHighI32x4U, (simd::extmul<u32, u64>(va, vb, true)))

      // ---- f32x4 ----
      VMAP(F32x4Abs, u32, a & 0x7FFF'FFFFu)
      VMAP(F32x4Neg, u32, a ^ 0x8000'0000u)
      VMAP(F32x4Sqrt, f32, num::fsqrt(a))
      VMAP(F32x4Ceil, f32, num::fceil(a))
      VMAP(F32x4Floor, f32, num::ffloor(a))
      VMAP(F32x4Trunc, f32, num::ftrunc(a))
      VMAP(F32x4Nearest, f32, num::fnearest(a))
      VZIP(F32x4Add, f32, num::fadd(a, b))
      VZIP(F32x4Sub, f32, num::fsub(a, b))
      VZIP(F32x4Mul, f32, num::fmul(a, b))
      VZIP(F32x4Div, f32, num::fdiv(a, b))
      VZIP(F32x4Min, f32, num::fmin(a, b))
      VZIP(F32x4Max, f32, num::fmax(a, b))
      VZIP(F32x4Pmin, f32, num::fpmin(a, b))
      VZIP(F32x4Pmax, f32, num::fpmax(a, b))

      // ---- f64x2 ----
      VMAP(F64x2Abs, u64, a & 0x7FFF'FFFF'FFFF'FFFFull)
      VMAP(F64x2Neg, u64, a ^ 0x8000'0000'0000'0000ull)
      VMAP(F64x2Sqrt, f64, num::fsqrt(a))
      VMAP(F64x2Ceil, f64, num::fceil(a))
      VMAP(F64x2Floor, f64, num::ffloor(a))
      VMAP(F64x2Trunc, f64, num::ftrunc(a))
      VMAP(F64x2Nearest, f64, num::fnearest(a))
      VZIP(F64x2Add, f64, num::fadd(a, b))
      VZIP(F64x2Sub, f64, num::fsub(a, b))
      VZIP(F64x2Mul, f64, num::fmul(a, b))
      VZIP(F64x2Div, f64, num::fdiv(a, b))
      VZIP(F64x2Min, f64, num::fmin(a, b))
      VZIP(F64x2Max, f64, num::fmax(a, b))
      VZIP(F64x2Pmin, f64, num::fpmin(a, b))
      VZIP(F64x2Pmax, f64, num::fpmax(a, b))

      // ---- conversions ----
      VUN(I32x4TruncSatF32x4S, (convert_lanes<f32, i32>(va, 4, [](f32 x) { return num::trunc_sat<i32, f32>(x); })))
      VUN(I32x4TruncSatF32x4U, (convert_lanes<f32, u32>(va, 4, [](f32 x) { return num::trunc_sat<u32, f32>(x); })))
      VUN(F32x4ConvertI32x4S, (convert_lanes<i32, f32>(va, 4, [](i32 x) { return static_cast<f32>(x); })))
      VUN(F32x4ConvertI32x4U, (convert_lanes<u32, f32>(va, 4, [](u32 x) { return static_cast<f32>(x); })))
      VUN(I32x4TruncSatF64x2SZero, (convert_lanes<f64, i32>(va, 2, [](f64 x) { return num::trunc_sat<i32, f64>(x); })))
      VUN(I32x4TruncSatF64x2UZero, (convert_lanes<f64, u32>(va, 2, [](f64 x) { return num::trunc_sat<u32, f64>(x); })))
      VUN(F64x2ConvertLowI32x4S, (convert_lanes<i32, f64>(va, 2, [](i32 x) { return static_cast<f64>(x); })))
      VUN(F64x2ConvertLowI32x4U, (convert_lanes<u32, f64>(va, 2, [](u32 x) { return static_cast<f64>(x); })))
      VUN(F32x4DemoteF64x2Zero, (convert_lanes<f64, f32>(va, 2, [](f64 x) { return num::demote(x); })))
      VUN(F64x2PromoteLowF32x4, (convert_lanes<f32, f64>(va, 2, [](f32 x) { return num::promote(x); })))

      case Op::Count:  // never emitted; listed so that -Wswitch stays meaningful
        TRAP(Trap::Unreachable);
    }
    // Reached by `break`: the instruction completed and falls through.
    ++pc;
    ++steps;
    continue;

  do_branch: {
    // Move the label's operands down to the height the label expects.
    u64* const dst = fp + branch->height;
    if (branch->arity && dst != sp - branch->arity)
      std::memmove(dst, sp - branch->arity, branch->arity * sizeof(u64));
    sp = dst + branch->arity;
    pc = branch->target;
    ++steps;
    continue;
  }

  do_call: {
    const FuncInst& callee = funcs[callee_addr];
    if (callee.is_host()) {
      // The driver performs the call, counts the step and advances pc.
      SAVE();
      t.pending_host = callee_addr;
      t.pending_host_tail = false;
      t.pending_host_caller = inst;
      return RunResult{RunStatus::HostCall, Trap::None};
    }
    fr->pc = pc + 1;  // the return address
    t.sp = static_cast<u32>(sp - slots);
    if (const Trap tr = enter_function(store, t, callee_addr); tr != Trap::None) {
      fr->pc = pc;  // the call did not happen
      t.steps = steps;
      return RunResult{RunStatus::Trapped, tr};
    }
    ++steps;
    load_frame();
    sp = slots + t.sp;
    continue;
  }

  do_tail_call: {
    const FuncInst& callee = funcs[callee_addr];
    const u32 ps = callee.param_slots;
    // The callee's frame replaces this one, so only the slot limit can fail.
    if (!callee.is_host() &&
        static_cast<u64>(fp - slots) + callee.code->max_slots > t.slot_cap)
      TRAP(Trap::StackExhausted);
    if (ps) std::memmove(fp, sp - ps, ps * sizeof(u64));
    t.frames.pop_back();
    t.sp = static_cast<u32>(fp - slots) + ps;
    if (callee.is_host()) {
      t.steps = steps;
      t.pending_host = callee_addr;
      t.pending_host_tail = true;
      t.pending_host_caller = inst;
      return RunResult{RunStatus::HostCall, Trap::None};
    }
    t.frames.push_back(Frame{callee_addr, 0, static_cast<u32>(fp - slots)});
    std::fill(slots + t.sp, fp + callee.code->local_slots, u64{0});
    t.sp = static_cast<u32>(fp - slots) + callee.code->local_slots;
    ++steps;
    load_frame();
    sp = slots + t.sp;
    continue;
  }

  do_throw: {
    const HandlerMatch match = find_handler(t, funcs, pc, exn_tag);
    if (!match.found) TRAP(Trap::UncaughtException);  // nothing has been unwound
    if (match.with_ref && exn_ref == kNullRef) {
      // Only a clause that asks for the reference turns the exception into
      // an object; a plain catch just receives the values.
      exn_ref = store.add_exception(exn_tag, exn_payload, exn_slots);
      if (exn_ref == kNullRef) TRAP(Trap::ResourceLimit);  // still nothing unwound
    }
    t.frames.resize(match.frame + 1);
    t.min_depth = std::min(t.min_depth, static_cast<u32>(t.frames.size()));
    load_frame();
    // A clause that names the tag receives the exception's values; catch_all
    // and catch_all_ref receive none, whatever the tag carries. (Until
    // milestone 4 the values were pushed for those too. Nothing computed from
    // the stack top was wrong, so no test noticed, but the stack was one tag
    // payload higher than the validator's heights say, which the fast engine
    // and the state hash both go by.)
#if defined(PENDULUM_PLANTED_BUGS)
    ++planted::observed.exceptions_caught;
    if (!match.with_values && exn_slots > 0)
      ++(match.with_ref ? planted::observed.catch_all_ref_with_payload : planted::observed.catch_all_with_payload);
#endif
    const u32 carried = (match.with_values || planted::catch_all_receives_values) ? exn_slots : 0;
    u64* const dst = fp + match.target->height;
    if (carried) std::memmove(dst, exn_payload, carried * sizeof(u64));
    sp = dst + carried;
    if (match.with_ref) *sp++ = exn_ref;
    pc = match.target->target;
    ++steps;
    if (t.frames.size() <= t.yield_depth) {
      SAVE();
      return RunResult{RunStatus::Yielded, Trap::None};
    }
    continue;
  }

  do_return: {
    const u32 rs = code->result_slots;
    if (rs && fp != sp - rs) std::memmove(fp, sp - rs, rs * sizeof(u64));
    sp = fp + rs;
    t.frames.pop_back();
    ++steps;
    if (t.frames.empty()) {
      t.sp = static_cast<u32>(sp - slots);
      t.steps = steps;
      return RunResult{RunStatus::Finished, Trap::None};
    }
    t.min_depth = std::min(t.min_depth, static_cast<u32>(t.frames.size()));
    load_frame();
    if (t.frames.size() <= t.yield_depth) {
      SAVE();
      return RunResult{RunStatus::Yielded, Trap::None};
    }
    continue;
  }
  }
}

}  // namespace pendulum
