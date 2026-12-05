#include "debug/session.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "runtime/fast.h"
#include "runtime/planted.h"

namespace pendulum {

namespace {

constexpr u64 kTrackPage = Memory::kTrackPage;

bool page_is_zero(const u8* p) {
  static const u8 zero[kTrackPage] = {};
  return std::memcmp(p, zero, kTrackPage) == 0;
}

std::string describe_function(const Store& store, u32 func) {
  return "host function #" + std::to_string(func) + (func < store.funcs.size() ? "" : " (unknown)");
}

}  // namespace

u64 InputLog::bytes() const {
  u64 n = entries.size() * sizeof(LogEntry);
  for (const LogEntry& e : entries) {
    n += e.results.size() * sizeof(u64);
    for (const HostWrite& w : e.writes) n += sizeof(HostWrite) + w.bytes.size();
  }
  return n;
}

u64 Checkpoint::bytes() const {
  u64 n = sizeof(Checkpoint) + slots.size() * sizeof(u64) + frames.size() * sizeof(Frame) +
          globals.size() * sizeof(u64) + elems_dropped.size() + data_sizes.size() * sizeof(u64);
  for (const Mem& m : memories) n += m.page_index.size() * sizeof(u32) + m.data.size();
  return n;
}

Session::Session(Store& store, SessionOptions options)
    : store_(store), options_(options), thread_(store.limits) {
  if (options_.checkpoint_interval == 0) options_.checkpoint_interval = 1;
  if (options_.time_travel)
    for (auto& m : store_.memories) m->track_writes(true);
}

Session::~Session() {
  breakpoints_.clear();
  temporary_.reset();
  apply_breakpoints();
  for (auto& m : store_.memories) {
    m->capture_writes(nullptr);
    m->unwatch();
    m->track_writes(false);
  }
}

void Session::use_log(InputLog log, bool strict) {
  log_ = std::move(log);
  strict_replay_ = strict;
}

Trap Session::start(u32 func_addr, std::span<const Value> args) {
  const FuncInst& f = store_.funcs[func_addr];
  bool args_ok = !f.is_host() && args.size() == f.type->params.size();
  for (std::size_t i = 0; args_ok && i < args.size(); ++i) args_ok = args[i].type == f.type->params[i];
  if (!args_ok) return Trap::HostError;
  if (static_cast<u64>(f.param_slots) > thread_.slot_cap) return Trap::StackExhausted;

  thread_.reset();
  u32 n = 0;
  for (const Value& v : args) {
    thread_.slots[n++] = v.lo;
    if (v.type.kind == ValType::V128) thread_.slots[n++] = v.hi;
  }
  thread_.sp = n;
  if (const Trap trap = enter_function(store_, thread_, func_addr); trap != Trap::None) return trap;

  func_ = func_addr;
  started_ = true;
  ended_ = false;
  furthest_ = 0;
  cursor_ = 0;
  checkpoints_.clear();
  checkpoint_bytes_ = 0;
  thinned_ = 0;
  page_copies_.assign(store_.memories.size(), {});
  elems_at_start_.clear();
  for (const auto& inst : store_.instances)
    for (const ElemInst& e : inst->elems) elems_at_start_.push_back(e.refs);
  if (options_.time_travel) take_checkpoint();
  return Trap::None;
}

u64 Session::state_hash() const {
  const bool trapped = ended_ && end_.stop == Stop::Trapped;
  return hash_state(store_, trapped ? nullptr : &thread_);
}

u64 Session::checkpoint_bytes() const { return checkpoint_bytes_; }

std::size_t Session::checkpoint_before(u64 step) const {
  const auto it = std::upper_bound(checkpoints_.begin(), checkpoints_.end(), step,
                                   [](u64 s, const Checkpoint& c) { return s < c.steps; });
  return static_cast<std::size_t>(it - checkpoints_.begin()) - 1;  // checkpoint 0 is at step 0
}

// ---- moving ----

StopInfo Session::run_to(u64 step) {
  if (!started_) return StopInfo{Stop::Diverged, Trap::None, 0, "the session has not been started"};
  if (step < thread_.steps) {
    if (!options_.time_travel)
      return StopInfo{Stop::Diverged, Trap::None, 0, "this session was started without time travel and cannot go back"};
    restore(checkpoint_before(step));
  } else if (!ended_ && options_.time_travel) {
    // Forward into history that already has a later checkpoint: start from
    // that instead of replaying the steps in between.
    const std::size_t k = checkpoint_before(step);
    if (checkpoints_[k].steps > thread_.steps) restore(k);
  }
  if (options_.time_travel && !ended_ && step <= furthest_) {
    // Where checkpoints have been thinned out the target can be a long
    // replay away. Leave a checkpoint just before it, so that the next move
    // around here (a debugger stepping back again) is short.
    const u64 interval = options_.checkpoint_interval;
    const u64 near = step - step % interval;
    if (near > thread_.steps && near - thread_.steps > interval) {
      const StopInfo s = forward(near);
      if (s.ended() || thread_.steps != near) return s;
      if (checkpoints_[checkpoint_before(near)].steps != near) take_checkpoint();
    }
  }
  return forward(step);
}

StopInfo Session::finish(StopInfo info) {
  ended_ = true;
  end_ = info;
  end_step_ = thread_.steps;
  return info;
}

StopInfo Session::forward(u64 limit, bool stop_at_break_heads) {
  const u64 interval = options_.checkpoint_interval;
  for (;;) {
    if (ended_) return end_;
    if (thread_.steps >= limit) return StopInfo{};
    u64 target = limit;
    if (options_.time_travel) {
      // Stop on every multiple of the interval: there is, or will be, a
      // checkpoint there.
      const u64 next = (thread_.steps / interval + 1) * interval;
      target = std::min(limit, next);
    }
    RunResult r;
    if (reference_next_) {
      reference_next_ = false;
      r = run_reference(store_, thread_, std::min(target, thread_.steps + 1));
    } else {
      r = run_engine(store_, thread_, target);
    }
    furthest_ = std::max(furthest_, thread_.steps);
    switch (r.status) {
      case RunStatus::Break:
        // The fast engine will not enter this segment. Either the caller
        // wants to look at it, or it is stepped over here.
        if (stop_at_break_heads) return StopInfo{Stop::BreakHead, Trap::None, 0, {}};
        reference_next_ = true;
        break;
      case RunStatus::Paused:
        if (options_.time_travel && thread_.steps % interval == 0) {
          const std::size_t k = checkpoint_before(thread_.steps);
          if (checkpoints_[k].steps == thread_.steps) {
            // Passing a checkpoint taken earlier: the state is that
            // checkpoint's again, so nothing has been written "since" it.
            base_ = k;
            for (auto& m : store_.memories) m->clear_dirty();
          } else if (thread_.steps > checkpoints_.back().steps) {
            take_checkpoint();
          }
          // Otherwise this is history whose checkpoint here was thinned out.
        }
        break;
      case RunStatus::Finished:
        return finish(StopInfo{Stop::Finished, Trap::None, 0, {}});
      case RunStatus::Trapped:
        return finish(StopInfo{Stop::Trapped, r.trap, 0, {}});
      case RunStatus::HostCall: {
        const StopInfo s = host_call();
        furthest_ = std::max(furthest_, thread_.steps);
        thread_.min_depth = std::min(thread_.min_depth, static_cast<u32>(thread_.frames.size()));
        if (s.ended()) return finish(s);
        if (thread_.frames.empty()) return finish(StopInfo{Stop::Finished, Trap::None, 0, {}});  // a host tail call from the entry function
        break;
      }
      default:
        return finish(StopInfo{Stop::Diverged, Trap::None, 0, "the engine returned an internal status"});
    }
  }
}

// ---- host calls ----

StopInfo Session::host_call() {
  if (cursor_ < log_.entries.size()) return replay_host_call();
  if (strict_replay_)
    return StopInfo{Stop::Diverged, Trap::None, 0,
                    "replay diverged at step " + std::to_string(thread_.steps) + ": the program calls " +
                        describe_function(store_, thread_.pending_host) + " but the log has ended"};
  return live_host_call();
}

StopInfo Session::live_host_call() {
  LogEntry e;
  e.step = thread_.steps;
  e.func = thread_.pending_host;
  const u32 result_slots = store_.funcs[e.func].result_slots;
  const bool logging = options_.time_travel;

  std::vector<std::vector<Memory::Range>> ranges(store_.memories.size());
  if (logging)
    for (std::size_t m = 0; m < store_.memories.size(); ++m) store_.memories[m]->capture_writes(&ranges[m]);
  const u64 invocations = store_.invoke_count;
  std::optional<u32> exit;
  const Trap trap = service_host_call(store_, thread_, exit);
  if (logging)
    for (std::size_t m = 0; m < ranges.size(); ++m) store_.memories[m]->capture_writes(nullptr);
  if (!logging) {
    if (trap != Trap::None) return StopInfo{Stop::Trapped, trap, 0, {}};
    if (exit) return StopInfo{Stop::Exited, Trap::None, *exit, {}};
    return StopInfo{};
  }
  if (store_.invoke_count != invocations)
    return StopInfo{Stop::Diverged, Trap::None, 0,
                    "a host function called back into WebAssembly at step " + std::to_string(e.step) +
                        "; such an execution cannot be recorded"};

  if (!planted::host_writes_not_logged) {
    for (std::size_t m = 0; m < ranges.size(); ++m) {
      const Memory& mem = *store_.memories[m];
      for (const Memory::Range& r : ranges[m]) {
        if (!mem.in_bounds(r.addr, r.len)) continue;
        HostWrite w;
        w.memory = static_cast<u32>(m);
        w.addr = r.addr;
        w.bytes.assign(mem.data() + r.addr, mem.data() + r.addr + r.len);
        e.writes.push_back(std::move(w));
      }
    }
  }
  StopInfo out;
  if (trap != Trap::None) {
    e.outcome = LogEntry::Outcome::Trapped;
    e.trap = trap;
    out = StopInfo{Stop::Trapped, trap, 0, {}};
  } else if (exit) {
    e.outcome = LogEntry::Outcome::Exited;
    e.exit_code = *exit;
    out = StopInfo{Stop::Exited, Trap::None, *exit, {}};
  } else {
    const u64* top = thread_.slots.get() + thread_.sp;
    e.results.assign(top - result_slots, top);
  }
  log_.entries.push_back(std::move(e));
  ++cursor_;
  return out;
}

StopInfo Session::replay_host_call() {
  const LogEntry& e = log_.entries[cursor_];
  if (e.step != thread_.steps || e.func != thread_.pending_host)
    return StopInfo{Stop::Diverged, Trap::None, 0,
                    "replay diverged at step " + std::to_string(thread_.steps) + ": the program calls " +
                        describe_function(store_, thread_.pending_host) + ", the log has " +
                        describe_function(store_, e.func) + " at step " + std::to_string(e.step)};
  ++cursor_;
  for (const HostWrite& w : e.writes) {
    if (w.memory >= store_.memories.size() || !store_.memories[w.memory]->in_bounds(w.addr, w.bytes.size()))
      return StopInfo{Stop::Diverged, Trap::None, 0,
                      "replay diverged at step " + std::to_string(thread_.steps) + ": a logged write does not fit the memory"};
    if (!w.bytes.empty())
      std::memcpy(store_.memories[w.memory]->write_ptr(w.addr, w.bytes.size()), w.bytes.data(), w.bytes.size());
  }
  switch (e.outcome) {
    case LogEntry::Outcome::Trapped: return StopInfo{Stop::Trapped, e.trap, 0, {}};
    case LogEntry::Outcome::Exited: return StopInfo{Stop::Exited, Trap::None, e.exit_code, {}};
    case LogEntry::Outcome::Returned: break;
  }
  // What the live driver does after the host function returns (exec.cpp).
  const FuncInst& f = store_.funcs[e.func];
  const u32 base = thread_.sp - f.param_slots;
  std::copy(e.results.begin(), e.results.end(), thread_.slots.get() + base);
  thread_.sp = base + static_cast<u32>(e.results.size());
  thread_.steps += 1;
  if (!thread_.pending_host_tail) thread_.frames.back().pc += 1;
  return StopInfo{};
}

// ---- checkpoints ----

void Session::take_checkpoint() {
  // The new checkpoint goes after every checkpoint at or before this
  // position: at the end while recording, in the middle when one is added
  // to history. Either way it holds the pages written since base_, which is
  // at least the pages written since its predecessor.
  const bool first = checkpoints_.empty();
  const std::size_t at = first ? 0 : checkpoint_before(thread_.steps) + 1;
  const bool append = at == checkpoints_.size();
  const Checkpoint* prev = first ? nullptr : &checkpoints_[at - 1];
  Checkpoint c;
  c.steps = thread_.steps;
  c.log_cursor = cursor_;
  c.slots.assign(thread_.slots.get(), thread_.slots.get() + thread_.sp);
  c.frames = thread_.frames;
  for (const Global& g : store_.globals) {
    c.globals.push_back(g.lo);
    c.globals.push_back(g.hi);
  }
  std::size_t t = 0;
  for (const Table& table : store_.tables) {
    if (prev && t < prev->tables.size() && *prev->tables[t] == table.elems)
      c.tables.push_back(prev->tables[t]);
    else
      c.tables.push_back(std::make_shared<const std::vector<u64>>(table.elems));
    ++t;
  }
  if (prev && prev->exns->size() == store_.exns.size())
    c.exns = prev->exns;  // exception objects are only ever appended
  else
    c.exns = std::make_shared<const std::vector<ExnObject>>(store_.exns);
  for (const auto& inst : store_.instances) {
    for (const ElemInst& e : inst->elems) c.elems_dropped.push_back(e.refs.empty() ? 1 : 0);
    for (const DataInst& d : inst->datas) c.data_sizes.push_back(d.size);
  }

  const u32 index = static_cast<u32>(at);
  page_copies_.resize(store_.memories.size());
  for (std::size_t m = 0; m < store_.memories.size(); ++m) {
    Memory& mem = *store_.memories[m];
    Checkpoint::Mem cm;
    cm.pages = mem.pages();
    const u64 pages = mem.tracked_pages();
    if (page_copies_[m].size() < pages) page_copies_[m].resize(static_cast<std::size_t>(pages));
    for (u64 p = 0; p < pages; ++p) {
      const u8* src = mem.data() + p * kTrackPage;
      // The first checkpoint holds every page that is not zero, so that
      // "no copy at or before k" always means "zero at k".
      if (first ? page_is_zero(src) : !mem.page_dirty(p)) continue;
      cm.page_index.push_back(static_cast<u32>(p));
      cm.data.insert(cm.data.end(), src, src + kTrackPage);
      if (append) page_copies_[m][static_cast<std::size_t>(p)].push_back(index);
    }
    mem.clear_dirty();
    c.memories.push_back(std::move(cm));
  }
  checkpoint_bytes_ += c.bytes();
  checkpoints_.insert(checkpoints_.begin() + static_cast<std::ptrdiff_t>(at), std::move(c));
  base_ = at;
  if (!append) rebuild_page_copies();
  thin_checkpoints();
}

void Session::rebuild_page_copies() {
  for (auto& per_memory : page_copies_)
    for (auto& holders : per_memory) holders.clear();
  for (std::size_t k = 0; k < checkpoints_.size(); ++k) {
    const Checkpoint& c = checkpoints_[k];
    for (std::size_t m = 0; m < c.memories.size(); ++m) {
      auto& per_memory = page_copies_[m];
      for (u32 p : c.memories[m].page_index) {
        if (per_memory.size() <= p) per_memory.resize(std::size_t{p} + 1);
        per_memory[p].push_back(static_cast<u32>(k));
      }
    }
  }
}

// Drops checkpoint `i` and folds the pages only it held into its successor,
// which then holds every page written since the checkpoint before `i`.
void Session::drop_checkpoint(std::size_t i) {
  Checkpoint& a = checkpoints_[i];
  Checkpoint& b = checkpoints_[i + 1];
  checkpoint_bytes_ -= a.bytes() + b.bytes();
  for (std::size_t m = 0; m < a.memories.size() && !planted::thinning_drops_pages; ++m) {
    const Checkpoint::Mem& am = a.memories[m];
    Checkpoint::Mem& bm = b.memories[m];
    if (am.page_index.empty()) continue;
    Checkpoint::Mem out;
    out.pages = bm.pages;
    out.page_index.reserve(am.page_index.size() + bm.page_index.size());
    std::size_t x = 0, y = 0;
    auto take = [&out](const Checkpoint::Mem& from, std::size_t n) {
      out.page_index.push_back(from.page_index[n]);
      const u8* src = from.data.data() + n * kTrackPage;
      out.data.insert(out.data.end(), src, src + kTrackPage);
    };
    while (x < am.page_index.size() || y < bm.page_index.size()) {
      if (y == bm.page_index.size() || (x < am.page_index.size() && am.page_index[x] < bm.page_index[y])) {
        take(am, x++);
      } else {
        if (x < am.page_index.size() && am.page_index[x] == bm.page_index[y]) ++x;  // the newer copy wins
        take(bm, y++);
      }
    }
    bm = std::move(out);
  }
  checkpoint_bytes_ += b.bytes();
  checkpoints_.erase(checkpoints_.begin() + static_cast<std::ptrdiff_t>(i));
  ++thinned_;
}

void Session::thin_checkpoints() {
  const u64 budget = options_.checkpoint_budget_bytes;
  if (budget == 0 || checkpoint_bytes_ <= budget) return;
  // Thin to a little under the budget, so that this is not done again for
  // every checkpoint that follows.
  const u64 goal = budget - budget / 8;
  const u64 base_step = checkpoints_[base_].steps;
  bool dropped = false;
  while (checkpoint_bytes_ > goal) {
    // Drop the checkpoint whose loss lengthens a replay least in proportion
    // to how far back it is: the gap it leaves, over the age of the
    // checkpoint before it. That keeps recent history dense and makes the
    // spacing grow with age. The first, the newest, the base and pinned
    // checkpoints stay.
    const u64 newest = checkpoints_.back().steps;
    std::size_t best = 0;
    double best_score = 0;
    for (std::size_t i = 1; i + 1 < checkpoints_.size(); ++i) {
      const Checkpoint& c = checkpoints_[i];
      if (c.pinned || c.steps == base_step) continue;
      const double gap = static_cast<double>(checkpoints_[i + 1].steps - checkpoints_[i - 1].steps);
      const double age = static_cast<double>(newest - checkpoints_[i - 1].steps);
      const double score = gap / age;
      if (best == 0 || score < best_score) {
        best = i;
        best_score = score;
      }
    }
    if (best == 0) break;  // nothing left that may go: the floor
    drop_checkpoint(best);
    dropped = true;
  }
  if (dropped) {
    rebuild_page_copies();
    base_ = checkpoint_before(base_step);
  }
}

u64 Session::snapshot() {
  if (!started_ || ended_ || !options_.time_travel) return thread_.steps;
  if (checkpoints_[checkpoint_before(thread_.steps)].steps != thread_.steps) take_checkpoint();
  checkpoints_[checkpoint_before(thread_.steps)].pinned = true;
  return thread_.steps;
}

void Session::copy_page_from_history(std::size_t m, u64 page, std::size_t k) {
  u8* dst = store_.memories[m]->restore_ptr(page * kTrackPage);
  if (page < page_copies_[m].size()) {
    const std::vector<u32>& holders = page_copies_[m][static_cast<std::size_t>(page)];
    const auto it = std::upper_bound(holders.begin(), holders.end(), static_cast<u32>(k));
    if (it != holders.begin()) {
      const Checkpoint::Mem& cm = checkpoints_[*(it - 1)].memories[m];
      const auto at = std::lower_bound(cm.page_index.begin(), cm.page_index.end(), static_cast<u32>(page));
      const std::size_t offset = static_cast<std::size_t>(at - cm.page_index.begin()) * kTrackPage;
      std::memcpy(dst, cm.data.data() + offset, kTrackPage);
      return;
    }
  }
  std::memset(dst, 0, kTrackPage);
}

void Session::restore(std::size_t k) {
  const Checkpoint& c = checkpoints_[k];

  // Thread.
  std::copy(c.slots.begin(), c.slots.end(), thread_.slots.get());
  thread_.sp = static_cast<u32>(c.slots.size());
  thread_.frames = c.frames;
  thread_.steps = c.steps;
  thread_.yield_depth = 0;
  thread_.min_depth = static_cast<u32>(thread_.frames.size());
  reference_next_ = false;
  cursor_ = static_cast<std::size_t>(c.log_cursor);
  ended_ = false;

  // Globals, tables, exception objects, segments.
  std::size_t g = 0;
  for (Global& global : store_.globals) {
    global.lo = c.globals[g++];
    global.hi = c.globals[g++];
  }
  std::size_t t = 0;
  u64 total_elems = 0;
  for (Table& table : store_.tables) {
    if (table.elems != *c.tables[t]) table.elems = *c.tables[t];
    total_elems += table.elems.size();
    ++t;
  }
  store_.total_table_elems = total_elems;
  // Exception objects are only ever appended, so equal counts mean equal
  // contents; otherwise take the checkpoint's (a restore can go forwards).
  if (store_.exns.size() > c.exns->size()) store_.exns.resize(c.exns->size());
  else if (store_.exns.size() < c.exns->size()) store_.exns = *c.exns;
  std::size_t e = 0, d = 0;
  for (auto& inst : store_.instances) {
    for (ElemInst& elem : inst->elems) {
      if (c.elems_dropped[e]) elem.refs = {};
      else if (elem.refs.empty()) elem.refs = elems_at_start_[e];
      ++e;
    }
    for (DataInst& data : inst->datas) data.size = c.data_sizes[d++];
  }

  // Memories. Only pages written after one of the two positions and before
  // the other can differ: the pages written since the current base
  // checkpoint (the dirty map) and the page sets of the checkpoints between
  // the base and the target.
  const std::size_t lo = std::min(base_, k), hi = std::max(base_, k);
  std::vector<u8> touched;
  for (std::size_t m = 0; m < store_.memories.size(); ++m) {
    Memory& mem = *store_.memories[m];
    const u64 target_pages = c.memories[m].pages;
    const u64 tracked_after = (target_pages * kPageSize) >> Memory::kTrackShift;
    touched.assign(static_cast<std::size_t>(tracked_after), 0);
    const u64 now_pages = std::min(mem.tracked_pages(), tracked_after);
    for (u64 p = 0; p < now_pages; ++p)
      if (mem.page_dirty(p)) touched[static_cast<std::size_t>(p)] = 1;
    for (std::size_t j = lo + 1; j <= hi; ++j)
      for (u32 p : checkpoints_[j].memories[m].page_index)
        if (p < tracked_after) touched[p] = 1;

    if (target_pages < mem.pages()) mem.restore_pages(target_pages);
    else if (target_pages > mem.pages()) mem.grow(target_pages - mem.pages());
    for (u64 p = 0; p < tracked_after; ++p)
      if (touched[static_cast<std::size_t>(p)]) copy_page_from_history(m, p, k);
    mem.clear_dirty();
  }
  base_ = k;
}

// ---- for a debugger ----

Location Session::location() const {
  if (thread_.frames.empty()) return {};
  return Location{thread_.frames.back().func, thread_.frames.back().pc};
}

bool Session::at_breakpoint() const {
  if (thread_.frames.empty() || break_set_.empty()) return false;
  const Frame& f = thread_.frames.back();
  return break_set_.count(static_cast<u64>(f.func) << 32 | f.pc) != 0;
}

void Session::set_breakpoints(std::vector<Location> list) {
  breakpoints_ = std::move(list);
  apply_breakpoints();
}

// Tells the fast engine which segments hold a breakpoint, so that it stops
// before them and runs everything else at full speed.
void Session::apply_breakpoints() {
  std::vector<Location> all = breakpoints_;
  if (temporary_) all.push_back(*temporary_);
  break_set_.clear();
  for (const Location& l : all) break_set_.insert(static_cast<u64>(l.func) << 32 | l.pc);
  slow_all_ = store_.fast == nullptr;
  if (!store_.fast) return;
  for (const Code* code : patched_codes_) fast_set_breakpoints(store_, code, {});
  patched_codes_.clear();
  for (const Location& l : all) {
    if (l.func >= store_.funcs.size() || store_.funcs[l.func].is_host()) continue;
    const Code* code = store_.funcs[l.func].code;
    // A function the fast engine cannot run is entered and left inside one
    // call of the driver; only stepping everything sees a breakpoint in it.
    if (!fast_code_for(store_, l.func)->usable) slow_all_ = true;
    if (std::find(patched_codes_.begin(), patched_codes_.end(), code) != patched_codes_.end()) continue;
    std::vector<u32> pcs;
    for (const Location& other : all)
      if (other.func < store_.funcs.size() && store_.funcs[other.func].code == code) pcs.push_back(other.pc);
    fast_set_breakpoints(store_, code, std::move(pcs));
    patched_codes_.push_back(code);
  }
}

void Session::set_watch(u32 memory, u64 addr, u64 len) {
  if (watch_len_ != 0 && watch_memory_ < store_.memories.size()) store_.memories[watch_memory_]->unwatch();
  watch_memory_ = memory;
  watch_addr_ = addr;
  watch_len_ = memory < store_.memories.size() ? len : 0;
  if (watch_len_ != 0) store_.memories[memory]->watch(addr, len);
}

u64 Session::watch_hits() const {
  return watch_len_ != 0 ? store_.memories[watch_memory_]->watch_hits() : 0;
}

StopInfo Session::single_step() {
  reference_next_ = true;
  return forward(thread_.steps + 1);
}

StopInfo Session::continue_to(u64 limit) {
  bool skip = true;         // the instruction at the starting position runs unconditionally
  bool in_segment = false;  // stepping through a segment the fast engine refused
  const u64 interval = options_.checkpoint_interval;
  for (;;) {
    if (ended_) return end_;
    if (thread_.steps >= limit) return StopInfo{};
    if (!skip && at_breakpoint()) return StopInfo{Stop::Breakpoint, Trap::None, 0, {}};
    if (slow_all_ || in_segment || !fast_at_segment_head(store_, thread_)) {
      const u64 hits = watch_hits();
      const StopInfo s = single_step();
      skip = false;
      if (s.ended()) return s;
      if (watch_hits() != hits) return StopInfo{Stop::Watchpoint, Trap::None, 0, {}};
      if (in_segment && fast_at_segment_head(store_, thread_)) in_segment = false;
      continue;
    }
    // At a segment head: let the fast engine run, one checkpoint interval
    // at most, so that a watchpoint hit can be found by going back a little.
    const u64 from = thread_.steps;
    const u64 hits = watch_hits();
    const u64 chunk = options_.time_travel ? std::min(limit, (from / interval + 1) * interval) : limit;
    const StopInfo s = forward(chunk, true);
    if (watch_hits() != hits && options_.time_travel) {
      // Something between `from` and here wrote the watched range. Go back
      // and find the first instruction that did.
      run_to(from);
      for (;;) {
        const u64 before = watch_hits();
        const StopInfo t = single_step();
        if (t.ended()) return t;
        if (watch_hits() != before) return StopInfo{Stop::Watchpoint, Trap::None, 0, {}};
      }
    }
    if (s.ended()) return s;
    if (thread_.steps != from) skip = false;
    if (s.stop == Stop::BreakHead) in_segment = true;
  }
}

bool Session::interval_may_stop(std::size_t j, u64 x) const {
  if (!break_set_.empty()) return true;
  if (watch_len_ == 0) return false;
  // Without breakpoints only a write to the watched range can stop a run,
  // and an interval that wrote those pages has copies of them in the
  // checkpoint that ends it. The newest, unfinished interval has no such
  // record and is always examined.
  if (j + 1 >= checkpoints_.size() || checkpoints_[j + 1].steps > x) return true;
  const std::vector<u32>& pages = checkpoints_[j + 1].memories[watch_memory_].page_index;
  const u64 first = watch_addr_ >> Memory::kTrackShift;
  const u64 last = (watch_addr_ + watch_len_ - 1) >> Memory::kTrackShift;
  const auto it = std::lower_bound(pages.begin(), pages.end(), static_cast<u32>(first));
  return it != pages.end() && *it <= last;
}

StopInfo Session::reverse_continue() {
  const u64 x = thread_.steps;
  if (x == 0 || !options_.time_travel) return StopInfo{Stop::Start, Trap::None, 0, {}};
  // One stretch between checkpoints at a time, newest first. The stretch is
  // looked up by position on every round, not kept as an index: moving
  // about can add checkpoints to history and thin others out.
  for (u64 hi = x; hi > 0;) {
    const std::size_t j = checkpoint_before(hi - 1);
    const u64 lo = checkpoints_[j].steps;
    if (interval_may_stop(j, x)) {
      // Run this interval forwards, stopping wherever a forward run would,
      // and keep the last stop before x.
      run_to(lo);
      bool found = false;
      u64 at = 0;
      Stop why = Stop::Breakpoint;
      if (lo < x && at_breakpoint()) {
        found = true;
        at = lo;
      }
      for (;;) {
        const StopInfo s = continue_to(hi);
        if (s.ended() || thread_.steps > hi || thread_.steps >= x) break;
        if (s.stop != Stop::Breakpoint && s.stop != Stop::Watchpoint) break;  // reached the end of the interval
        found = true;
        at = thread_.steps;
        why = s.stop;
      }
      if (found) {
        run_to(at);
        return StopInfo{why, Trap::None, 0, {}};
      }
    }
    hi = lo;
  }
  run_to(0);
  return StopInfo{Stop::Start, Trap::None, 0, {}};
}

std::optional<WriteInfo> Session::last_write(u32 memory, u64 addr, u64 len) {
  if (!options_.time_travel || memory >= store_.memories.size() || len == 0) return std::nullopt;
  const u64 x = thread_.steps;
  // The search is a reverse-continue with nothing armed but a watch on the range.
  const std::vector<Location> saved_breakpoints = breakpoints_;
  const u32 saved_memory = watch_memory_;
  const u64 saved_addr = watch_addr_, saved_len = watch_len_;
  set_breakpoints({});
  set_watch(memory, addr, len);
  const StopInfo s = reverse_continue();
  const u64 after = thread_.steps;
  set_watch(saved_memory, saved_addr, saved_len);
  set_breakpoints(saved_breakpoints);
  if (s.stop != Stop::Watchpoint) {
    run_to(x);
    return std::nullopt;
  }
  WriteInfo info;
  info.step = after - 1;
  run_to(info.step);
  info.where = location();
  const auto entry = std::lower_bound(log_.entries.begin(), log_.entries.end(), info.step,
                                      [](const LogEntry& e, u64 step) { return e.step < step; });
  info.by_host = entry != log_.entries.end() && entry->step == info.step;
  run_to(after);
  return info;
}

StopInfo Session::until_depth(u32 d) {
  if (d == 0) return continue_to();
  if (thread_.frames.size() <= d) return StopInfo{};
  // The frame that will be on top then continues at its saved position.
  const Location back{thread_.frames[d - 1].func, thread_.frames[d - 1].pc};
  temporary_ = back;
  apply_breakpoints();
  StopInfo out;
  for (;;) {
    out = continue_to();
    if (out.stop != Stop::Breakpoint) break;
    const bool users = std::find(breakpoints_.begin(), breakpoints_.end(), location()) != breakpoints_.end();
    if (thread_.frames.size() <= d && location() == back) {
      if (!users) out = StopInfo{};
      break;
    }
    if (users) break;
    // The temporary breakpoint, reached in a deeper activation: not yet.
  }
  temporary_.reset();
  apply_breakpoints();
  return out;
}

StopInfo Session::next() {
  const u32 d = depth();
  const StopInfo s = run_to(thread_.steps + 1);
  if (s.ended() || depth() <= d) return s;
  return until_depth(d);
}

StopInfo Session::finish() {
  if (ended_) return end_;
  return until_depth(depth() - 1);
}

std::optional<u64> Session::scan_for_depth(u64 lo, u64 hi, u32 d) {
  run_to(lo);
  std::optional<u64> best;
  while (!ended_ && thread_.steps < hi) {
    if (thread_.frames.size() <= d) best = thread_.steps;
    single_step();
  }
  return best;
}

u64 Session::last_position_at_depth(u32 d, u64 x) {
  // Usually the answer is a few instructions back: look there first.
  u64 hi = x;
  for (const u64 window : {u64{256}, u64{8192}}) {
    const u64 lo = x > window ? x - window : 0;
    if (lo >= hi) continue;
    if (const auto found = scan_for_depth(lo, hi, d)) return *found;
    hi = lo;
    if (hi == 0) return 0;
  }
  // Then one stretch between checkpoints at a time. A stretch is replayed at
  // full speed first, in pieces of one checkpoint interval, with the engines
  // keeping the smallest depth they pass through; only pieces that dip to
  // `d` are stepped through, the latest first. (Where checkpoints have been
  // thinned out a stretch is many intervals long; stepping through all of
  // it would take minutes.)
  const u64 interval = options_.checkpoint_interval;
  for (;;) {
    const u64 lo = checkpoints_[checkpoint_before(hi - 1)].steps;
    run_to(lo);
    std::vector<u64> dipping;  // where the pieces that dip start
    for (u64 from = lo; from < hi && !ended_ && thread_.steps == from;) {
      const u64 to = std::min(hi, (from / interval + 1) * interval);
      const bool here = thread_.frames.size() <= d;
      thread_.min_depth = static_cast<u32>(thread_.frames.size());
      forward(to);  // not run_to: that may jump to a later checkpoint without executing anything
      if (here || thread_.min_depth <= d) dipping.push_back(from);
      from = to;
    }
    for (std::size_t n = dipping.size(); n-- > 0;) {
      const u64 end = std::min(hi, (dipping[n] / interval + 1) * interval);
      if (const auto found = scan_for_depth(dipping[n], end, d)) return *found;
    }
    hi = lo;
    if (hi == 0) return 0;
  }
}

StopInfo Session::reverse_next() {
  const u64 x = thread_.steps;
  if (x == 0 || !options_.time_travel) return StopInfo{Stop::Start, Trap::None, 0, {}};
  const u32 d = ended_ ? 1 : depth();
  run_to(last_position_at_depth(std::max<u32>(d, 1), x));
  return StopInfo{};
}

StopInfo Session::reverse_finish() {
  const u64 x = thread_.steps;
  const u32 d = ended_ ? 1 : depth();
  if (x == 0 || d <= 1 || !options_.time_travel) {
    run_to(0);
    return StopInfo{Stop::Start, Trap::None, 0, {}};
  }
  run_to(last_position_at_depth(d - 1, x));
  return StopInfo{};
}

// ---- recordings on disk ----

namespace {

constexpr char kMagic[8] = {'P', 'E', 'N', 'L', 'O', 'G', '1', '\n'};

template <class T>
bool put(std::FILE* f, T v) {
  return std::fwrite(&v, sizeof v, 1, f) == 1;
}
template <class T>
bool get(std::FILE* f, T& v) {
  return std::fread(&v, sizeof v, 1, f) == 1;
}

}  // namespace

bool save_log(const std::string& path, const InputLog& log, const std::string& module_sha256) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  char sha[64] = {};
  std::memcpy(sha, module_sha256.data(), std::min<std::size_t>(64, module_sha256.size()));
  bool ok = std::fwrite(kMagic, sizeof kMagic, 1, f) == 1 && std::fwrite(sha, sizeof sha, 1, f) == 1 &&
            put(f, static_cast<u64>(log.entries.size()));
  for (const LogEntry& e : log.entries) {
    ok = ok && put(f, e.step) && put(f, e.func) && put(f, static_cast<u8>(e.outcome)) &&
         put(f, static_cast<u8>(e.trap)) && put(f, e.exit_code) && put(f, static_cast<u32>(e.results.size())) &&
         put(f, static_cast<u32>(e.writes.size()));
    for (u64 r : e.results) ok = ok && put(f, r);
    for (const HostWrite& w : e.writes) {
      ok = ok && put(f, w.memory) && put(f, w.addr) && put(f, static_cast<u64>(w.bytes.size()));
      if (!w.bytes.empty()) ok = ok && std::fwrite(w.bytes.data(), w.bytes.size(), 1, f) == 1;
    }
  }
  return std::fclose(f) == 0 && ok;
}

std::optional<InputLog> load_log(const std::string& path, std::string& module_sha256) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return std::nullopt;
  InputLog log;
  char magic[8], sha[64];
  u64 count = 0;
  bool ok = std::fread(magic, sizeof magic, 1, f) == 1 && std::memcmp(magic, kMagic, sizeof magic) == 0 &&
            std::fread(sha, sizeof sha, 1, f) == 1 && get(f, count);
  if (ok) module_sha256.assign(sha, 64);
  for (u64 i = 0; ok && i < count; ++i) {
    LogEntry e;
    u8 outcome = 0, trap = 0;
    u32 results = 0, writes = 0;
    ok = get(f, e.step) && get(f, e.func) && get(f, outcome) && get(f, trap) && get(f, e.exit_code) &&
         get(f, results) && get(f, writes) && outcome <= 2 && results <= (1u << 20) && writes <= (1u << 24);
    e.outcome = static_cast<LogEntry::Outcome>(outcome);
    e.trap = static_cast<Trap>(trap);
    for (u32 k = 0; ok && k < results; ++k) {
      u64 r = 0;
      ok = get(f, r);
      e.results.push_back(r);
    }
    for (u32 k = 0; ok && k < writes; ++k) {
      HostWrite w;
      u64 len = 0;
      ok = get(f, w.memory) && get(f, w.addr) && get(f, len) && len <= (u64{1} << 32);
      if (ok && len) {
        w.bytes.resize(static_cast<std::size_t>(len));
        ok = std::fread(w.bytes.data(), w.bytes.size(), 1, f) == 1;
      }
      e.writes.push_back(std::move(w));
    }
    log.entries.push_back(std::move(e));
  }
  std::fclose(f);
  if (!ok) return std::nullopt;
  return log;
}

}  // namespace pendulum
