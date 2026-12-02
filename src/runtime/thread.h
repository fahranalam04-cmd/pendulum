// A thread of execution: the second half of the mutable state (the store is
// the first). See docs/DESIGN.md section 3.1 for why it has this shape.
#pragma once

#include <memory>
#include <vector>

#include "base/common.h"
#include "runtime/store.h"

namespace pendulum {

// One activation. Plain data: indices only, so the frame stack can be copied.
struct Frame {
  u32 func = 0;  // store address of the function
  u32 pc = 0;    // index of the next instruction to execute in that function
  u32 base = 0;  // slot index of the frame's first local
};

class Thread {
 public:
  explicit Thread(const StoreLimits& limits)
      : slots(new u64[limits.max_slots]), slot_cap(limits.max_slots), max_frames(limits.max_frames) {
    frames.reserve(max_frames);
  }

  void reset() {
    frames.clear();
    sp = 0;
    steps = 0;
    yield_depth = 0;
  }

  // One contiguous value stack for all frames. A frame's slots are
  // [parameters][other locals][operands]; the callee's frame begins at the
  // caller's first argument slot.
  std::unique_ptr<u64[]> slots;
  u32 slot_cap;
  u32 sp = 0;  // index of the first free slot

  std::vector<Frame> frames;
  u32 max_frames;

  // Number of instructions completed (docs/DESIGN.md section 4.1).
  u64 steps = 0;

  // When non-zero, the reference engine stops with RunStatus::Yielded as soon
  // as a return or a caught exception leaves this many frames or fewer. The
  // driver uses it to run one function on the reference engine and take over
  // again when that function is done. Not part of the canonical state.
  u32 yield_depth = 0;

  // Set when an engine returns RunStatus::HostCall. The host function's
  // arguments are the top slots of the stack. For an ordinary call the
  // calling frame's pc still points at the call instruction and the driver
  // advances it; for a tail call the calling frame is already gone.
  u32 pending_host = 0;
  bool pending_host_tail = false;
  Instance* pending_host_caller = nullptr;
};

enum class RunStatus : u8 {
  Finished,  // the outermost frame returned; results are at slots[0..)
  Trapped,
  Paused,    // steps == step_limit; resumable
  HostCall,  // the driver must service thread.pending_host, then resume
  // Internal to the engines and the driver (run_engine); never returned to
  // an embedder:
  Yielded,      // the reference engine returned to Thread::yield_depth
  Reenter,      // the fast engine stopped at a canonical point; pick an engine again
  NeedPrecise,  // the step limit falls inside the next segment; finish on the reference engine
};

struct RunResult {
  RunStatus status = RunStatus::Finished;
  Trap trap = Trap::None;
};

inline constexpr u64 kNoStepLimit = ~static_cast<u64>(0);

// The reference engine: runs until one of the RunStatus conditions. Stops
// with Paused, before executing an instruction, when steps == step_limit.
RunResult run_reference(Store& store, Thread& thread, u64 step_limit);

// Pushes a frame for wasm function `func_addr`, whose arguments are the top
// slots of the stack. Used by the driver to start an invocation; the engines
// do the same thing inline for `call`.
Trap enter_function(Store& store, Thread& thread, u32 func_addr);

}  // namespace pendulum
