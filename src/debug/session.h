// A session: one execution that can be moved forwards and backwards.
//
// It owns the thread, the input log and the checkpoints of one invocation on
// a store. Every position in the execution is a step count. Going forward
// past the end of the log is *live*: host functions really run and what they
// did is appended to the log. Everywhere else is *replay*: host calls are
// answered from the log and nothing outside the store is touched. Going
// backward is "restore the newest checkpoint at or before the target, then
// replay forward". See docs/DESIGN.md sections 3.3, 9.2 and 9.3.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "runtime/exec.h"
#include "runtime/store.h"
#include "runtime/thread.h"

namespace pendulum {

// ---- the input log ----

// Bytes a host function wrote into a memory, as they stood when it returned.
struct HostWrite {
  u32 memory = 0;  // store address of the memory
  u64 addr = 0;
  std::vector<u8> bytes;
};

// One completed host call.
struct LogEntry {
  enum class Outcome : u8 { Returned, Trapped, Exited };
  u64 step = 0;   // the step count when the call was made
  u32 func = 0;   // store address of the host function
  Outcome outcome = Outcome::Returned;
  Trap trap = Trap::None;  // Trapped
  u32 exit_code = 0;       // Exited
  std::vector<u64> results;  // Returned: the result slots
  std::vector<HostWrite> writes;
};

struct InputLog {
  std::vector<LogEntry> entries;
  u64 bytes() const;  // approximate size in memory
};

// ---- checkpoints ----

struct Checkpoint {
  u64 steps = 0;
  bool pinned = false;  // asked for by name (Session::snapshot): never thinned out
  u64 log_cursor = 0;  // entries of the input log consumed so far
  std::vector<u64> slots;
  std::vector<Frame> frames;
  std::vector<u64> globals;  // lo and hi of every global
  // Whole tables and exception objects; shared with the previous checkpoint
  // when nothing changed, which is nearly always.
  std::vector<std::shared_ptr<const std::vector<u64>>> tables;
  std::shared_ptr<const std::vector<ExnObject>> exns;
  std::vector<u8> elems_dropped;  // per element segment, over all instances
  std::vector<u64> data_sizes;    // per data segment, over all instances (0 once dropped)
  struct Mem {
    u64 pages = 0;                 // size in 64 KiB pages
    std::vector<u32> page_index;   // which 4 KiB pages are copied here, ascending
    std::vector<u8> data;          // their contents, 4 KiB each, in that order
  };
  std::vector<Mem> memories;
  u64 bytes() const;
};

// ---- the session ----

// Why a run stopped.
enum class Stop : u8 {
  Step,        // the requested step was reached
  Finished,    // the function returned; results are in the thread's first slots
  Trapped,
  Exited,      // a host function ended the program (WASI proc_exit)
  Diverged,    // replay did not match the log; `message` says where
  Breakpoint,  // about to execute an instruction that has a breakpoint
  Watchpoint,  // the instruction just completed wrote the watched range
  Start,       // going backwards reached step 0
  BreakHead,   // internal: the fast engine is at a segment that holds a breakpoint
};

// A position in the code: a function of the store and an instruction of it.
struct Location {
  u32 func = 0;
  u32 pc = 0;
  bool operator==(const Location&) const = default;
};

// The answer to "who wrote this address last?".
struct WriteInfo {
  u64 step = 0;        // the write was made by the instruction executed from this position
  Location where;      // that instruction
  bool by_host = false;  // it was a call to a host function, which did the writing
};

struct StopInfo {
  Stop stop = Stop::Step;
  Trap trap = Trap::None;
  u32 exit_code = 0;
  std::string message;
  bool ended() const {
    return stop == Stop::Finished || stop == Stop::Trapped || stop == Stop::Exited || stop == Stop::Diverged;
  }
};

struct SessionOptions {
  // Steps between checkpoints. Smaller means faster reverse steps and more
  // memory; reports/timetravel.json has the measured trade-off.
  u64 checkpoint_interval = 4'000'000;
  // The most memory the checkpoints may take, in bytes; 0 means no bound.
  // When a new checkpoint takes the total over it, older checkpoints are
  // thinned out: one is dropped and the pages only it held are folded into
  // its successor, so the further back a position is, the longer the replay
  // that reaches it. The first checkpoint, the newest, and pinned ones are
  // never dropped, so the bound has a floor of roughly twice the program's
  // memory (docs/DESIGN.md section 3.3).
  u64 checkpoint_budget_bytes = u64{256} << 20;
  // When false the session only goes forward: no write tracking, no
  // checkpoints, no log. For measuring what the others cost.
  bool time_travel = true;
};

class Session {
 public:
  explicit Session(Store& store, SessionOptions options = {});
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // Replay a log recorded earlier instead of recording a new one. Must be
  // called before start(). With `strict`, running off the end of the log is
  // a divergence instead of the point where execution becomes live.
  void use_log(InputLog log, bool strict);

  // Begins the invocation of `func_addr` at step 0. Returns a trap if the
  // call itself is impossible (wrong arguments, no stack).
  Trap start(u32 func_addr, std::span<const Value> args);

  // Moves to `step`, forwards or backwards. Stops earlier if the execution
  // ends first; an execution that has ended can still be moved back.
  StopInfo run_to(u64 step);
  // Runs forward until the execution ends.
  StopInfo run() { return run_to(kNoStepLimit); }

  u64 now() const { return thread_.steps; }
  bool at_end() const { return ended_; }
  const StopInfo& end() const { return end_; }  // meaningful when at_end()
  // True if the session is somewhere it has been before (or inside a
  // recording it was given): what happens next is already decided.
  bool replaying() const { return thread_.steps < furthest_ || cursor_ < log_.entries.size(); }

  // The hash of the canonical state at the current position (hash_state).
  // After a trap the thread is left out: see docs/DESIGN.md section 4.3.
  u64 state_hash() const;

  // ---- for a debugger (docs/DESIGN.md section 9.3) ----

  // Where the next instruction is; meaningless once the execution has ended.
  Location location() const;
  u32 depth() const { return static_cast<u32>(thread_.frames.size()); }

  void set_breakpoints(std::vector<Location> list);
  const std::vector<Location>& breakpoints() const { return breakpoints_; }
  // Watches [addr, addr + len) of one memory for writes; len 0 stops watching.
  void set_watch(u32 memory, u64 addr, u64 len);

  // Forward until a breakpoint is reached, the watched range is written,
  // `limit` steps, or the end. The instruction at the starting position is
  // executed even if it has a breakpoint.
  StopInfo continue_to(u64 limit = kNoStepLimit);
  // Backward to the last breakpoint or watchpoint hit before the current
  // position, or to the start.
  StopInfo reverse_continue();
  // One instruction, stepping over calls; and out of the current function.
  StopInfo next();
  StopInfo finish();
  // Their mirror images: to the previous instruction of this function or
  // its callers, stepping back over calls; and back to the call that entered
  // the current function.
  StopInfo reverse_next();
  StopInfo reverse_finish();
  // The last write to [addr, addr + len) before the current position. On
  // success the session is left just after that write; otherwise where it was.
  std::optional<WriteInfo> last_write(u32 memory, u64 addr, u64 len);

  Store& store() { return store_; }
  const Thread& thread() const { return thread_; }
  const InputLog& log() const { return log_; }
  const std::vector<Checkpoint>& checkpoints() const { return checkpoints_; }
  u64 checkpoint_bytes() const;
  // How many checkpoints have been thinned out to stay within the budget.
  u64 checkpoints_thinned() const { return thinned_; }
  // Makes the current position one that can be returned to at the cost of a
  // restore alone: a checkpoint is taken here (unless one exists) and is
  // exempt from thinning. Returns the step. Does nothing once the execution
  // has ended or without time travel.
  u64 snapshot();
  u32 function() const { return func_; }

 private:
  // Runs forward until `limit` steps or the end. Takes checkpoints. With
  // `stop_at_break_heads` it returns Stop::BreakHead where the fast engine
  // reports a segment with a breakpoint; otherwise it steps through.
  StopInfo forward(u64 limit, bool stop_at_break_heads = false);
  // Exactly one instruction, on the reference engine.
  StopInfo single_step();
  bool at_breakpoint() const;
  void apply_breakpoints();
  u64 watch_hits() const;
  // Whether anything could stop a run between checkpoint j and the next
  // one (or position x, if that comes first).
  bool interval_may_stop(std::size_t j, u64 x) const;
  StopInfo until_depth(u32 depth);
  // The largest position before `x` at which the call depth is at most `d`.
  u64 last_position_at_depth(u32 d, u64 x);
  std::optional<u64> scan_for_depth(u64 lo, u64 hi, u32 d);
  StopInfo host_call();
  StopInfo replay_host_call();
  StopInfo live_host_call();
  StopInfo finish(StopInfo info);

  void take_checkpoint();
  // Brings the checkpoints back under the budget (see SessionOptions).
  void thin_checkpoints();
  void drop_checkpoint(std::size_t index);
  void rebuild_page_copies();
  void restore(std::size_t index);
  // The index of the newest checkpoint at or before `step`.
  std::size_t checkpoint_before(u64 step) const;
  void copy_page_from_history(std::size_t memory, u64 page, std::size_t checkpoint);

  Store& store_;
  SessionOptions options_;
  Thread thread_;
  u32 func_ = 0;
  bool started_ = false;
  bool ended_ = false;
  StopInfo end_;
  u64 end_step_ = 0;
  u64 furthest_ = 0;  // the largest step count reached

  InputLog log_;
  std::size_t cursor_ = 0;
  bool strict_replay_ = false;

  std::vector<Checkpoint> checkpoints_;
  u64 checkpoint_bytes_ = 0;  // the sum of their sizes
  u64 thinned_ = 0;
  // A checkpoint at or before the current position such that the memories'
  // dirty maps hold exactly the pages written since it. (Usually the newest
  // such checkpoint; one that was passed between two stops is not noticed.)
  std::size_t base_ = 0;
  // For every memory and every 4 KiB page: the checkpoints holding a copy.
  std::vector<std::vector<std::vector<u32>>> page_copies_;
  // Element segments as they were at start (elem.drop empties them).
  std::vector<std::vector<u64>> elems_at_start_;

  std::vector<Location> breakpoints_;
  std::optional<Location> temporary_;  // for next and finish
  std::unordered_set<u64> break_set_;  // breakpoints_ and temporary_, as func << 32 | pc
  std::vector<const Code*> patched_codes_;
  bool slow_all_ = true;        // no fast engine, or a breakpoint the fast engine cannot honour
  bool reference_next_ = false;  // the next instruction runs on the reference engine
  u32 watch_memory_ = 0;
  u64 watch_addr_ = 0;
  u64 watch_len_ = 0;
};

// ---- recordings on disk ----

// Writes `log` with the SHA-256 of the module it belongs to. Returns false
// if the file cannot be written.
bool save_log(const std::string& path, const InputLog& log, const std::string& module_sha256);
// Reads a log; nullopt if the file is missing or damaged. `module_sha256`
// receives the digest stored in it.
std::optional<InputLog> load_log(const std::string& path, std::string& module_sha256);

}  // namespace pendulum
