// Sessions: recording, replay, checkpoints and going backwards
// (docs/DESIGN.md sections 3.3, 9.2 and 9.3).
#include <algorithm>
#include <filesystem>
#include <random>

#include "debug/session.h"
#include "helpers.h"
#include "runtime/fast.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

namespace {

const wb::Bytes kLg0 = wb::local_get(0), kLg1 = wb::local_get(1), kLg2 = wb::local_get(2);

// A program that changes every kind of state a checkpoint has to capture:
// memory (including writes that straddle 4 KiB pages and a memory.grow), a
// global, the call stack, and memory written by a host function whose answer
// is different every time it is asked.
wb::Bytes churn_module() {
  wb::Module m;
  const u32 i_i = m.type({wb::kI32}, {wb::kI32});
  const u32 ii_i = m.type({wb::kI32, wb::kI32}, {wb::kI32});
  const u32 fill = m.import_func("env", "fill", ii_i);
  m.memory(1, 4);
  const u32 g = m.global(wb::kI32, true, wb::i32_const(0));

  // churn(n): see the comment above; returns a checksum.
  m.export_func("churn", m.func(i_i,
      cat({{0x02, wb::kBlockVoid, 0x03, wb::kBlockVoid},
           kLg1, kLg0, {0x4F}, wb::br_if(1),
           // mem[(i * 37) % 60000] = i, unaligned
           kLg1, wb::i32_const(37), {0x6C}, wb::i32_const(60000), {0x70}, kLg1, {0x36, 0x00, 0x00},
           // global += i
           wb::op1(0x23, g), kLg1, {0x6A}, wb::op1(0x24, g),
           // every 16th round: acc += fill((i * 8) % 1000 + 4090, 24): the host writes across a page boundary
           kLg1, wb::i32_const(15), {0x71}, {0x45}, {0x04, wb::kBlockVoid},
           kLg2, kLg1, wb::i32_const(8), {0x6C}, wb::i32_const(1000), {0x70}, wb::i32_const(4090), {0x6A},
           wb::i32_const(24), wb::call(fill), {0x6A}, wb::local_set(2),
           {wb::kEnd},
           // at round 100: grow by one page and write into it
           kLg1, wb::i32_const(100), {0x46}, {0x04, wb::kBlockVoid},
           wb::i32_const(1), {0x40, 0x00}, {0x1A}, wb::i32_const(70000), wb::i32_const(7), {0x36, 0x02, 0x00},
           {wb::kEnd},
           // acc += mem8[(i * 13) % 60000] + mem8[4100 + (i & 7)]
           kLg2, kLg1, wb::i32_const(13), {0x6C}, wb::i32_const(60000), {0x70}, {0x2D, 0x00, 0x00}, {0x6A},
           kLg1, wb::i32_const(7), {0x71}, {0x2D, 0x00}, wb::uleb(4100), {0x6A}, wb::local_set(2),
           kLg1, wb::i32_const(1), {0x6A}, wb::local_set(1),
           wb::br(0), {wb::kEnd, wb::kEnd},
           kLg2, wb::op1(0x23, g), {0x6A}}),
      {1, 2, wb::kI32}));

  // deep(n): recursion that leaves a trail in memory; many frames to restore.
  const u32 deep = 2;
  m.export_func("deep", m.func(i_i,
      cat({kLg0, {0x45}, {0x04, wb::kI32}, wb::i32_const(0), {0x05},
           kLg0, wb::i32_const(4), {0x6C}, kLg0, {0x36, 0x02, 0x00},
           kLg0, wb::i32_const(1), {0x6B}, wb::call(deep),
           kLg0, wb::i32_const(4), {0x6C}, {0x28, 0x02, 0x00}, {0x6A},
           {wb::kEnd}})));
  // boom(n): churn, then divide by zero.
  m.export_func("boom", m.func(i_i, cat({kLg0, wb::call(1), wb::i32_const(0), {0x6E}})));
  m.export_memory("memory", 0);
  return m.build();
}

// A world whose host function answers from a counter, so that two worlds
// with different seeds are two different "outside worlds".
struct Machine {
  World w;
  u32 seed;
  int host_calls = 0;
  bool ok = false;

  Machine(const wb::Bytes& binary, u32 seed_, const char* engine = "reference") : seed(seed_) {
    if (!select_engine(w.store, engine)) return;
    w.linker.define_host_func(
        w.store, "env", "fill", FuncType{{ValType::i32(), ValType::i32()}, {ValType::i32()}},
        [this](HostContext& cx, std::span<const Value> args, std::span<Value> results) {
          ++host_calls;
          Memory& mem = *cx.caller->memory_ptrs[0];
          const u32 addr = args[0].as_i32(), len = args[1].as_i32();
          if (!mem.in_bounds(addr, len)) return Trap::MemoryOutOfBounds;
          u8* p = mem.write_ptr(addr, len);
          for (u32 i = 0; i < len; ++i) p[i] = static_cast<u8>(seed = seed * 1103515245u + 12345u);
          results[0] = Value::i32(seed >> 16);
          return Trap::None;
        });
    ok = w.load(binary);
  }
};

std::vector<const char*> engines() {
  std::vector<const char*> out{"reference"};
  for (const char* name : {"fast-switch", "fast-goto", "fast-tail", "fast-switch-plain"}) {
    Store probe;
    if (select_engine(probe, name)) out.push_back(name);
  }
  return out;
}

}  // namespace

TEST(memory_tracks_the_pages_that_are_written) {
  Memory mem(MemType{Limits{2, 4, true, false}}, 65536);
  REQUIRE(mem.ok());
  CHECK(!mem.tracking());
  mem.write_ptr(100, 4);  // without tracking: nothing to mark, nothing breaks
  mem.track_writes(true);
  CHECK_EQ(mem.tracked_pages(), 32ull);
  mem.write_ptr(4094, 4);      // straddles pages 0 and 1
  mem.write_ptr(3 * 4096, 1);  // page 3
  mem.write_ptr(20000, 9000);  // pages 4, 5, 6, 7
  mem.write_ptr(2 * 65536, 0);  // an empty write at the very end marks no real page
  for (u64 p = 0; p < 32; ++p) CHECK_EQ(mem.page_dirty(p), p <= 1 || (p >= 3 && p <= 7));
  mem.clear_dirty();
  CHECK(!mem.page_dirty(0));

  // Capturing ranges, and a watched range.
  std::vector<Memory::Range> ranges;
  mem.capture_writes(&ranges);
  mem.watch(5000, 2);
  mem.write_ptr(4998, 2);  // just before the watched range
  mem.write_ptr(4999, 2);  // overlaps its first byte
  mem.write_ptr(5002, 8);  // just after
  mem.capture_writes(nullptr);
  mem.unwatch();
  mem.write_ptr(5000, 1);
  REQUIRE(ranges.size() == 3);
  CHECK_EQ(ranges[1].addr, 4999ull);
  CHECK_EQ(mem.watch_hits(), 1ull);

  // Growing extends the map; shrinking back zeroes what is given up.
  CHECK_EQ(mem.grow(1), 2ull);
  CHECK_EQ(mem.tracked_pages(), 48ull);
  *mem.write_ptr(2 * 65536 + 5, 1) = 0xAB;
  CHECK(mem.page_dirty(32));
  mem.restore_pages(2);
  CHECK_EQ(mem.pages(), 2ull);
  CHECK_EQ(mem.grow(1), 2ull);
  CHECK_EQ(mem.data()[2 * 65536 + 5], 0);
}

TEST(a_session_runs_a_program_exactly_as_a_plain_invocation_does) {
  const wb::Bytes binary = churn_module();
  for (const char* engine : engines()) {
    for (const char* fn : {"churn", "deep", "boom"}) {
      Machine plain(binary, 7, engine), recorded(binary, 7, engine);
      REQUIRE(plain.ok && recorded.ok);
      const InvokeResult a = plain.w.call(fn, {Value::i32(300)});
      SessionOptions options;
      options.checkpoint_interval = 500;
      Session s(recorded.w.store, options);
      REQUIRE(s.start(recorded.w.func(fn), std::vector<Value>{Value::i32(300)}) == Trap::None);
      const StopInfo end = s.run();
      CHECK_EQ(s.now(), a.steps);
      CHECK(end.trap == a.trap);
      CHECK(end.stop == (a.trap == Trap::None ? Stop::Finished : Stop::Trapped));
      if (a.trap == Trap::None) CHECK_EQ(s.thread().slots[0], a.values[0].lo);
      CHECK_EQ(plain.host_calls, recorded.host_calls);
      CHECK(s.checkpoints().size() >= a.steps / 500);
      CHECK_EQ(hash_state(plain.w.store, nullptr), hash_state(recorded.w.store, nullptr));
    }
  }
}

// The property time travel stands on: going to step N and then back by k
// gives exactly the state that running forward to N - k gives.
TEST(going_back_reaches_the_state_that_going_forward_reaches) {
  const wb::Bytes binary = churn_module();
  std::mt19937 rng(12345);
  for (const char* engine : engines()) {
    for (const char* fn : {"churn", "deep"}) {
      Machine probe(binary, 99, engine);
      REQUIRE(probe.ok);
      const u64 total = probe.w.call(fn, {Value::i32(260)}).steps;
      for (const u64 interval : {1ull, 37ull, 1000ull, 1ull << 40}) {
        Machine back(binary, 99, engine);
        REQUIRE(back.ok);
        SessionOptions options;
        options.checkpoint_interval = interval;
        Session s(back.w.store, options);
        REQUIRE(s.start(back.w.func(fn), std::vector<Value>{Value::i32(260)}) == Trap::None);
        const int trials = interval == 1 ? 3 : 12;
        for (int trial = 0; trial < trials; ++trial) {
          const u64 n = 1 + rng() % total;
          const u64 k = 1 + rng() % n;
          s.run_to(n);
          CHECK_EQ(s.now(), n);
          s.run_to(n - k);
          REQUIRE(s.now() == n - k);
          // The same position reached by a fresh machine that never went back.
          Machine fresh(binary, 99, engine);
          Session f(fresh.w.store, options);
          REQUIRE(f.start(fresh.w.func(fn), std::vector<Value>{Value::i32(260)}) == Trap::None);
          f.run_to(n - k);
          CHECK_EQ(s.state_hash(), f.state_hash());
          CHECK_EQ(back.w.store.memories[0]->pages(), fresh.w.store.memories[0]->pages());
        }
        // The host was asked each question once, however often it was replayed.
        const int asked = back.host_calls;
        s.run();
        s.run_to(0);
        s.run();
        Machine straight(binary, 99, engine);
        straight.w.call(fn, {Value::i32(260)});
        CHECK_EQ(back.host_calls, straight.host_calls);
        CHECK(asked <= straight.host_calls);
        CHECK_EQ(hash_state(back.w.store, nullptr), hash_state(straight.w.store, nullptr));
      }
    }
  }
}

TEST(an_ended_execution_can_be_moved_back_and_ends_the_same_way_again) {
  const wb::Bytes binary = churn_module();
  Machine m(binary, 5, "fast");
  REQUIRE(m.ok);
  SessionOptions options;
  options.checkpoint_interval = 400;
  Session s(m.w.store, options);
  REQUIRE(s.start(m.w.func("boom"), std::vector<Value>{Value::i32(120)}) == Trap::None);
  const StopInfo first = s.run();
  CHECK(first.stop == Stop::Trapped && first.trap == Trap::IntegerDivideByZero);
  const u64 end = s.now();
  const u64 end_hash = s.state_hash();
  CHECK(s.at_end());
  CHECK(s.run_to(end / 2).stop == Stop::Step);
  CHECK(!s.at_end());
  CHECK(s.replaying());
  CHECK_EQ(s.now(), end / 2);
  const StopInfo again = s.run();
  CHECK(again.stop == Stop::Trapped && again.trap == Trap::IntegerDivideByZero);
  CHECK_EQ(s.now(), end);
  CHECK_EQ(s.state_hash(), end_hash);
  CHECK(s.run_to(end + 1000).stop == Stop::Trapped);  // there is nothing after the end
}

// A recording replays in a different "outside world": the host function is
// never called, and the state at every sampled step is the recorded one.
TEST(a_saved_recording_replays_without_the_host) {
  namespace fs = std::filesystem;
  const wb::Bytes binary = churn_module();
  const std::string path = (fs::temp_directory_path() / "pendulum-test-recording.plog").string();
  std::vector<std::pair<u64, u64>> samples;  // step, state hash
  u64 total = 0;
  {
    Machine rec(binary, 1234, "fast");
    REQUIRE(rec.ok);
    Session s(rec.w.store);
    REQUIRE(s.start(rec.w.func("churn"), std::vector<Value>{Value::i32(400)}) == Trap::None);
    for (u64 step = 0; !s.at_end(); step += 173) {
      s.run_to(step);
      samples.push_back({s.now(), s.state_hash()});
    }
    total = s.now();
    CHECK(s.log().entries.size() == 25);  // rounds 0, 16, ..., 384
    CHECK(save_log(path, s.log(), "0123456789abcdef"));
  }
  std::string digest;
  auto log = load_log(path, digest);
  fs::remove(path);
  REQUIRE(log.has_value());
  CHECK(digest.substr(0, 16) == "0123456789abcdef");
  for (const char* engine : engines()) {
    Machine replay(binary, 999999, engine);  // a host that would answer differently
    REQUIRE(replay.ok);
    Session s(replay.w.store);
    s.use_log(*log, true);
    REQUIRE(s.start(replay.w.func("churn"), std::vector<Value>{Value::i32(400)}) == Trap::None);
    std::size_t same = 0;
    for (const auto& [step, hash] : samples) {
      s.run_to(step);
      same += s.now() == step && s.state_hash() == hash;
    }
    CHECK_EQ(same, samples.size());
    CHECK(samples.size() > 50);
    CHECK_EQ(s.now(), total);
    CHECK_EQ(replay.host_calls, 0);
  }

  // The same log against a different execution is reported, not followed.
  Machine other(binary, 1, "reference");
  Session s(other.w.store);
  s.use_log(*log, true);
  REQUIRE(s.start(other.w.func("churn"), std::vector<Value>{Value::i32(900)}) == Trap::None);
  const StopInfo end = s.run();
  CHECK(end.stop == Stop::Diverged);
  CHECK(end.message.find("the log has ended") != std::string::npos);

  // A damaged file is refused.
  CHECK(!load_log(path + ".missing", digest).has_value());
}

TEST(a_session_without_time_travel_only_goes_forward) {
  const wb::Bytes binary = churn_module();
  Machine m(binary, 3, "fast");
  REQUIRE(m.ok);
  SessionOptions options;
  options.time_travel = false;
  Session s(m.w.store, options);
  REQUIRE(s.start(m.w.func("churn"), std::vector<Value>{Value::i32(50)}) == Trap::None);
  s.run_to(200);
  CHECK_EQ(s.now(), 200ull);
  CHECK(s.checkpoints().empty());
  CHECK(!m.w.store.memories[0]->tracking());
  CHECK(s.run_to(100).stop == Stop::Diverged);
  CHECK(s.run().stop == Stop::Finished);
  CHECK(s.log().entries.empty());
}

namespace {

// The first instruction of `func` with opcode `op`.
u32 find_instr(const Store& store, u32 func, Op op) {
  const Code& code = *store.funcs[func].code;
  for (u32 pc = 0; pc < code.instrs.size(); ++pc)
    if (code.instrs[pc].opcode() == op) return pc;
  return 0;
}

}  // namespace

// Breakpoints are found by the fast engine stopping at marked segments and
// the session stepping through them. The positions must be exactly those a
// plain instruction-by-instruction walk finds, and going backwards must
// visit the same positions in reverse.
TEST(breakpoints_stop_at_the_same_steps_on_every_engine_forwards_and_backwards) {
  const wb::Bytes binary = churn_module();
  // The truth, from single steps on the reference engine.
  std::vector<u64> expected;
  Location call_fill, store;
  {
    Machine m(binary, 4, "reference");
    REQUIRE(m.ok);
    const u32 churn = m.w.func("churn");
    call_fill = Location{churn, find_instr(m.w.store, churn, Op::Call)};
    store = Location{churn, find_instr(m.w.store, churn, Op::I32Store)};
    Session s(m.w.store);
    REQUIRE(s.start(churn, std::vector<Value>{Value::i32(90)}) == Trap::None);
    while (!s.at_end()) {
      if (s.now() > 0 && (s.location() == call_fill || (s.location() == store && s.now() % 5 == 0))) expected.push_back(s.now());
      s.run_to(s.now() + 1);
    }
  }
  REQUIRE(expected.size() > 10);
  for (const char* engine : engines()) {
    for (const u64 interval : {64ull, 1000ull, 1ull << 40}) {
      Machine m(binary, 4, engine);
      REQUIRE(m.ok);
      SessionOptions options;
      options.checkpoint_interval = interval;
      Session s(m.w.store, options);
      REQUIRE(s.start(m.w.func("churn"), std::vector<Value>{Value::i32(90)}) == Trap::None);
      s.set_breakpoints({call_fill, store});
      std::vector<u64> forward;
      for (;;) {
        const StopInfo stop = s.continue_to();
        if (stop.stop != Stop::Breakpoint) break;
        // Every hit of the store is reported; the truth list keeps a fifth of them.
        if (s.location() == call_fill || s.now() % 5 == 0) forward.push_back(s.now());
      }
      CHECK(s.at_end());
      CHECK(forward == expected);
      std::vector<u64> backward;
      for (;;) {
        const StopInfo stop = s.reverse_continue();
        if (stop.stop != Stop::Breakpoint) {
          CHECK(stop.stop == Stop::Start);
          break;
        }
        if (s.location() == call_fill || s.now() % 5 == 0) backward.push_back(s.now());
      }
      std::reverse(backward.begin(), backward.end());
      CHECK(backward == expected);
      CHECK_EQ(s.now(), 0ull);
      // With the breakpoints gone the engine runs straight through again.
      s.set_breakpoints({});
      CHECK(s.continue_to().stop == Stop::Finished);
    }
  }
}

// "Who wrote this last?" is answered by skipping checkpoint intervals that
// did not touch the page and searching the rest. The answer must be the one
// a walk over the whole execution gives.
TEST(last_write_agrees_with_a_walk_over_the_whole_execution) {
  const wb::Bytes binary = churn_module();
  struct Probe {
    u64 addr, len;
  };
  const Probe probes[] = {{37 * 5, 4}, {4100, 1}, {4095, 2}, {70000, 4}, {59999, 1}, {50001, 1}, {4090 + 16, 3}, {12, 8}};
  for (const char* engine : engines()) {
    for (const u64 interval : {50ull, 2000ull}) {
      Machine m(binary, 21, engine);
      REQUIRE(m.ok);
      SessionOptions options;
      options.checkpoint_interval = interval;
      Session s(m.w.store, options);
      REQUIRE(s.start(m.w.func("churn"), std::vector<Value>{Value::i32(220)}) == Trap::None);
      s.run();
      const u64 end = s.now();
      for (const Probe& p : probes) {
        // The walk: a fresh machine, one instruction at a time, watching.
        Machine w(binary, 21, "reference");
        Session walk(w.w.store);
        REQUIRE(walk.start(w.w.func("churn"), std::vector<Value>{Value::i32(220)}) == Trap::None);
        walk.set_watch(0, p.addr, p.len);
        bool written = false;
        u64 last = 0;
        Memory& mem = *w.w.store.memories[0];
        while (!walk.at_end()) {
          const u64 hits = mem.watch_hits();
          walk.run_to(walk.now() + 1);
          if (mem.watch_hits() != hits) {
            written = true;
            last = walk.now() - 1;
          }
        }
        s.run_to(end);
        const std::optional<WriteInfo> found = s.last_write(0, p.addr, p.len);
        CHECK_EQ(found.has_value(), written);
        if (found && written) {
          CHECK_EQ(found->step, last);
          CHECK_EQ(s.now(), last + 1);  // left just after the write
          // A host call wrote it exactly when the log has an entry for that step.
          bool host = false;
          for (const LogEntry& e : s.log().entries) host = host || e.step == last;
          CHECK_EQ(found->by_host, host);
        } else {
          CHECK_EQ(s.now(), end);  // nothing found: the session is where it was
        }
      }
    }
  }
}

TEST(next_and_finish_and_their_reverse_forms_follow_the_call_depth) {
  const wb::Bytes binary = churn_module();
  for (const char* engine : engines()) {
    Machine m(binary, 2, engine);
    REQUIRE(m.ok);
    SessionOptions options;
    options.checkpoint_interval = 128;
    Session s(m.w.store, options);
    const u32 deep = m.w.func("deep");
    REQUIRE(s.start(deep, std::vector<Value>{Value::i32(40)}) == Trap::None);
    const u32 call_pc = find_instr(m.w.store, deep, Op::Call);
    // Go a few levels down, to a call instruction.
    s.set_breakpoints({Location{deep, call_pc}});
    for (int i = 0; i < 5; ++i) REQUIRE(s.continue_to().stop == Stop::Breakpoint);
    s.set_breakpoints({});
    const u32 depth = s.depth();
    const u64 at_call = s.now();
    CHECK_EQ(depth, 5u);

    // next: over the whole recursion below, back at the same depth.
    CHECK(s.next().stop == Stop::Step);
    CHECK_EQ(s.depth(), depth);
    CHECK(s.location() == (Location{deep, call_pc + 1}));
    const u64 after_call = s.now();
    CHECK(after_call > at_call + 100);

    // reverse-next: back over it again, to the call.
    CHECK(s.reverse_next().stop == Stop::Step);
    CHECK_EQ(s.now(), at_call);

    // step goes in; finish comes back out to just after the call.
    s.run_to(at_call + 1);
    CHECK_EQ(s.depth(), depth + 1);
    s.run_to(at_call + 7);
    CHECK(s.finish().stop == Stop::Step);
    CHECK_EQ(s.now(), after_call);

    // reverse-finish from inside the callee: back to the call that made it.
    s.run_to(at_call + 7);
    CHECK(s.reverse_finish().stop == Stop::Step);
    CHECK_EQ(s.now(), at_call);
    CHECK_EQ(s.depth(), depth);

    // From far down the recursion, reverse-finish climbs one level at a time.
    s.run_to(at_call + 150);
    u32 d = s.depth();
    CHECK(d > depth + 5);
    while (d > 1) {
      CHECK(s.reverse_finish().stop == Stop::Step);
      CHECK_EQ(s.depth(), d - 1);
      CHECK(s.location() == (Location{deep, call_pc}));
      --d;
    }
    CHECK(s.reverse_finish().stop == Stop::Start);
    CHECK_EQ(s.now(), 0ull);

    // finish from the outermost function runs to the end.
    CHECK(s.finish().stop == Stop::Finished);
    CHECK(s.reverse_next().stop == Stop::Step);
    CHECK(!s.at_end());
  }
}

// Exception objects (made by catch_all_ref) live in the store and are part
// of a checkpoint. Going back must take the later ones away again, and
// jumping forward to a checkpoint must bring them back.
TEST(exception_objects_are_restored_in_both_directions) {
  wb::Module m;
  const u32 i_v = m.type({wb::kI32}, {});
  const u32 v_i = m.type({}, {wb::kI32});
  const u32 i_i = m.type({wb::kI32}, {wb::kI32});
  const u32 tag = m.tag(i_v);
  const u32 thrower = m.func(i_v, cat({wb::local_get(0), wb::op1(0x08, tag)}));
  // rethrow(): catches as a reference (which creates the object), rethrows
  // with throw_ref, catches again by tag; returns the payload, 9.
  const u32 rethrow = m.func(v_i,
      cat({{0x02, wb::kI32},
           {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00},
           {0x02, 0x69},
           {0x1F, wb::kBlockVoid, 0x01, 0x03, 0x00},
           wb::i32_const(9), wb::call(thrower),
           {wb::kEnd},
           {0x00},
           {wb::kEnd},
           {0x0A},
           {wb::kEnd},
           {0x00},
           {wb::kEnd}}));
  // many(n): rethrow() n times, adding up.
  m.export_func("many", m.func(i_i,
      cat({{0x03, wb::kBlockVoid}, wb::local_get(1), wb::call(rethrow), {0x6A}, wb::local_set(1),
           wb::local_get(0), wb::i32_const(1), {0x6B}, wb::local_tee(0), wb::br_if(0), {wb::kEnd}, wb::local_get(1)}),
      {1, 1, wb::kI32}));
  m.memory(1);
  const wb::Bytes binary = m.build();

  for (const char* engine : engines()) {
    {
      // A plain invocation first: this program once returned 108 on the
      // reference engine and trapped on the fast engine (see the build log).
      World plain;
      REQUIRE(select_engine(plain.store, engine));
      REQUIRE(plain.load(binary));
      const InvokeResult direct = plain.call("many", {Value::i32(12)});
      CHECK(direct.trap == Trap::None);
      CHECK_EQ(direct.steps, 243ull);
      REQUIRE(direct.values.size() == 1);
      CHECK_EQ(direct.values[0].lo, 108ull);
    }
    World w;
    REQUIRE(select_engine(w.store, engine));
    REQUIRE(w.load(binary));
    SessionOptions options;
    options.checkpoint_interval = 13;
    Session s(w.store, options);
    REQUIRE(s.start(w.func("many"), std::vector<Value>{Value::i32(12)}) == Trap::None);
    CHECK(s.run().stop == Stop::Finished);
    const u64 end = s.now();
    CHECK_EQ(s.thread().slots[0], 108ull);
    CHECK_EQ(w.store.exns.size(), 12ull);

    auto fresh_at = [&](u64 step, std::size_t& exns) {
      World f;
      select_engine(f.store, engine);
      f.load(binary);
      SessionOptions plain;
      plain.time_travel = false;
      Session fs(f.store, plain);
      fs.start(f.func("many"), std::vector<Value>{Value::i32(12)});
      fs.run_to(step);
      exns = f.store.exns.size();
      return fs.state_hash();
    };
    // Backwards, then forwards by a jump to a later checkpoint, then back again.
    for (const u64 step : {end / 2, u64{5}, end - 4, end / 3, end - 1, u64{0}, end}) {
      s.run_to(step);
      std::size_t expected = 0;
      const u64 hash = fresh_at(step, expected);
      CHECK_EQ(w.store.exns.size(), expected);
      CHECK_EQ(s.state_hash(), hash);
    }
  }
}

// ---- the bound on checkpoint memory ----

namespace {

// How many of a set of random (N, k) positions a session with this budget
// gets wrong: "run to N, go back k" against a fresh machine run forward.
// `thinned` and `bytes` report what the bound did.
int wrong_positions_with_budget(const wb::Bytes& binary, const char* engine, u64 interval, u64 budget, u64& thinned,
                                u64& bytes) {
  Machine back(binary, 99, engine);
  if (!back.ok) return -1;
  SessionOptions options;
  options.checkpoint_interval = interval;
  options.checkpoint_budget_bytes = budget;
  Session s(back.w.store, options);
  if (s.start(back.w.func("churn"), std::vector<Value>{Value::i32(260)}) != Trap::None) return -1;
  s.run();
  const u64 end = s.now();
  thinned = s.checkpoints_thinned();
  bytes = s.checkpoint_bytes();
  std::mt19937 rng(4242);
  int wrong = 0;
  for (int trial = 0; trial < 40; ++trial) {
    const u64 n = 1 + rng() % end;
    const u64 k = 1 + rng() % n;
    s.run_to(n);
    s.run_to(n - k);
    Machine fresh(binary, 99, engine);
    SessionOptions plain;
    plain.time_travel = false;
    Session f(fresh.w.store, plain);
    f.start(fresh.w.func("churn"), std::vector<Value>{Value::i32(260)});
    f.run_to(n - k);
    wrong += s.now() != n - k || s.state_hash() != f.state_hash();
  }
  return wrong;
}

}  // namespace

TEST(a_checkpoint_budget_thins_old_checkpoints_and_every_position_stays_reachable) {
  const wb::Bytes binary = churn_module();
  for (const char* engine : engines()) {
    u64 thinned = 0, unbounded = 0;
    CHECK_EQ(wrong_positions_with_budget(binary, engine, 37, 0, thinned, unbounded), 0);
    CHECK_EQ(thinned, 0u);
    // A quarter of what the run takes unbounded, then next to nothing (the
    // floor: only the first and the newest checkpoint are kept).
    u64 bytes = 0;
    const u64 quarter = unbounded / 4;
    CHECK_EQ(wrong_positions_with_budget(binary, engine, 37, quarter, thinned, bytes), 0);
    CHECK(thinned > 0);
    CHECK(bytes <= quarter);
    CHECK_EQ(wrong_positions_with_budget(binary, engine, 37, 1, thinned, bytes), 0);
    CHECK(thinned > 0);
    CHECK(bytes < unbounded);
  }
}

// The searches a debugger makes walk the checkpoints backwards. With most
// of them thinned out the answers must be the ones an unbounded session gives.
TEST(searches_give_the_same_answers_when_checkpoints_have_been_thinned_out) {
  const wb::Bytes binary = churn_module();
  for (const char* engine : engines()) {
    for (const u64 budget : {u64{1}, u64{24} << 10}) {
      Machine ma(binary, 21, engine), mb(binary, 21, engine);
      REQUIRE(ma.ok && mb.ok);
      SessionOptions unbounded, bounded;
      unbounded.checkpoint_interval = bounded.checkpoint_interval = 64;
      unbounded.checkpoint_budget_bytes = 0;
      bounded.checkpoint_budget_bytes = budget;
      Session a(ma.w.store, unbounded), b(mb.w.store, bounded);
      REQUIRE(a.start(ma.w.func("boom"), std::vector<Value>{Value::i32(220)}) == Trap::None);
      REQUIRE(b.start(mb.w.func("boom"), std::vector<Value>{Value::i32(220)}) == Trap::None);
      a.run();
      b.run();
      REQUIRE(b.checkpoints_thinned() > 0);
      const u64 end = a.now();
      REQUIRE(b.now() == end);

      // last_write, from the end and from the middle.
      for (const u64 from : {end, end / 2, end / 5}) {
        for (const u64 addr : {u64{37 * 5}, u64{4100}, u64{4095}, u64{70000}, u64{50001}, u64{4106}}) {
          a.run_to(from);
          b.run_to(from);
          const auto wa = a.last_write(0, addr, 2), wb_ = b.last_write(0, addr, 2);
          CHECK_EQ(wa.has_value(), wb_.has_value());
          if (wa && wb_) CHECK_EQ(wa->step, wb_->step);
          CHECK_EQ(a.now(), b.now());
          CHECK_EQ(a.state_hash(), b.state_hash());
        }
      }
      // reverse-continue to a breakpoint, all the way to the start.
      const u32 churn = ma.w.func("churn");
      const u32 pc = find_instr(ma.w.store, churn, Op::GlobalSet);
      a.set_breakpoints({Location{churn, pc}});
      b.set_breakpoints({Location{mb.w.func("churn"), pc}});
      a.run_to(end);
      b.run_to(end);
      for (int hit = 0; hit < 12; ++hit) {
        const StopInfo sa = a.reverse_continue(), sb = b.reverse_continue();
        CHECK(sa.stop == sb.stop);
        CHECK_EQ(a.now(), b.now());
      }
      a.set_breakpoints({});
      b.set_breakpoints({});
      // reverse-next and reverse-finish from inside the call.
      for (const u64 from : {end - 1, end / 2, end / 7}) {
        a.run_to(from);
        b.run_to(from);
        for (int n = 0; n < 5; ++n) {
          a.reverse_next();
          b.reverse_next();
          CHECK_EQ(a.now(), b.now());
        }
        a.reverse_finish();
        b.reverse_finish();
        CHECK_EQ(a.now(), b.now());
        CHECK_EQ(a.state_hash(), b.state_hash());
      }
    }
  }
}

TEST(a_snapshot_is_a_checkpoint_that_thinning_leaves_alone) {
  const wb::Bytes binary = churn_module();
  Machine m(binary, 5, "reference");
  REQUIRE(m.ok);
  SessionOptions options;
  options.checkpoint_interval = 50;
  options.checkpoint_budget_bytes = 1;  // thin everything that may be thinned
  Session s(m.w.store, options);
  REQUIRE(s.start(m.w.func("churn"), std::vector<Value>{Value::i32(260)}) == Trap::None);
  s.run_to(1234);
  CHECK_EQ(s.snapshot(), 1234u);
  const u64 hash = s.state_hash();
  s.run();
  const u64 end = s.now();
  // A second one, added to history after the fact.
  s.run_to(777);
  CHECK_EQ(s.snapshot(), 777u);
  const u64 hash777 = s.state_hash();
  s.run_to(end);
  auto pinned_at = [&s](u64 step) {
    for (const Checkpoint& c : s.checkpoints())
      if (c.steps == step) return c.pinned;
    return false;
  };
  CHECK(pinned_at(1234));
  CHECK(pinned_at(777));
  CHECK(s.checkpoints_thinned() > 0);
  s.run_to(1234);
  CHECK_EQ(s.state_hash(), hash);
  s.run_to(777);
  CHECK_EQ(s.state_hash(), hash777);
  s.run_to(1300);
  s.run_to(1234);
  CHECK_EQ(s.state_hash(), hash);
}

#if defined(PENDULUM_PLANTED_BUGS)
#include "runtime/planted.h"
// The negative control for thinning: a dropped checkpoint whose pages are
// thrown away instead of folded into its successor must break the property.
TEST(thinning_that_drops_pages_breaks_the_reverse_property) {
  const wb::Bytes binary = churn_module();
  u64 thinned = 0, bytes = 0;
  CHECK_EQ(wrong_positions_with_budget(binary, "reference", 37, 1, thinned, bytes), 0);
  REQUIRE(planted::enable("thinning-drops-pages"));
  const int wrong = wrong_positions_with_budget(binary, "reference", 37, 1, thinned, bytes);
  planted::thinning_drops_pages = false;
  CHECK(wrong > 0);
  // And with no bound there is nothing to thin, so nothing to get wrong.
  REQUIRE(planted::enable("thinning-drops-pages"));
  const int unbounded = wrong_positions_with_budget(binary, "reference", 37, 0, thinned, bytes);
  planted::thinning_drops_pages = false;
  CHECK_EQ(unbounded, 0);
}
#endif
