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
