#include "runtime/exec.h"

#include "runtime/fast.h"

#include <algorithm>
#include <bit>
#include <new>
#include <optional>

namespace pendulum {

namespace {

// Copies typed values into slots; returns the number of slots written.
u32 write_values(u64* slots, std::span<const Value> values) {
  u32 n = 0;
  for (const Value& v : values) {
    slots[n++] = v.lo;
    if (v.type.kind == ValType::V128) slots[n++] = v.hi;
  }
  return n;
}

void read_values(const u64* slots, const std::vector<ValType>& types, std::vector<Value>& out) {
  out.clear();
  u32 n = 0;
  for (ValType t : types) {
    Value v;
    v.type = t;
    v.lo = slots[n++];
    if (t.kind == ValType::V128) v.hi = slots[n++];
    out.push_back(v);
  }
}

// `exit`, if the host function asked to end the invocation, receives the code.
Trap call_host(Store& store, const FuncInst& f, Instance* caller, std::span<const Value> args,
               std::vector<Value>& results, std::optional<u32>& exit) {
  results.clear();
  for (ValType t : f.type->results) results.push_back(Value{t, 0, 0});
  HostContext cx{store, caller};
  const Trap trap = (*f.host)(cx, args, results);
  if (trap != Trap::None) return trap;
  if (cx.exit) {
    exit = cx.exit_code;
    return Trap::None;
  }
  // Keep slots canonical whatever the host wrote: 32-bit values zero-extended.
  for (std::size_t i = 0; i < results.size(); ++i) {
    results[i].type = f.type->results[i];
    if (results[i].type.kind == ValType::I32 || results[i].type.kind == ValType::F32)
      results[i].lo &= 0xFFFF'FFFFull;
  }
  return Trap::None;
}

}  // namespace

// Performs the host call an engine stopped at. The arguments are the top
// slots; the results replace them. Completing the call is one step.
Trap service_host_call(Store& store, Thread& t, std::optional<u32>& exit) {
  const FuncInst f = store.funcs[t.pending_host];  // a copy: the host may instantiate modules
  u64* slots = t.slots.get();
  const u32 base = t.sp - f.param_slots;
  if (static_cast<u64>(base) + f.result_slots > t.slot_cap) return Trap::StackExhausted;
  std::vector<Value> args, results;
  read_values(slots + base, f.type->params, args);
  if (const Trap trap = call_host(store, f, t.pending_host_caller, args, results, exit); trap != Trap::None)
    return trap;
  if (exit) return Trap::None;  // the thread stays as it was at the call
  t.sp = base + write_values(slots + base, results);
  t.steps += 1;
  if (!t.pending_host_tail) t.frames.back().pc += 1;
  return Trap::None;
}

InvokeResult invoke(Store& store, u32 func_addr, std::span<const Value> args, u64 step_limit) {
  InvokeResult out;
  const FuncInst f = store.funcs[func_addr];  // a copy: the store may grow while this runs

  // The arguments must be exactly the function's parameter types: the engine
  // itself runs without type checks.
  bool args_ok = args.size() == f.type->params.size();
  for (std::size_t i = 0; args_ok && i < args.size(); ++i) args_ok = args[i].type == f.type->params[i];
  if (!args_ok) {
    out.trap = Trap::HostError;
    return out;
  }

  std::optional<u32> exit;
  if (f.is_host()) {
    out.trap = call_host(store, f, nullptr, args, out.values, exit);
    if (exit) {
      out.exited = true;
      out.exit_code = *exit;
      out.values.clear();
    }
    return out;
  }

  // The store's main thread serves top-level invocations. An invocation made
  // by a host function while another is running gets its own thread, up to a
  // nesting limit, so that host recursion cannot overflow the host stack.
  if (store.invoke_depth >= store.limits.max_host_reentry) {
    out.trap = Trap::StackExhausted;
    return out;
  }
  std::unique_ptr<Thread> nested;
  Thread* t;
  try {
    if (store.invoke_depth == 0) {
      if (!store.main_thread) store.main_thread = std::make_unique<Thread>(store.limits);
      t = store.main_thread.get();
    } else {
      nested = std::make_unique<Thread>(store.limits);
      t = nested.get();
    }
  } catch (const std::bad_alloc&) {
    out.trap = Trap::ResourceLimit;  // the host cannot provide the configured stack
    return out;
  }
  t->reset();
  ++store.invoke_depth;
  ++store.invoke_count;

  if (static_cast<u64>(f.param_slots) > t->slot_cap) {
    out.trap = Trap::StackExhausted;
  } else {
    t->sp = write_values(t->slots.get(), args);
    out.trap = enter_function(store, *t, func_addr);
  }
  while (out.trap == Trap::None) {
    const RunResult r = run_engine(store, *t, step_limit);
    if (r.status == RunStatus::Finished) break;
    if (r.status == RunStatus::Trapped) {
      out.trap = r.trap;
    } else if (r.status == RunStatus::Paused) {
      out.trap = Trap::FuelExhausted;
    } else if (r.status == RunStatus::Break) {
      out.trap = Trap::HostError;  // breakpoints belong to a debug session, not to a plain invocation
    } else {  // HostCall
      out.trap = service_host_call(store, *t, exit);
      if (exit) break;
      if (out.trap == Trap::None && t->frames.empty()) break;  // a tail call from the entry function
    }
  }
  if (exit) {
    out.exited = true;
    out.exit_code = *exit;
  } else if (out.trap == Trap::None) {
    read_values(t->slots.get(), f.type->results, out.values);
  }
  out.steps = t->steps;
  --store.invoke_depth;
  return out;
}

namespace {

// Eight bytes at a time: memories are tens of megabytes and the state is
// hashed a thousand times per recorded run. Each word is mixed in with a
// multiplication and a rotation, so position matters and a changed bit
// changes the result; it is a checksum, not a cryptographic hash.
struct Checksum {
  u64 h = 0x9E3779B97F4A7C15ull;
  void word(u64 v) { h = std::rotl((h ^ v) * 0xFF51AFD7ED558CCDull, 29) + 0x2545F4914F6CDD1Dull; }
  void bytes(const void* p, std::size_t n) {
    const u8* b = static_cast<const u8*>(p);
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
      u64 v;
      std::memcpy(&v, b + i, 8);
      word(v);
    }
    if (i < n) {
      u64 v = 0;
      std::memcpy(&v, b + i, n - i);
      word(v);
    }
    word(n);
  }
};

}  // namespace

u64 checksum_bytes(const void* data, std::size_t size) {
  Checksum c;
  c.bytes(data, size);
  return c.h;
}

u64 hash_state(const Store& store, const Thread* thread) {
  Checksum c;
  auto word = [&c](u64 v) { c.word(v); };
  auto bytes = [&c](const void* p, std::size_t n) { c.bytes(p, n); };
  word(store.memories.size());
  for (const auto& m : store.memories) {
    word(m->size());
    bytes(m->data(), static_cast<std::size_t>(m->size()));
  }
  word(store.globals.size());
  for (const Global& g : store.globals) {
    word(g.lo);
    word(g.type.type.kind == ValType::V128 ? g.hi : 0);
  }
  word(store.tables.size());
  for (const Table& t : store.tables) bytes(t.elems.data(), t.elems.size() * sizeof(u64));
  word(store.exns.size());
  for (const ExnObject& e : store.exns) {
    word(e.tag);
    bytes(e.payload.data(), e.payload.size() * sizeof(u64));
  }
  for (const auto& inst : store.instances) {
    for (const ElemInst& e : inst->elems) word(e.refs.size());
    for (const DataInst& d : inst->datas) word(d.size);
  }
  if (thread) {
    word(thread->steps);
    word(thread->frames.size());
    for (const Frame& f : thread->frames) {
      word(f.func);
      word(f.pc);
      word(f.base);
    }
    bytes(thread->slots.get(), thread->sp * sizeof(u64));
  }
  return c.h;
}

Value eval_const(const Store& store, const Instance& instance, const ConstExpr& expr, ValType type) {
  // Validation guarantees the expression is well typed and leaves one value.
  struct Slot {
    u64 lo = 0, hi = 0;
  };
  std::vector<Slot> stack;
  for (const Instr& ins : expr.instrs) {
    switch (ins.opcode()) {
      case Op::I32Const:
      case Op::I64Const:
      case Op::F32Const:
      case Op::F64Const:
        stack.push_back({ins.b, 0});
        break;
      case Op::V128Const: {
        const Value v = Value::v128(expr.v128s[ins.a]);
        stack.push_back({v.lo, v.hi});
        break;
      }
      case Op::RefNull: stack.push_back({kNullRef, 0}); break;
      case Op::RefFunc: stack.push_back({static_cast<u64>(instance.funcs[ins.a]) + 1, 0}); break;
      case Op::GlobalGet: {
        const Global& g = store.globals[instance.globals[ins.a]];
        stack.push_back({g.lo, g.hi});
        break;
      }
      case Op::I32Add:
      case Op::I32Sub:
      case Op::I32Mul: {
        const u32 b = static_cast<u32>(stack.back().lo);
        stack.pop_back();
        const u32 a = static_cast<u32>(stack.back().lo);
        const Op op = ins.opcode();
        stack.back().lo = op == Op::I32Add ? a + b : op == Op::I32Sub ? a - b : a * b;
        break;
      }
      case Op::I64Add:
      case Op::I64Sub:
      case Op::I64Mul: {
        const u64 b = stack.back().lo;
        stack.pop_back();
        const u64 a = stack.back().lo;
        const Op op = ins.opcode();
        stack.back().lo = op == Op::I64Add ? a + b : op == Op::I64Sub ? a - b : a * b;
        break;
      }
      default: break;  // unreachable after validation
    }
  }
  Value v;
  v.type = type;
  if (!stack.empty()) {
    v.lo = stack.back().lo;
    v.hi = stack.back().hi;
  }
  return v;
}

}  // namespace pendulum
