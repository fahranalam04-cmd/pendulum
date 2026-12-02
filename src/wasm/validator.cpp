// Validation, and emission of the pre-decoded code the engines execute.
//
// The function validator is the algorithm from the specification's appendix
// ("Validation Algorithm"): a stack of operand types and a stack of control
// frames, with a bottom type standing for operands in unreachable code.
// Because that algorithm knows the operand height at every instruction, it is
// also the one place where control flow is resolved: every branch is emitted
// as (target instruction, slots carried, height to unwind to).
#include <algorithm>
#include <unordered_set>

#include "base/reader.h"
#include "wasm/instr_decoder.h"
#include "wasm/module.h"

namespace pendulum {

namespace {

[[noreturn]] void invalid(const char* message, std::size_t offset) {
  throw ModuleError(ErrorKind::Invalid, message, offset);
}

// Interned single-result block signatures, so a control frame can point at
// its types without owning storage.
constexpr ValType kSingles[] = {
    ValType::i32(),  ValType::i64(),     ValType::f32(),       ValType::f64(),
    ValType::v128(), ValType::funcref(), ValType::externref(), ValType::exnref(),
};

const ValType* single(ValType t, std::size_t offset) {
  for (const ValType& s : kSingles)
    if (s == t) return &s;
  invalid("unsupported block result type", offset);
}

using Types = std::span<const ValType>;

// Subtyping: identical types match, the bottom type matches anything, and a
// non-null reference may be used where a nullable one of the same heap type
// is expected.
bool matches(ValType actual, ValType expected) {
  if (actual.is_bot() || expected.is_bot() || actual == expected) return true;
  return actual.is_ref() && expected.is_ref() && actual.heap == expected.heap && expected.nullable;
}

u32 saturate_slots(u64 n) {
  return n > kMaxFrameSlots ? static_cast<u32>(kMaxFrameSlots + 1) : static_cast<u32>(n);
}

ValType addr_type(const Limits& l) { return l.is64 ? ValType::i64() : ValType::i32(); }

// ---------------------------------------------------------------------------
// Constant expressions
// ---------------------------------------------------------------------------

struct ConstContext {
  const Module& m;
  // Number of globals visible to global.get. WebAssembly 2.0 exposes only the
  // imported globals to constant expressions; 3.0 exposes every global that
  // is defined earlier.
  u32 visible_globals;
  std::vector<bool>* declared_funcs;
};

void validate_const_expr(const ConstContext& cx, const ConstExpr& e, ValType expected) {
  std::vector<ValType> stack;
  auto pop = [&](ValType want, std::size_t at) {
    if (stack.empty() || !matches(stack.back(), want)) invalid("type mismatch", at);
    stack.pop_back();
  };
  for (const Instr& ins : e.instrs) {
    switch (ins.opcode()) {
      case Op::I32Const: stack.push_back(ValType::i32()); break;
      case Op::I64Const: stack.push_back(ValType::i64()); break;
      case Op::F32Const: stack.push_back(ValType::f32()); break;
      case Op::F64Const: stack.push_back(ValType::f64()); break;
      case Op::V128Const: stack.push_back(ValType::v128()); break;
      case Op::RefNull: stack.push_back(ValType{ValType::Ref, true, ins.a}); break;
      case Op::RefFunc:
        if (ins.a >= cx.m.funcs.size()) invalid("unknown function", e.offset);
        if (cx.declared_funcs) (*cx.declared_funcs)[ins.a] = true;
        stack.push_back(ValType::funcref());
        break;
      case Op::GlobalGet:
        if (ins.a >= cx.visible_globals) invalid("unknown global", e.offset);
        if (cx.m.globals[ins.a].mut) invalid("constant expression required", e.offset);
        stack.push_back(cx.m.globals[ins.a].type);
        break;
      case Op::I32Add:
      case Op::I32Sub:
      case Op::I32Mul:
        pop(ValType::i32(), e.offset);
        pop(ValType::i32(), e.offset);
        stack.push_back(ValType::i32());
        break;
      case Op::I64Add:
      case Op::I64Sub:
      case Op::I64Mul:
        pop(ValType::i64(), e.offset);
        pop(ValType::i64(), e.offset);
        stack.push_back(ValType::i64());
        break;
      default: invalid("constant expression required", e.offset);
    }
  }
  if (stack.size() != 1 || !matches(stack[0], expected)) invalid("type mismatch", e.offset);
}

// ---------------------------------------------------------------------------
// Function bodies
// ---------------------------------------------------------------------------

inline constexpr u32 kNoFixup = 0xFFFF'FFFF;
inline constexpr u32 kPoolBit = 0x8000'0000;  // fixup refers to Code::branches

struct Ctrl {
  Op op = Op::Block;      // Block, Loop, If, Else (an if that has seen its else)
  const ValType* params = nullptr;
  u32 num_params = 0;
  const ValType* results = nullptr;
  u32 num_results = 0;
  std::size_t val_height = 0;  // operand-type stack height at entry, below the parameters
  u64 slot_height = 0;         // frame-relative slot height at entry, below the parameters
  bool unreachable = false;
  u32 start = 0;               // index of the block's own instruction
  u32 end_fixups = kNoFixup;   // chain of branches that must be pointed after the end
  i32 handler = -1;            // for try_table: index into Code::handlers

  Types param_types() const { return Types(params, num_params); }
  Types result_types() const { return Types(results, num_results); }
  // The types a branch to this frame's label carries.
  Types label_types() const { return op == Op::Loop ? param_types() : result_types(); }
};

class FuncValidator {
 public:
  FuncValidator(const Module& m, u32 defined_index, Code& code)
      : m_(m),
        f_(m.features),
        body_(m.bodies[defined_index]),
        type_(m.func_type(m.num_imported_funcs + defined_index)),
        code_(code) {}

  void run() {
    layout_locals();
    if (body_.size >= kPoolBit) invalid("function body too large", body_.offset);
    code_.instrs.reserve(body_.size / 2 + 1);
    code_.offsets.reserve(body_.size / 2 + 1);
    code_.heights.reserve(body_.size / 2 + 1);

    Ctrl fn;
    fn.op = Op::Block;
    fn.results = type_.results.data();
    fn.num_results = static_cast<u32>(type_.results.size());
    fn.slot_height = slot_height_;
    ctrls_.push_back(fn);

    Reader r(Bytes(m_.bytes.data() + body_.offset, body_.size), body_.offset);
    DecodedInstr d;
    while (!ctrls_.empty()) {
      decode_instr(r, f_, d);
      step(d);
    }
    if (!r.at_end()) invalid("operators remaining after end of function", r.offset());
    code_.max_slots = saturate_slots(max_height_);
  }

 private:
  // ---- locals ----
  void layout_locals() {
    u64 slot = 0;
    u32 index = 0;
    for (ValType t : type_.params) {
      code_.locals.push_back(LocalGroup{index, 1, t, slot});
      index += 1;
      slot += t.slots();
    }
    code_.param_slots = saturate_slots(slot);
    for (const LocalGroup& g : body_.locals) {
      // The decoder bounded the declared locals by 2^32-1; with parameters the
      // total may still not exceed the 32-bit index space.
      if (static_cast<u64>(index) + g.count > 0xFFFF'FFFFull) invalid("too many locals", body_.offset);
      code_.locals.push_back(LocalGroup{index, g.count, g.type, slot});
      index += g.count;
      slot += static_cast<u64>(g.count) * g.type.slots();
    }
    num_locals_ = index;
    code_.local_slots = saturate_slots(slot);
    code_.result_slots = saturate_slots(slot_count(type_.results));
    slot_height_ = slot;
    max_height_ = slot;
  }

  // Type and slot offset of local `index`.
  std::pair<ValType, u32> local(u32 index, std::size_t at) const {
    if (index >= num_locals_) invalid("unknown local", at);
    auto it = std::upper_bound(code_.locals.begin(), code_.locals.end(), index,
                               [](u32 i, const LocalGroup& g) { return i < g.first_index; });
    const LocalGroup& g = *(it - 1);
    const u64 slot = g.first_slot + static_cast<u64>(index - g.first_index) * g.type.slots();
    return {g.type, saturate_slots(slot)};
  }

  // ---- operand stack ----
  void push(ValType t) {
    vals_.push_back(t);
    slot_height_ += t.slots();
    if (slot_height_ > max_height_) max_height_ = slot_height_;
  }
  void push(Types ts) {
    for (ValType t : ts) push(t);
  }
  ValType pop() {
    Ctrl& c = ctrls_.back();
    if (vals_.size() == c.val_height) {
      if (c.unreachable) return ValType::bot();
      invalid("type mismatch", at_);
    }
    const ValType t = vals_.back();
    vals_.pop_back();
    slot_height_ -= t.slots();
    return t;
  }
  ValType pop(ValType expected) {
    const ValType t = pop();
    if (!matches(t, expected)) invalid("type mismatch", at_);
    return t;
  }
  void pop(Types ts) {
    for (std::size_t i = ts.size(); i-- > 0;) pop(ts[i]);
  }
  void set_unreachable() {
    Ctrl& c = ctrls_.back();
    vals_.resize(c.val_height);
    slot_height_ = c.slot_height;
    c.unreachable = true;
  }

  // ---- control stack ----
  void push_ctrl(Op op, const DecodedInstr& d, u32 start) {
    Ctrl c;
    c.op = op;
    resolve_block(d, c);
    pop(c.param_types());
    c.val_height = vals_.size();
    c.slot_height = slot_height_;
    c.start = start;
    ctrls_.push_back(c);
    push(c.param_types());
  }

  void resolve_block(const DecodedInstr& d, Ctrl& c) const {
    switch (d.block.kind) {
      case BlockType::Kind::Empty: break;
      case BlockType::Kind::Value:
        c.results = single(d.block.value, d.offset);
        c.num_results = 1;
        break;
      case BlockType::Kind::TypeIndex: {
        if (d.block.type_index >= m_.types.size()) invalid("unknown type", d.offset);
        const FuncType& t = m_.types[d.block.type_index];
        c.params = t.params.data();
        c.num_params = static_cast<u32>(t.params.size());
        c.results = t.results.data();
        c.num_results = static_cast<u32>(t.results.size());
        break;
      }
    }
  }

  Ctrl& label(u32 depth) {
    if (depth >= ctrls_.size()) invalid("unknown label", at_);
    return ctrls_[ctrls_.size() - 1 - depth];
  }

  // ---- emission ----
  Instr& emit(Op op) {
    code_.instrs.emplace_back();
    code_.offsets.push_back(static_cast<u32>(at_));
    code_.heights.push_back(height_before_);
    Instr& ins = code_.instrs.back();
    ins.op = static_cast<u16>(op);
    return ins;
  }
  u32 here() const { return static_cast<u32>(code_.instrs.size()); }

  // Resolves a branch to `c`. Backward branches (loops) and branches to the
  // function label have a known target; forward branches are chained through
  // the target field until the block's end is reached.
  BranchTarget branch_to(Ctrl& c, u32 fixup_ref) {
    BranchTarget bt;
    bt.arity = saturate_slots(slot_count_of(c.label_types()));
    bt.height = saturate_slots(c.slot_height);
    if (c.op == Op::Loop) {
      bt.target = c.start;
    } else {
      bt.target = c.end_fixups;
      c.end_fixups = fixup_ref;
    }
    return bt;
  }

  static u64 slot_count_of(Types ts) {
    u64 n = 0;
    for (ValType t : ts) n += t.slots();
    return n;
  }

  void patch(u32 head, u32 target) {
    while (head != kNoFixup) {
      u32 next;
      if (head & kPoolBit) {
        BranchTarget& bt = code_.branches[head & ~kPoolBit];
        next = bt.target;
        bt.target = target;
      } else {
        Instr& ins = code_.instrs[head];
        next = ins.a;
        ins.a = target;
      }
      head = next;
    }
  }

  void emit_branch(Op op, Ctrl& c) {
    const u32 index = here();
    Instr& ins = emit(op);
    const BranchTarget bt = branch_to(c, index);
    ins.a = bt.target;
    ins.b = (static_cast<u64>(bt.height) << 32) | bt.arity;
  }

  // ---- checks shared by several instructions ----
  const MemType& memory(u32 index) const {
    if (index >= m_.memories.size()) invalid("unknown memory", at_);
    return m_.memories[index];
  }
  const TableType& table(u32 index) const {
    if (index >= m_.tables.size()) invalid("unknown table", at_);
    return m_.tables[index];
  }
  const FuncType& func_type_at(u32 type_index) const {
    if (type_index >= m_.types.size()) invalid("unknown type", at_);
    return m_.types[type_index];
  }
  void require_data_count(u32 index) const {
    if (!m_.data_count) invalid("data count section required", at_);
    if (index >= *m_.data_count) invalid("unknown data segment", at_);
  }

  // ---- one instruction ----
  void step(const DecodedInstr& d) {
    at_ = d.offset;
    height_before_ = ctrls_.back().unreachable ? kUnreachableHeight : saturate_slots(slot_height_);
    const OpInfo& info = op_info(d.op);
    if (info.sig[0] != '*') {
      simple(d, info);
      return;
    }
    switch (d.op) {
      case Op::Unreachable:
        emit(d.op);
        set_unreachable();
        break;

      case Op::Block:
      case Op::Loop: {
        const u32 index = here();
        emit(d.op);
        push_ctrl(d.op, d, index);
        break;
      }
      case Op::If: {
        pop(ValType::i32());
        const u32 index = here();
        emit(d.op);  // `a` is patched at the else or the end
        push_ctrl(Op::If, d, index);
        break;
      }
      case Op::Else: {
        Ctrl& c = ctrls_.back();
        if (c.op != Op::If) invalid("else without matching if", at_);
        pop(c.result_types());
        if (vals_.size() != c.val_height) invalid("type mismatch", at_);
        // Falling out of the "then" arm jumps past the end.
        const u32 index = here();
        Instr& ins = emit(Op::Else);
        ins.a = c.end_fixups;
        c.end_fixups = index;
        // A false condition continues just after the else.
        code_.instrs[c.start].a = here();
        c.op = Op::Else;
        c.unreachable = false;
        slot_height_ = c.slot_height;
        push(c.param_types());
        break;
      }
      case Op::End: {
        Ctrl c = ctrls_.back();
        pop(c.result_types());
        if (vals_.size() != c.val_height) invalid("type mismatch", at_);
        ctrls_.pop_back();
        if (ctrls_.empty()) {
          // The function's own label: branches to it land on this instruction,
          // so it has a height even when the code just before it is dead.
          const u32 index = here();
          height_before_ = saturate_slots(c.slot_height + slot_count_of(c.result_types()));
          emit(Op::FuncEnd);
          patch(c.end_fixups, index);
          break;
        }
        if (c.op == Op::If) {
          // No else arm: the block must leave its parameters as its results.
          if (!std::equal(c.params, c.params + c.num_params, c.results, c.results + c.num_results))
            invalid("type mismatch", at_);
          code_.instrs[c.start].a = here() + 1;
        }
        if (c.handler >= 0) code_.handlers[static_cast<u32>(c.handler)].end = here();
        emit(Op::End);
        patch(c.end_fixups, here());
        slot_height_ = c.slot_height;
        push(c.result_types());
        break;
      }

      case Op::TryTable: {
        // Catch labels are resolved in the context outside the try_table.
        const u32 index = here();
        emit(Op::TryTable);
        Handler h;
        h.begin = index;
        h.first_catch = static_cast<u32>(code_.catches.size());
        h.num_catches = static_cast<u32>(d.catches.size());
        std::vector<ValType> carried;
        for (const CatchClause& cc : d.catches) {
          carried.clear();
          const bool with_ref = static_cast<u8>(cc.kind) & 1;
          const bool all = static_cast<u8>(cc.kind) & 2;
          if (!all) {
            if (cc.tag >= m_.tags.size()) invalid("unknown tag", at_);
            const FuncType& tt = m_.types[m_.tags[cc.tag]];
            carried = tt.params;
          }
          if (with_ref) carried.push_back(ValType{ValType::Ref, false, kHeapExn});
          Ctrl& target = label(cc.label);
          const Types want = target.label_types();
          if (want.size() != carried.size()) invalid("type mismatch", at_);
          for (std::size_t i = 0; i < want.size(); ++i)
            if (!matches(carried[i], want[i])) invalid("type mismatch", at_);
          if (code_.branches.size() >= kPoolBit) invalid("too many branch targets", at_);
          const u32 branch = static_cast<u32>(code_.branches.size());
          code_.branches.push_back(branch_to(target, kPoolBit | branch));
          code_.catches.push_back(CatchEntry{static_cast<u8>(cc.kind), cc.tag, branch});
        }
        const i32 handler = static_cast<i32>(code_.handlers.size());
        code_.handlers.push_back(h);
        push_ctrl(Op::Block, d, index);
        ctrls_.back().handler = handler;
        break;
      }
      case Op::Throw: {
        if (d.index >= m_.tags.size()) invalid("unknown tag", at_);
        pop(Types(m_.types[m_.tags[d.index]].params));
        emit(Op::Throw).a = d.index;
        set_unreachable();
        break;
      }
      case Op::ThrowRef:
        pop(ValType::exnref());
        emit(Op::ThrowRef);
        set_unreachable();
        break;

      case Op::Br: {
        Ctrl& c = label(d.index);
        pop(c.label_types());
        emit_branch(Op::Br, c);
        set_unreachable();
        break;
      }
      case Op::BrIf: {
        pop(ValType::i32());
        Ctrl& c = label(d.index);
        pop(c.label_types());
        emit_branch(Op::BrIf, c);
        push(c.label_types());
        break;
      }
      case Op::BrTable: {
        pop(ValType::i32());
        const u32 default_depth = d.labels.back();
        const std::size_t arity = label(default_depth).label_types().size();
        const u32 first = static_cast<u32>(code_.branches.size());
        if (first + d.labels.size() >= kPoolBit) invalid("too many branch targets", at_);
        Instr& ins = emit(Op::BrTable);
        ins.a = first;
        ins.b = d.labels.size();
        std::vector<ValType> popped;
        for (std::size_t i = 0; i < d.labels.size(); ++i) {
          Ctrl& c = label(d.labels[i]);
          const Types ts = c.label_types();
          if (ts.size() != arity) invalid("type mismatch", at_);
          // Check the operands against this label, then put back exactly what
          // was there (which may be the bottom type in unreachable code).
          popped.clear();
          for (std::size_t k = ts.size(); k-- > 0;) popped.push_back(pop(ts[k]));
          for (std::size_t k = popped.size(); k-- > 0;) push(popped[k]);
          const u32 ref = kPoolBit | static_cast<u32>(code_.branches.size());
          code_.branches.push_back(branch_to(c, ref));
        }
        pop(label(default_depth).label_types());
        set_unreachable();
        break;
      }
      case Op::Return:
        pop(Types(type_.results));
        emit(Op::Return);
        set_unreachable();
        break;

      case Op::Call:
      case Op::ReturnCall: {
        if (d.index >= m_.funcs.size()) invalid("unknown function", at_);
        const FuncType& t = m_.func_type(d.index);
        pop(Types(t.params));
        emit(d.op).a = d.index;
        if (d.op == Op::Call) {
          push(Types(t.results));
        } else {
          if (t.results != type_.results) invalid("type mismatch", at_);
          set_unreachable();
        }
        break;
      }
      case Op::CallIndirect:
      case Op::ReturnCallIndirect: {
        const TableType& tt = table(d.index2);
        if (tt.elem != ValType::funcref()) invalid("type mismatch", at_);
        const FuncType& t = func_type_at(d.index);
        pop(addr_type(tt.limits));
        pop(Types(t.params));
        Instr& ins = emit(d.op);
        ins.a = d.index;
        ins.b = d.index2;
        if (d.op == Op::CallIndirect) {
          push(Types(t.results));
        } else {
          if (t.results != type_.results) invalid("type mismatch", at_);
          set_unreachable();
        }
        break;
      }

      case Op::Drop: {
        const ValType t = pop();
        emit(Op::Drop).a = t.slots();
        break;
      }
      case Op::Select: {
        pop(ValType::i32());
        const ValType t1 = pop();
        const ValType t2 = pop();
        auto ok = [](ValType t) { return t.is_num() || t.is_vec() || t.is_bot(); };
        if (!ok(t1) || !ok(t2)) invalid("type mismatch", at_);
        if (!t1.is_bot() && !t2.is_bot() && t1 != t2) invalid("type mismatch", at_);
        const ValType t = t1.is_bot() ? t2 : t1;
        emit(Op::Select).a = t.slots();
        push(t);
        break;
      }
      case Op::SelectT: {
        if (d.types.size() != 1) invalid("invalid result arity", at_);
        const ValType t = d.types[0];
        pop(ValType::i32());
        pop(t);
        pop(t);
        emit(Op::SelectT).a = t.slots();
        push(t);
        break;
      }

      case Op::LocalGet:
      case Op::LocalSet:
      case Op::LocalTee: {
        const auto [t, slot] = local(d.index, at_);
        if (d.op != Op::LocalGet) pop(t);
        Instr& ins = emit(d.op);
        ins.a = slot;
        ins.b = t.slots();
        if (d.op != Op::LocalSet) push(t);
        break;
      }
      case Op::GlobalGet:
      case Op::GlobalSet: {
        if (d.index >= m_.globals.size()) invalid("unknown global", at_);
        const GlobalType& g = m_.globals[d.index];
        if (d.op == Op::GlobalSet) {
          if (!g.mut) invalid("global is immutable", at_);
          pop(g.type);
        }
        Instr& ins = emit(d.op);
        ins.a = d.index;
        ins.b = g.type.slots();
        if (d.op == Op::GlobalGet) push(g.type);
        break;
      }

      case Op::TableGet: {
        const TableType& tt = table(d.index);
        pop(addr_type(tt.limits));
        emit(d.op).a = d.index;
        push(tt.elem);
        break;
      }
      case Op::TableSet: {
        const TableType& tt = table(d.index);
        pop(tt.elem);
        pop(addr_type(tt.limits));
        emit(d.op).a = d.index;
        break;
      }
      case Op::TableGrow: {
        const TableType& tt = table(d.index);
        pop(addr_type(tt.limits));
        pop(tt.elem);
        emit(d.op).a = d.index;
        push(addr_type(tt.limits));
        break;
      }
      case Op::TableSize: {
        const TableType& tt = table(d.index);
        emit(d.op).a = d.index;
        push(addr_type(tt.limits));
        break;
      }
      case Op::TableFill: {
        const TableType& tt = table(d.index);
        pop(addr_type(tt.limits));
        pop(tt.elem);
        pop(addr_type(tt.limits));
        emit(d.op).a = d.index;
        break;
      }
      case Op::TableInit: {
        const TableType& tt = table(d.index2);
        if (d.index >= m_.elems.size()) invalid("unknown elem segment", at_);
        if (m_.elems[d.index].type != tt.elem) invalid("type mismatch", at_);
        pop(ValType::i32());
        pop(ValType::i32());
        pop(addr_type(tt.limits));
        Instr& ins = emit(d.op);
        ins.a = d.index;
        ins.b = d.index2;
        break;
      }
      case Op::ElemDrop:
        if (d.index >= m_.elems.size()) invalid("unknown elem segment", at_);
        emit(d.op).a = d.index;
        break;
      case Op::TableCopy: {
        const TableType& dst = table(d.index);
        const TableType& src = table(d.index2);
        if (dst.elem != src.elem) invalid("type mismatch", at_);
        // The length has the narrower of the two address types.
        pop(dst.limits.is64 && src.limits.is64 ? ValType::i64() : ValType::i32());
        pop(addr_type(src.limits));
        pop(addr_type(dst.limits));
        Instr& ins = emit(d.op);
        ins.a = d.index;
        ins.b = d.index2;
        break;
      }

      case Op::MemoryInit: {
        const MemType& mt = memory(d.index2);
        require_data_count(d.index);
        pop(ValType::i32());
        pop(ValType::i32());
        pop(addr_type(mt.limits));
        Instr& ins = emit(d.op);
        ins.a = d.index;
        ins.b = d.index2;
        break;
      }
      case Op::DataDrop:
        require_data_count(d.index);
        emit(d.op).a = d.index;
        break;
      case Op::MemoryCopy: {
        const MemType& dst = memory(d.index);
        const MemType& src = memory(d.index2);
        pop(dst.limits.is64 && src.limits.is64 ? ValType::i64() : ValType::i32());
        pop(addr_type(src.limits));
        pop(addr_type(dst.limits));
        Instr& ins = emit(d.op);
        ins.a = d.index;
        ins.b = d.index2;
        break;
      }

      case Op::RefNull:
        emit(d.op);
        push(ValType{ValType::Ref, true, d.index});
        break;
      case Op::RefIsNull: {
        const ValType t = pop();
        if (!t.is_ref() && !t.is_bot()) invalid("type mismatch", at_);
        emit(d.op);
        push(ValType::i32());
        break;
      }
      case Op::RefFunc:
        if (d.index >= m_.funcs.size()) invalid("unknown function", at_);
        if (!m_.declared_funcs[d.index]) invalid("undeclared function reference", at_);
        emit(d.op).a = d.index;
        push(ValType::funcref());
        break;

      default: invalid("instruction not supported", at_);
    }
  }

  // Instructions whose typing is fully described by their table signature.
  void simple(const DecodedInstr& d, const OpInfo& info) {
    Instr& ins = emit(d.op);
    ValType address = ValType::i32();
    switch (info.imm) {
      case ImmKind::None: break;
      case ImmKind::Mem:
      case ImmKind::MemLane: {
        const MemType& mt = memory(d.index);
        address = addr_type(mt.limits);
        const u32 natural = info.arg;
        if (d.align > natural) invalid("alignment must not be larger than natural", at_);
        if (!mt.limits.is64 && d.value > 0xFFFF'FFFFull) invalid("offset out of range", at_);
        ins.a = d.index;
        ins.b = d.value;
        if (info.imm == ImmKind::MemLane) {
          if (d.lane >= (16u >> natural)) invalid("invalid lane index", at_);
          ins.x = d.lane;
        }
        break;
      }
      case ImmKind::MemIdx:
        address = addr_type(memory(d.index).limits);
        ins.a = d.index;
        break;
      case ImmKind::I32:
      case ImmKind::I64:
      case ImmKind::F32:
      case ImmKind::F64:
        ins.b = d.value;
        break;
      case ImmKind::V128:
        ins.a = static_cast<u32>(code_.v128s.size());
        code_.v128s.push_back(d.v128);
        break;
      case ImmKind::Shuffle:
        for (u8 lane : d.v128.bytes)
          if (lane >= 32) invalid("invalid lane index", at_);
        ins.a = static_cast<u32>(code_.v128s.size());
        code_.v128s.push_back(d.v128);
        break;
      case ImmKind::Lane:
        if (d.lane >= info.arg) invalid("invalid lane index", at_);
        ins.x = d.lane;
        break;
      default: invalid("instruction not supported", at_);
    }

    auto type_of = [&](char c) {
      switch (c) {
        case 'i': return ValType::i32();
        case 'l': return ValType::i64();
        case 'f': return ValType::f32();
        case 'd': return ValType::f64();
        case 'v': return ValType::v128();
        default: return address;  // 'a'
      }
    };
    const char* colon = info.sig;
    while (*colon != ':') ++colon;
    for (const char* p = colon; p-- > info.sig;) pop(type_of(*p));
    for (const char* p = colon + 1; *p; ++p) push(type_of(*p));
  }

  const Module& m_;
  const Features& f_;
  const FuncBody& body_;
  const FuncType& type_;
  Code& code_;

  std::vector<ValType> vals_;
  std::vector<Ctrl> ctrls_;
  u64 slot_height_ = 0;  // frame-relative height of the operand stack top
  u64 max_height_ = 0;
  u32 num_locals_ = 0;
  u32 height_before_ = 0;  // operand height before the instruction being validated
  std::size_t at_ = 0;  // offset of the instruction being validated
};

void check_limits(const Limits& l, u64 bound, const char* too_large, std::size_t at = 0) {
  if (l.min > bound) invalid(too_large, at);
  if (l.has_max) {
    if (l.max > bound) invalid(too_large, at);
    if (l.min > l.max) invalid("size minimum must not be greater than maximum", at);
  }
}

}  // namespace

void validate_module(Module& m) {
  const Features& f = m.features;

  for (u32 type_index : m.funcs)
    if (type_index >= m.types.size()) invalid("unknown type", 0);

  for (const TableType& t : m.tables)
    check_limits(t.limits, t.limits.is64 ? ~0ull : 0xFFFF'FFFFull, "table size must be at most 2^32-1");

  if (m.memories.size() > 1 && !f.multi_memory) invalid("multiple memories", 0);
  for (const MemType& mt : m.memories)
    check_limits(mt.limits, mt.limits.is64 ? (1ull << 48) : 65536,
                 "memory size must be at most 65536 pages (4GiB)");

  for (u32 type_index : m.tags) {
    if (type_index >= m.types.size()) invalid("unknown type", 0);
    if (!m.types[type_index].results.empty()) invalid("non-empty tag result type", 0);
  }

  m.declared_funcs.assign(m.funcs.size(), false);

  // Constant expressions. In WebAssembly 2.0 they may only read imported
  // globals; with the 3.0 rules, a global initialiser may read any earlier
  // global and segments may read any global.
  const bool later_globals = f.extended_const;
  for (std::size_t i = 0; i < m.global_inits.size(); ++i) {
    const u32 global_index = m.num_imported_globals + static_cast<u32>(i);
    ConstContext cx{m, later_globals ? global_index : m.num_imported_globals, &m.declared_funcs};
    validate_const_expr(cx, m.global_inits[i], m.globals[global_index].type);
  }
  ConstContext cx{m, later_globals ? static_cast<u32>(m.globals.size()) : m.num_imported_globals,
                  &m.declared_funcs};

  // Tables come before globals in a module's context, so a table initialiser
  // may read imported globals only.
  for (std::size_t i = 0; i < m.table_inits.size(); ++i) {
    if (m.table_inits[i].instrs.empty()) continue;
    ConstContext table_cx{m, m.num_imported_globals, &m.declared_funcs};
    validate_const_expr(table_cx, m.table_inits[i], m.tables[m.num_imported_tables + i].elem);
  }

  std::unordered_set<std::string_view> names;
  for (const Export& e : m.exports) {
    if (!names.insert(e.name).second) invalid("duplicate export name", 0);
    switch (e.kind) {
      case ExternKind::Func:
        if (e.index >= m.funcs.size()) invalid("unknown function", 0);
        m.declared_funcs[e.index] = true;
        break;
      case ExternKind::Table:
        if (e.index >= m.tables.size()) invalid("unknown table", 0);
        break;
      case ExternKind::Memory:
        if (e.index >= m.memories.size()) invalid("unknown memory", 0);
        break;
      case ExternKind::Global:
        if (e.index >= m.globals.size()) invalid("unknown global", 0);
        break;
      case ExternKind::Tag:
        if (e.index >= m.tags.size()) invalid("unknown tag", 0);
        break;
    }
  }

  if (m.start) {
    if (*m.start >= m.funcs.size()) invalid("unknown function", 0);
    const FuncType& t = m.func_type(*m.start);
    if (!t.params.empty() || !t.results.empty()) invalid("start function", 0);
  }

  for (const ElemSegment& seg : m.elems) {
    for (const ConstExpr& item : seg.items) validate_const_expr(cx, item, seg.type);
    if (seg.mode == ElemSegment::Mode::Active) {
      if (seg.table >= m.tables.size()) invalid("unknown table", seg.offset.offset);
      const TableType& tt = m.tables[seg.table];
      if (tt.elem != seg.type) invalid("type mismatch", seg.offset.offset);
      validate_const_expr(cx, seg.offset, addr_type(tt.limits));
    }
  }

  for (const DataSegment& seg : m.datas) {
    if (seg.mode == DataSegment::Mode::Active) {
      if (seg.memory >= m.memories.size()) invalid("unknown memory", seg.offset.offset);
      validate_const_expr(cx, seg.offset, addr_type(m.memories[seg.memory].limits));
    }
  }

  m.code.clear();
  m.code.resize(m.bodies.size());
  for (u32 i = 0; i < m.bodies.size(); ++i) FuncValidator(m, i, m.code[i]).run();
  m.validated = true;
}

}  // namespace pendulum
