// The driver: starts invocations, services host calls, enforces step limits.
// This is the one place where the outside world enters an execution
// (docs/DESIGN.md section 9.1).
#pragma once

#include <optional>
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

// Performs the host call an engine stopped at (RunStatus::HostCall): calls
// the host function with the arguments on top of the stack, replaces them by
// the results and counts the step. `exit` is set if the host function ended
// the program instead. This is the live half of the one place where the
// outside world enters an execution; the replaying half is in
// src/debug/session.cpp.
Trap service_host_call(Store& store, Thread& thread, std::optional<u32>& exit);

// Evaluates a constant expression in the context of an instance.
Value eval_const(const Store& store, const Instance& instance, const ConstExpr& expr, ValType type);

// A 64-bit checksum of the canonical state: every memory, global, table and
// exception object of the store, which segments have been dropped and, if
// `thread` is given, the thread's step count, frames and live slots. Two engines stopped on the same step of
// the same execution give the same hash. `thread` must be at a canonical
// point, which a thread stopped by a step limit always is; after a trap on
// the fast engine pass null (docs/DESIGN.md section 4.3).
u64 hash_state(const Store& store, const Thread* thread);
// The same checksum over a block of bytes.
u64 checksum_bytes(const void* data, std::size_t size);

}  // namespace pendulum
