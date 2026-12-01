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

}  // namespace pendulum
