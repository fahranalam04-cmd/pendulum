// The driver: starts invocations, services host calls, enforces step limits.
// This is the one place where the outside world enters an execution
// (docs/DESIGN.md section 9.1).
#pragma once

#include <span>
#include <vector>

#include "runtime/store.h"
#include "runtime/thread.h"

namespace pendulum {

struct InvokeResult {
  Trap trap = Trap::None;
  std::vector<Value> values;  // the results, when trap == Trap::None and !exited
  // True if a host function ended the invocation (WASI proc_exit). Not a
  // trap: the program chose to stop. `values` is empty.
  bool exited = false;
  u32 exit_code = 0;
  u64 steps = 0;              // instructions completed by this invocation
};

// Calls function `func_addr` with `args` (which must match its parameter
// types) and runs it to completion. With a step limit, stops with
// Trap::FuelExhausted once that many instructions have completed.
InvokeResult invoke(Store& store, u32 func_addr, std::span<const Value> args,
                    u64 step_limit = kNoStepLimit);

// Evaluates a constant expression in the context of an instance.
Value eval_const(const Store& store, const Instance& instance, const ConstExpr& expr, ValType type);

// A 64-bit hash (FNV-1a) of the canonical state: every memory, global, table
// and exception object of the store and, if `thread` is given, the thread's
// step count, frames and live slots. Two engines stopped on the same step of
// the same execution give the same hash. `thread` must be at a canonical
// point, which a thread stopped by a step limit always is; after a trap on
// the fast engine pass null (docs/DESIGN.md section 4.3).
u64 hash_state(const Store& store, const Thread* thread);

}  // namespace pendulum
