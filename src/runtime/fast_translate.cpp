// The fast engine's translator: validated code -> register-style code.
//
// One forward pass over a function. It keeps a compile-time picture of the
// operand stack in which a value is either already in its own stack slot, or
// still sitting in a local, or a constant not yet written anywhere; an
// instruction reads its operands from wherever they are. The picture is
// flushed (everything written to its own slot) wherever control can leave or
// join, so those points are states the reference engine understands.
//
// The translator never computes stack heights from types. It takes the height
// at every segment start from the validator (Code::heights) and follows the
// fixed stack effect of the instructions it handles natively.
#include <algorithm>
#include <unordered_set>

#include "runtime/fast.h"
#include "runtime/planted.h"

namespace pendulum {

namespace {

// A segment is cut when it reaches this many instructions, so that a
// segment's step count always fits the 16-bit field that carries it.
constexpr u32 kMaxSegment = 60000;

enum class Kind : u8 {
  Native,
  FallbackStraight,  // left to the reference engine; always continues at the next instruction
  FallbackControl,   // left to the reference engine; may continue anywhere
};

enum class Family : u8 { None, Bin, Un, Div, Trunc, Load, Store };

struct OpMap {
  Family family = Family::None;
  FOp op = FOp::Count;
  bool has_imm = false;
  bool wide = false;  // 64-bit operands (decides whether a constant fits an immediate)
};

OpMap map_op(Op op) {
  switch (op) {
#define X(Name, T, R, expr, has_imm) \
  case Op::Name: return {Family::Bin, FOp::Name, has_imm != 0, sizeof(T) == 8};
    PEN_FAST_BINOPS(X)
#undef X
#define X(Name, T, R, expr) \
  case Op::Name: return {Family::Un, FOp::Name, false, false};
    PEN_FAST_UNOPS(X)
#undef X
#define X(Name, U, fn) \
  case Op::Name: return {Family::Div, FOp::Name, false, false};
    PEN_FAST_DIVS(X)
#undef X
#define X(Name, F, I) \
  case Op::Name: return {Family::Trunc, FOp::Name, false, false};
    PEN_FAST_TRUNCS(X)
#undef X
#define X(Name, MT, R) \
  case Op::Name: return {Family::Load, FOp::Name, false, false};
    PEN_FAST_LOADS(X)
#undef X
#define X(Name, MT) \
  case Op::Name: return {Family::Store, FOp::Name, false, false};
    PEN_FAST_STORES(X)
#undef X
    // A null reference is the slot value 0, so this is a 64-bit "equals zero".
    case Op::RefIsNull: return {Family::Un, FOp::I64Eqz, false, false};
    default: return {};
  }
}

// The compare-and-branch form of a comparison, if it has one.
struct FusedBranch {
  bool ok = false;
  bool imm = false;  // the comparison was an immediate form
  FOp op = FOp::Count;
};

FusedBranch fused_branch(FOp cmp, bool negate) {
  switch (cmp) {
#define X(Name, T, expr, Neg)                                                       \
  case FOp::Name: return {true, false, negate ? FOp::Br##Neg : FOp::Br##Name};      \
  case FOp::Name##Imm: return {true, true, negate ? FOp::BrImm##Neg : FOp::BrImm##Name};
    PEN_FAST_CMP_BRANCHES(X)
#undef X
    default: return {};
  }
}

// Where the value of one operand-stack slot currently is.
struct Entry {
  enum K : u8 { InPlace, Local, Const };
  K k = InPlace;
  u32 local = 0;  // Local: the frame slot that holds the value
  u64 value = 0;  // Const
};

// A condition for a conditional branch.
struct Cond {
  FOp op = FOp::BrIf;
  u16 a = 0;
  u16 b = 0;
  bool fused = false;  // a compare-and-branch form, whose target is 16 bits
};

struct Fixup {
  u32 at = 0;      // the word whose target field is patched
  u32 base = 0;    // the instruction the target is relative to
  u32 target = 0;  // source instruction index
  u32 src = 0;     // the source instruction that produced the branch
  bool rel16 = false;
};

class Translator {
 public:
  Translator(const Module& m, const Code& c, const FastOptions& o, std::unordered_set<u32>& nofuse, FastCode& out)
      : m_(m), c_(c), o_(o), nofuse_(nofuse), out_(out), n_(static_cast<u32>(c.instrs.size())) {}

  // Returns false if the translation must be repeated with the updated
  // `nofuse` set. On true, out.usable says whether the function can run on
  // the fast engine.
  bool run(u64* fallback_instrs) {
    out_.usable = false;
    out_.source = &c_;
    out_.code.clear();
    out_.src_of.clear();
    out_.seg_start_of.clear();
    out_.is_data.clear();
    out_.entry_of.assign(n_, kNoEntry);
    if (c_.max_slots > 0xFFFF || n_ == 0 || c_.heights.size() != n_) return true;
    locals_ = c_.local_slots;

    classify_and_reach();
    if (!ok_) return true;

    for (u32 pc = 0; pc < n_ && ok_; ++pc) {
      if (!reach_[pc]) continue;
      const Kind kind = kind_[pc];
      if (open_ && (target_[pc] || kind != Kind::Native || count_ >= kMaxSegment)) close_fallthrough(pc);
      if (!open_) begin_segment(pc);
      cur_ = pc;
      if (kind != Kind::Native) {
        u32 run = 1;
        if (kind == Kind::FallbackStraight) {
          while (pc + run < n_ && run < 0xFFFF && reach_[pc + run] && !target_[pc + run] &&
                 kind_[pc + run] == Kind::FallbackStraight)
            ++run;
        }
        emit(FOp::Fallback).set_imm(run);
        fallbacks_ += run;
        open_ = false;
        pc += run - 1;
        continue;
      }
      ++count_;
      native(c_.instrs[pc]);
    }
    if (!ok_ || open_) return true;  // unusable; `open_` here would mean code runs off the end

    bool retry = retry_local_;
    for (const Fixup& f : fixups_) {
      const u32 e = out_.entry_of[f.target];
      if (e == kNoEntry) return true;  // a branch into dead code: cannot happen after validation
      const i64 rel = static_cast<i64>(e) - static_cast<i64>(f.base);
      if (f.rel16) {
        if (rel < -32768 || rel > 32767) {
          nofuse_.insert(f.src);
          retry = true;
          continue;
        }
        out_.code[f.at].d = static_cast<u16>(static_cast<i16>(rel));
      } else {
        out_.code[f.at].set_imm(static_cast<u32>(static_cast<i32>(rel)));
      }
    }
    if (retry) return false;
    if (fallback_instrs) *fallback_instrs = fallbacks_;
    out_.usable = true;
    return true;
  }

 private:
  // ---- analysis ----

  void mark_target(u32 pc, std::vector<u32>& work) {
    if (pc >= n_) {
      ok_ = false;
      return;
    }
    target_[pc] = 1;
    work.push_back(pc);
  }

  // Classifies every instruction, finds the ones control can reach, and
  // marks every target of a branch.
  void classify_and_reach() {
    kind_.assign(n_, Kind::Native);
    reach_.assign(n_, 0);
    target_.assign(n_, 0);
    const bool mem0_32 = !m_.memories.empty() && !m_.memories[0].limits.is64;

    std::vector<u32> work{0};
    while (!work.empty() && ok_) {
      u32 pc = work.back();
      work.pop_back();
      while (pc < n_ && !reach_[pc]) {
        reach_[pc] = 1;
        if (c_.heights[pc] == kUnreachableHeight || c_.heights[pc] < locals_) {
          ok_ = false;  // the validator and this pass disagree about what is reachable
          return;
        }
        const Instr& ins = c_.instrs[pc];
        bool falls_through = true;
        switch (ins.opcode()) {
          case Op::Br:
            mark_target(ins.a, work);
            falls_through = false;
            break;
          case Op::BrIf:
            mark_target(ins.a, work);
            break;
          case Op::If:
            mark_target(ins.a, work);
            break;
          case Op::Else:
            mark_target(ins.a, work);
            falls_through = false;
            break;
          case Op::BrTable: {
            const u32 count = static_cast<u32>(ins.b);
            const u32 h = c_.heights[pc] - 1;  // the height once the index is popped
            bool moves = planted::br_table_wrong_default;  // a planted bug lives in the reference handler
            for (u32 k = 0; k < count; ++k) {
              const BranchTarget& bt = c_.branches[ins.a + k];
              mark_target(bt.target, work);
              if (bt.arity != 0 && bt.height + bt.arity != h) moves = true;
            }
            if (moves) kind_[pc] = Kind::FallbackControl;
            falls_through = false;
            break;
          }
          case Op::TryTable:
            for (const Handler& h : c_.handlers) {
              if (h.begin != pc) continue;
              for (u32 k = 0; k < h.num_catches; ++k)
                mark_target(c_.branches[c_.catches[h.first_catch + k].branch].target, work);
            }
            break;
          case Op::Return:
          case Op::FuncEnd:
          case Op::ReturnCall:
          case Op::Unreachable:
            falls_through = false;
            break;
          case Op::ReturnCallIndirect:
          case Op::Throw:
          case Op::ThrowRef:
            kind_[pc] = Kind::FallbackControl;
            falls_through = false;
            break;
          case Op::CallIndirect:
            if (ins.a > 0xFFFF || ins.b > 0xFFFF) kind_[pc] = Kind::FallbackControl;
            break;
          case Op::Nop:
          case Op::Block:
          case Op::Loop:
          case Op::End:
          case Op::Call:
          case Op::Drop:
          case Op::LocalGet:
          case Op::LocalSet:
          case Op::LocalTee:
          case Op::I32Const:
          case Op::I64Const:
          case Op::F32Const:
          case Op::F64Const:
          case Op::RefNull:
            break;
          case Op::Select:
          case Op::SelectT:
            if (ins.a != 1) kind_[pc] = Kind::FallbackStraight;
            break;
          case Op::GlobalGet:
          case Op::GlobalSet:
            if (ins.b != 1) kind_[pc] = Kind::FallbackStraight;
            break;
          default: {
            const OpMap map = map_op(ins.opcode());
            bool native = map.family != Family::None;
            if (map.family == Family::Load || map.family == Family::Store)
              native = ins.a == 0 && mem0_32 && ins.b <= 0xFFFF'FFFFull;
            // With one of these planted bugs switched on, the instruction
            // goes to the reference engine's handler, where the bug is.
            if (planted::load16_s_zero_extends && ins.opcode() == Op::I32Load16S) native = false;
            if (planted::min_ignores_zero_sign && (ins.opcode() == Op::F32Min || ins.opcode() == Op::F64Min))
              native = false;
            if (!native) kind_[pc] = Kind::FallbackStraight;
            break;
          }
        }
        if (!falls_through) break;
        ++pc;
      }
    }
  }

  // ---- emission ----

  FInstr& emit(FOp op, u32 a = 0, u32 b = 0, u32 c = 0, u32 d = 0) {
    FInstr w;
    w.op = static_cast<u64>(op);
    w.a = static_cast<u16>(a);
    w.b = static_cast<u16>(b);
    w.c = static_cast<u16>(c);
    w.d = static_cast<u16>(d);
    out_.code.push_back(w);
    out_.src_of.push_back(cur_);
    out_.seg_start_of.push_back(seg_start_);
    out_.is_data.push_back(0);
    return out_.code.back();
  }
  FInstr& emit_data() {
    FInstr& w = emit(FOp::Count);
    out_.is_data.back() = 1;
    return w;
  }
  u32 size() const { return static_cast<u32>(out_.code.size()); }

  // Marks the instruction at `index` (the one just emitted) as the producer
  // of the value now on top of the stack, so a following local.set, return
  // or conditional branch may absorb it.
  void mark_producer(u32 index) {
    producer_ = index;
    producer_end_ = size();
  }
  // True if the last thing emitted is the instruction that wrote `slot`.
  bool producer_wrote(u32 slot) const {
    return o_.fusion && producer_end_ == size() && producer_ < size() && out_.code[producer_].a == slot;
  }

  void emit_const(u32 slot, u64 value) {
    const u32 index = size();
    if (value <= 0xFFFF'FFFFull) {
      emit(FOp::Const, slot).set_imm(static_cast<u32>(value));
    } else {
      emit(FOp::Const64, slot);
      emit_data().op = value;
    }
    mark_producer(index);
  }
  void emit_copy(u32 dst, u32 src) {
    if (dst != src) emit(FOp::Copy, dst, src);
  }

  // ---- the operand-stack picture ----

  u32 height() const { return locals_ + static_cast<u32>(st_.size()); }
  u32 slot_of(std::size_t index) const { return locals_ + static_cast<u32>(index); }

  bool need(std::size_t entries) {
    if (st_.size() < entries) ok_ = false;  // would mean the validator's heights are wrong
    return ok_;
  }

  void materialise(std::size_t index) {
    Entry& e = st_[index];
    if (e.k == Entry::Local) emit_copy(slot_of(index), e.local);
    if (e.k == Entry::Const) emit_const(slot_of(index), e.value);
    e.k = Entry::InPlace;
  }
  void flush(std::size_t from = 0) {
    for (std::size_t i = from; i < st_.size(); ++i) materialise(i);
  }
  // The frame slot to read entry `index` from.
  u32 use(std::size_t index) {
    Entry& e = st_[index];
    if (e.k == Entry::Local) return e.local;
    if (e.k == Entry::Const) materialise(index);
    return slot_of(index);
  }
  void pop(std::size_t n) { st_.resize(st_.size() - n); }
  void push_in_place() { st_.push_back(Entry{}); }

  // Writes entry `index` into frame slot `dst` without materialising it.
  void move_entry(std::size_t index, u32 dst) {
    const Entry& e = st_[index];
    if (e.k == Entry::Local) emit_copy(dst, e.local);
    if (e.k == Entry::Const) emit_const(dst, e.value);
    if (e.k == Entry::InPlace) emit_copy(dst, slot_of(index));
  }

  // ---- segments ----

  void begin_segment(u32 pc) {
    out_.entry_of[pc] = size();
    seg_start_ = pc;
    count_ = 0;
    st_.assign(c_.heights[pc] - locals_, Entry{});
    open_ = true;
    producer_end_ = 0;
  }

  // Ends a segment that runs into the label at `pc`.
  void close_fallthrough(u32 pc) {
    if (height() != c_.heights[pc]) {
      ok_ = false;
      return;
    }
    flush();
    emit(FOp::Charge).set_imm(count_);
    open_ = false;
  }

  void add_fixup(u32 at, u32 base, u32 target, bool rel16) {
    fixups_.push_back(Fixup{at, base, target, cur_, rel16});
  }

  // ---- control ----

  // Pops the condition on top of the stack and returns the branch that tests
  // it (or its negation). Absorbs a comparison that was just emitted.
  Cond take_condition(bool negate) {
    Cond cond;
    const std::size_t top = st_.size() - 1;
    if (st_[top].k == Entry::InPlace && producer_wrote(slot_of(top)) && !nofuse_.count(cur_)) {
      const FInstr p = out_.code[producer_];
      const FOp pop_op = static_cast<FOp>(p.op);
      bool absorbed = false;
      if (pop_op == FOp::I32Eqz) {
        cond.op = negate ? FOp::BrIf : FOp::BrUnless;
        cond.a = p.b;
        absorbed = true;
      } else if (FusedBranch fb = fused_branch(pop_op, negate); fb.ok) {
        const i32 imm = static_cast<i32>(p.imm());
        if (!fb.imm) {
          cond = Cond{fb.op, p.b, p.c, true};
          absorbed = true;
        } else if (imm >= -32768 && imm <= 32767) {
          cond = Cond{fb.op, p.b, static_cast<u16>(static_cast<i16>(imm)), true};
          absorbed = true;
        }
        if (absorbed && planted::fast_branch_signedness) {
          if (cond.op == FOp::BrI32LtU) cond.op = FOp::BrI32LtS;
          if (cond.op == FOp::BrImmI32LtU) cond.op = FOp::BrImmI32LtS;
        }
      }
      if (absorbed) {
        // The comparison is the last instruction emitted: take it back.
        out_.code.resize(producer_);
        out_.src_of.resize(producer_);
        out_.seg_start_of.resize(producer_);
        out_.is_data.resize(producer_);
        producer_end_ = 0;
        pop(1);
        return cond;
      }
    }
    cond.op = negate ? FOp::BrUnless : FOp::BrIf;
    cond.a = static_cast<u16>(use(top));
    pop(1);
    return cond;
  }

  // Emits a conditional branch that completes `steps` source instructions.
  // Returns its index; the caller supplies the target.
  u32 emit_cond(const Cond& cond, u32 steps) {
    const u32 index = size();
    if (cond.fused) {
      if (planted::fast_fused_branch_steps && steps > 0) --steps;
      emit(cond.op, cond.a, cond.b, steps, 0);
    } else {
      emit(cond.op, cond.a, steps);
    }
    return index;
  }

  // The moves a taken branch to `bt` performs, given that the values it
  // carries are the top entries of the stack. Entries below the label's
  // height must already be in place.
  bool needs_moves(const BranchTarget& bt) const { return bt.arity != 0 && bt.height + bt.arity != height(); }

  void branch(const Instr& ins) {
    const BranchTarget bt{ins.a, static_cast<u32>(ins.b), static_cast<u32>(ins.b >> 32)};
    if (!need(bt.arity) || bt.height < locals_ || bt.height + bt.arity > height()) {
      ok_ = false;
      return;
    }
    // Everything that stays live at the target: the entries below the
    // label's height, then the carried values, which move down to it.
    const std::size_t keep = bt.height - locals_;
    for (std::size_t i = 0; i < keep; ++i) materialise(i);
    const std::size_t first = st_.size() - bt.arity;
    if (first == keep) {
      flush(first);
    } else {
      // Sources are locals or slots at or above their destinations, and the
      // moves go upwards, so no move overwrites a source it still needs.
      for (u32 k = 0; k < bt.arity; ++k) move_entry(first + k, bt.height + k);
    }
    const u32 index = size();
    emit(FOp::Br, count_);
    add_fixup(index, index, bt.target, false);
    open_ = false;
  }

  void branch_if(const Instr& ins) {
    const BranchTarget bt{ins.a, static_cast<u32>(ins.b), static_cast<u32>(ins.b >> 32)};
    if (!need(1 + bt.arity)) return;
    const bool moves = bt.arity != 0 && bt.height + bt.arity != height() - 1;
    const Cond cond = take_condition(moves);
    flush();  // the fall-through path continues with everything in place
    if (!moves) {
      const u32 index = emit_cond(cond, count_);
      add_fixup(index, index, bt.target, cond.fused);
    } else {
      // Skip the moves when the branch is not taken.
      const u32 skip = emit_cond(cond, count_);
      const u32 h = height();
      for (u32 k = 0; k < bt.arity; ++k) emit_copy(bt.height + k, h - bt.arity + k);
      const u32 index = size();
      emit(FOp::Br, 0);
      add_fixup(index, index, bt.target, false);
      const u32 rel = size() - skip;
      if (cond.fused) {
        if (rel > 32767) {
          nofuse_.insert(cur_);
          retry_local_ = true;
        }
        out_.code[skip].d = static_cast<u16>(rel);
      } else {
        out_.code[skip].set_imm(rel);
      }
    }
    open_ = false;
  }

  void branch_table(const Instr& ins) {
    if (!need(1)) return;
    const u32 index_slot = use(st_.size() - 1);
    pop(1);
    flush();
    const u32 count = static_cast<u32>(ins.b);
    const u32 index = size();
    emit(FOp::BrTable, index_slot, count_).set_imm(count);
    for (u32 k = 0; k < count; ++k) {
      const u32 at = size();
      emit_data();
      add_fixup(at, index, c_.branches[ins.a + k].target, false);
    }
    open_ = false;
  }

  void function_return() {
    const u32 rs = c_.result_slots;
    if (!need(rs)) return;
    const std::size_t first = st_.size() - rs;
    if (rs == 1) {
      // One value has no ordering problem: write it straight to slot 0.
      if (st_[first].k == Entry::InPlace && producer_wrote(slot_of(first))) {
        out_.code[producer_].a = 0;
      } else {
        move_entry(first, 0);
      }
    } else if (rs > 1) {
      // The results go to the frame's first slots, which are locals that a
      // pending read might still need: write every result to its own stack
      // slot first, then move them down in ascending order.
      flush(first);
      for (u32 k = 0; k < rs; ++k) emit_copy(k, slot_of(first + k));
    }
    emit(FOp::Ret, count_);
    open_ = false;
  }

  // ---- variables ----

  void local_set(const Instr& ins, bool tee) {
    const u32 l = ins.a;
    if (ins.b == 2) {
      if (!need(2)) return;
      flush();
      const std::size_t first = st_.size() - 2;
      emit_copy(l, slot_of(first));
      emit_copy(l + 1, slot_of(first + 1));
      if (!tee) pop(2);
      return;
    }
    if (!need(1)) return;
    const std::size_t top = st_.size() - 1;
    // Older operands that are still "the value of this local" must be read
    // before the local changes.
    for (std::size_t i = 0; i < top; ++i)
      if (st_[i].k == Entry::Local && st_[i].local == l) materialise(i);
    Entry& e = st_[top];
    if (e.k == Entry::InPlace) {
      if (producer_wrote(slot_of(top))) {
        // The instruction that computed the value writes the local directly.
        out_.code[producer_].a = static_cast<u16>(l);
        producer_end_ = 0;
        if (tee) e = Entry{Entry::Local, l, 0};
      } else {
        emit_copy(l, slot_of(top));
      }
    } else if (e.k == Entry::Local) {
      emit_copy(l, e.local);
    } else {
      const u64 value = e.value;
      emit_const(l, value);
      producer_end_ = 0;
    }
    if (!tee) pop(1);
  }

  // ---- everything else ----

  static bool fits_imm(u64 value, bool wide) {
    if (!wide) return true;  // the low 32 bits are the whole operand
    return static_cast<u64>(static_cast<i64>(static_cast<i32>(static_cast<u32>(value)))) == value;
  }

  void native(const Instr& ins) {
    switch (ins.opcode()) {
      case Op::Nop:
      case Op::Block:
      case Op::Loop:
      case Op::End:
      case Op::TryTable:
        return;
      case Op::Unreachable:
        emit(FOp::Unreachable);
        open_ = false;
        return;
      case Op::Br:
        branch(ins);
        return;
      case Op::BrIf:
        branch_if(ins);
        return;
      case Op::BrTable:
        branch_table(ins);
        return;
      case Op::If: {
        if (!need(1)) return;
        const Cond cond = take_condition(true);
        flush();
        const u32 index = emit_cond(cond, count_);
        add_fixup(index, index, ins.a, cond.fused);
        open_ = false;
        return;
      }
      case Op::Else: {
        flush();
        const u32 index = size();
        emit(FOp::Br, count_);
        add_fixup(index, index, ins.a, false);
        open_ = false;
        return;
      }
      case Op::Return:
      case Op::FuncEnd:
        function_return();
        return;
      case Op::Call:
        flush();
        emit(FOp::Call, height(), count_).set_imm(ins.a);
        open_ = false;
        return;
      case Op::ReturnCall:
        flush();
        emit(FOp::TailCall, height(), count_).set_imm(ins.a);
        open_ = false;
        return;
      case Op::CallIndirect:
        if (!need(1)) return;
        flush();
        emit(FOp::CallIndirect, height(), count_, ins.a, static_cast<u32>(ins.b));
        open_ = false;
        return;

      case Op::Drop:
        if (need(ins.a)) pop(ins.a);
        return;
      case Op::Select:
      case Op::SelectT: {
        if (!need(3)) return;
        const std::size_t v1 = st_.size() - 3;
        const u32 b = use(v1), c = use(v1 + 1), d = use(v1 + 2);
        const u32 index = size();
        emit(FOp::Select, slot_of(v1), b, c, d);
        pop(3);
        push_in_place();
        mark_producer(index);
        return;
      }

      case Op::LocalGet:
        for (u32 k = 0; k < ins.b; ++k) st_.push_back(Entry{Entry::Local, ins.a + k, 0});
        return;
      case Op::LocalSet:
        local_set(ins, false);
        return;
      case Op::LocalTee:
        local_set(ins, true);
        return;
      case Op::GlobalGet: {
        const u32 index = size();
        emit(FOp::GlobalGet, height()).set_imm(ins.a);
        push_in_place();
        mark_producer(index);
        return;
      }
      case Op::GlobalSet: {
        if (!need(1)) return;
        const u32 a = use(st_.size() - 1);
        emit(FOp::GlobalSet, a).set_imm(ins.a);
        pop(1);
        return;
      }

      case Op::I32Const:
      case Op::I64Const:
      case Op::F32Const:
      case Op::F64Const:
        st_.push_back(Entry{Entry::Const, 0, ins.b});
        return;
      case Op::RefNull:
        st_.push_back(Entry{Entry::Const, 0, kNullRef});
        return;

      default:
        break;
    }

    const OpMap map = map_op(ins.opcode());
    switch (map.family) {
      case Family::Bin:
      case Family::Div: {
        if (!need(2)) return;
        const std::size_t x = st_.size() - 2, y = x + 1;
        const u32 dest = slot_of(x);
        u32 index;
        if (o_.fusion && map.has_imm && st_[y].k == Entry::Const && fits_imm(st_[y].value, map.wide)) {
          const u32 b = use(x);
          index = size();
          emit(static_cast<FOp>(static_cast<u16>(map.op) + 1), dest, b).set_imm(static_cast<u32>(st_[y].value));
        } else {
          const u32 b = use(x), c = use(y);
          index = size();
          emit(map.op, dest, b, c);
        }
        pop(2);
        push_in_place();
        mark_producer(index);
        return;
      }
      case Family::Un:
      case Family::Trunc: {
        if (!need(1)) return;
        const std::size_t x = st_.size() - 1;
        const u32 b = use(x);
        const u32 index = size();
        emit(map.op, slot_of(x), b);
        st_[x] = Entry{};
        mark_producer(index);
        return;
      }
      case Family::Load: {
        if (!need(1)) return;
        const std::size_t x = st_.size() - 1;
        const u32 b = use(x);
        const u32 index = size();
        emit(map.op, slot_of(x), b).set_imm(static_cast<u32>(ins.b));
        st_[x] = Entry{};
        mark_producer(index);
        return;
      }
      case Family::Store: {
        if (!need(2)) return;
        const std::size_t x = st_.size() - 2;
        const u32 a = use(x), b = use(x + 1);
        emit(map.op, a, b).set_imm(static_cast<u32>(ins.b));
        pop(2);
        return;
      }
      case Family::None:
        ok_ = false;  // classify_and_reach() sends everything else to the reference engine
        return;
    }
  }

  const Module& m_;
  const Code& c_;
  const FastOptions& o_;
  std::unordered_set<u32>& nofuse_;
  FastCode& out_;
  const u32 n_;
  u32 locals_ = 0;

  std::vector<Kind> kind_;
  std::vector<u8> reach_;
  std::vector<u8> target_;

  std::vector<Entry> st_;
  std::vector<Fixup> fixups_;
  bool ok_ = true;
  bool open_ = false;
  bool retry_local_ = false;
  u32 cur_ = 0;
  u32 seg_start_ = 0;
  u32 count_ = 0;
  u32 producer_ = 0;
  u32 producer_end_ = 0;  // producer_ is valid while this equals the code size
  u64 fallbacks_ = 0;
};

}  // namespace

std::unique_ptr<FastCode> translate_fast(const Module& module, const Code& code, const FastOptions& options,
                                         u64* fallback_instrs) {
  auto out = std::make_unique<FastCode>();
  // Source instructions whose compare-and-branch form did not reach its
  // target in 16 bits; each retry adds to the set, so this terminates.
  std::unordered_set<u32> nofuse;
  for (;;) {
    Translator tr(module, code, options, nofuse, *out);
    if (tr.run(fallback_instrs)) break;
  }
  if (!out->usable) {
    out->code.clear();
    out->src_of.clear();
    out->seg_start_of.clear();
    out->is_data.clear();
    out->entry_of.clear();
  }
  return out;
}

}  // namespace pendulum
