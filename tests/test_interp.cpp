// The reference engine through the public surface: results, traps, the step
// count definition from docs/DESIGN.md section 4.1, and resumability.
#include <algorithm>

#include "helpers.h"
#include "runtime/thread.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

namespace {

// Functions used by several tests.
struct Programs {
  wb::Module m;
  Programs() {
    const u32 i_i = m.type({wb::kI32}, {wb::kI32});
    const u32 v_v = m.type({}, {});
    const u32 v_i = m.type({}, {wb::kI32});
    const u32 il_l = m.type({wb::kI32, wb::kI64}, {wb::kI64});

    // 0: count(n): loop that increments a local until it reaches n
    m.export_func("count", m.func(i_i,
        cat({{0x03, wb::kBlockVoid}, wb::local_get(1), wb::i32_const(1), {0x6A}, wb::local_tee(1), wb::local_get(0),
             {0x49}, wb::br_if(0), {wb::kEnd}, wb::local_get(1)}),
        {1, 1, wb::kI32}));
    // 1: pick(c): if c then 1 else 2
    m.export_func("pick", m.func(i_i,
        cat({wb::local_get(0), {0x04, wb::kI32}, wb::i32_const(1), {0x05}, wb::i32_const(2), {wb::kEnd}})));
    // 2: fib(n), doubly recursive
    m.export_func("fib", m.func(i_i,
        cat({wb::local_get(0), wb::i32_const(2), {0x49},              // n < 2
             {0x04, wb::kI32}, wb::local_get(0), {0x05},
             wb::local_get(0), wb::i32_const(1), {0x6B}, wb::call(2),
             wb::local_get(0), wb::i32_const(2), {0x6B}, wb::call(2), {0x6A},
             {wb::kEnd}})));
    // 3: div0(): 1 / 0
    m.export_func("div0", m.func(v_i, cat({wb::i32_const(1), wb::i32_const(0), {0x6E}})));
    // 4: forever(): loop br 0 end
    m.export_func("forever", m.func(v_v, cat({{0x03, wb::kBlockVoid}, wb::br(0), {wb::kEnd}})));
    // 5: runaway(): calls itself
    m.export_func("runaway", m.func(v_v, wb::call(5)));
    // 6: countdown(n, acc): tail-recursive, returns acc + n
    m.export_func("countdown", m.func(il_l,
        cat({wb::local_get(0), {0x45},                                 // n == 0
             {0x04, wb::kI64}, wb::local_get(1), {0x05},
             wb::local_get(0), wb::i32_const(1), {0x6B},
             wb::local_get(1), wb::i64_const(1), {0x7C},
             wb::op1(0x12, 6),                                         // return_call
             {wb::kEnd}})));
    // 7: early(): block (result i32) i32.const 3 br 0 end   -- skips the block's end
    m.export_func("early", m.func(v_i, cat({{0x02, wb::kI32}, wb::i32_const(3), wb::br(0), {wb::kEnd}})));
    // 8: calls(): pick(1) + pick(0)
    m.export_func("calls", m.func(v_i, cat({wb::i32_const(1), wb::call(1), wb::i32_const(0), wb::call(1), {0x6A}})));
  }
};

}  // namespace

TEST(interp_computes_results) {
  Programs p;
  World w;
  REQUIRE(w.load(p.m.build()));
  CHECK_EQ(w.call("count", {Value::i32(10)}).values[0].as_i32(), 10u);
  CHECK_EQ(w.call("pick", {Value::i32(7)}).values[0].as_i32(), 1u);
  CHECK_EQ(w.call("pick", {Value::i32(0)}).values[0].as_i32(), 2u);
  CHECK_EQ(w.call("fib", {Value::i32(20)}).values[0].as_i32(), 6765u);
  CHECK_EQ(w.call("early").values[0].as_i32(), 3u);
  CHECK_EQ(w.call("calls").values[0].as_i32(), 3u);
}

// One assertion per rule of the step-count definition.
TEST(step_count_follows_the_definition) {
  Programs p;
  World w;
  REQUIRE(w.load(p.m.build()));
  // if-true: local.get, if, i32.const, else (jumps past end), final end.
  CHECK_EQ(w.call("pick", {Value::i32(1)}).steps, 5ull);
  // if-false: local.get, if (jumps past else), i32.const, end, final end.
  CHECK_EQ(w.call("pick", {Value::i32(0)}).steps, 5ull);
  // A taken branch to a loop re-counts the loop instruction: 8 steps per
  // iteration (loop + 7), then end, local.get and the final end.
  CHECK_EQ(w.call("count", {Value::i32(1)}).steps, 11ull);
  CHECK_EQ(w.call("count", {Value::i32(3)}).steps, 27ull);
  CHECK_EQ(w.call("count", {Value::i32(1000)}).steps, 8003ull);
  // A taken branch to a block skips the block's end: block, const, br, final end.
  CHECK_EQ(w.call("early").steps, 4ull);
  // A call counts 1 and the callee's instructions count as they run:
  // const, call(+5), const, call(+5), add, final end.
  CHECK_EQ(w.call("calls").steps, 16ull);
  // A trapping instruction has not completed: two constants, then div traps.
  const InvokeResult trapped = w.call("div0");
  CHECK(trapped.trap == Trap::IntegerDivideByZero);
  CHECK_EQ(trapped.steps, 2ull);
}

TEST(fuel_stops_an_infinite_loop_at_exactly_the_limit) {
  Programs p;
  World w;
  REQUIRE(w.load(p.m.build()));
  for (u64 fuel : {0ull, 1ull, 7ull, 1000ull, 123457ull}) {
    const InvokeResult r = w.call("forever", {}, fuel);
    CHECK(r.trap == Trap::FuelExhausted);
    CHECK_EQ(r.steps, fuel);
  }
  // A budget that is exactly enough is enough.
  CHECK(w.call("pick", {Value::i32(1)}, 5).trap == Trap::None);
  CHECK(w.call("pick", {Value::i32(1)}, 4).trap == Trap::FuelExhausted);
}

TEST(runaway_recursion_traps_at_the_frame_limit) {
  Programs p;
  StoreLimits limits;
  limits.max_frames = 100;
  World w(limits);
  REQUIRE(w.load(p.m.build()));
  const InvokeResult r = w.call("runaway");
  CHECK(r.trap == Trap::StackExhausted);
  CHECK_EQ(r.steps, 99ull);  // the first frame is the entry; 99 calls completed, the 100th trapped
  // The store is still usable afterwards.
  CHECK_EQ(w.call("pick", {Value::i32(1)}).values[0].as_i32(), 1u);
  // With default limits it also ends in a trap rather than a host stack overflow.
  World big;
  REQUIRE(big.load(p.m.build()));
  CHECK(big.call("runaway").trap == Trap::StackExhausted);
}

TEST(value_stack_limit_is_enforced_at_calls) {
  // A function with 100 i64 locals cannot be entered when only 64 slots exist.
  wb::Module m;
  m.export_func("wide", m.func(m.type({}, {}), {}, {1, 100, wb::kI64}));
  StoreLimits limits;
  limits.max_slots = 64;
  World w(limits);
  REQUIRE(w.load(m.build()));
  CHECK(w.call("wide").trap == Trap::StackExhausted);
}

TEST(tail_calls_do_not_grow_the_frame_stack) {
  Programs p;
  StoreLimits limits;
  limits.max_frames = 4;
  World w(limits);
  REQUIRE(w.load(p.m.build()));
  const InvokeResult r = w.call("countdown", {Value::i32(1000000), Value::i64(5)});
  REQUIRE(r.trap == Trap::None);
  CHECK_EQ(r.values[0].as_i64(), 1000005ull);
}

TEST(memory_access_is_bounds_checked_with_64_bit_arithmetic) {
  wb::Module m;
  m.memory(1);
  const u32 i_i = m.type({wb::kI32}, {wb::kI32});
  const u32 ii_v = m.type({wb::kI32, wb::kI32}, {});
  // load(addr) with the largest possible offset: addr + 0xFFFFFFFF must not wrap.
  m.export_func("load_far", m.func(i_i, cat({wb::local_get(0), {0x28, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F}})));
  m.export_func("load", m.func(i_i, cat({wb::local_get(0), {0x28, 0x02, 0x00}})));
  m.export_func("store", m.func(ii_v, cat({wb::local_get(0), wb::local_get(1), {0x36, 0x02, 0x00}})));
  m.export_func("grow", m.func(i_i, cat({wb::local_get(0), {0x40, 0x00}})));
  World w;
  REQUIRE(w.load(m.build()));
  CHECK(w.call("store", {Value::i32(65532), Value::i32(0xDEADBEEF)}).trap == Trap::None);
  CHECK_EQ(w.call("load", {Value::i32(65532)}).values[0].as_i32(), 0xDEADBEEFu);
  CHECK(w.call("load", {Value::i32(65533)}).trap == Trap::MemoryOutOfBounds);
  CHECK(w.call("store", {Value::i32(65533), Value::i32(1)}).trap == Trap::MemoryOutOfBounds);
  CHECK(w.call("load", {Value::i32(0xFFFFFFFF)}).trap == Trap::MemoryOutOfBounds);
  CHECK(w.call("load_far", {Value::i32(1)}).trap == Trap::MemoryOutOfBounds);
  CHECK(w.call("load_far", {Value::i32(0xFFFFFFFF)}).trap == Trap::MemoryOutOfBounds);
  // A failed store leaves memory untouched, including the in-bounds prefix.
  CHECK_EQ(w.call("load", {Value::i32(65532)}).values[0].as_i32(), 0xDEADBEEFu);
  // Growing makes the address valid; a grow beyond the page cap returns -1.
  CHECK_EQ(w.call("grow", {Value::i32(1)}).values[0].as_i32(), 1u);
  CHECK(w.call("load", {Value::i32(65533)}).trap == Trap::None);
  CHECK_EQ(w.call("grow", {Value::i32(65535)}).values[0].as_i32(), 0xFFFFFFFFu);
}

TEST(memory_grow_respects_the_store_page_cap) {
  wb::Module m;
  m.memory(1);
  m.export_func("grow", m.func(m.type({wb::kI32}, {wb::kI32}), cat({wb::local_get(0), {0x40, 0x00}})));
  StoreLimits limits;
  limits.max_memory_pages = 3;
  World w(limits);
  REQUIRE(w.load(m.build()));
  CHECK_EQ(w.call("grow", {Value::i32(2)}).values[0].as_i32(), 1u);
  CHECK_EQ(w.call("grow", {Value::i32(1)}).values[0].as_i32(), 0xFFFFFFFFu);
  CHECK_EQ(w.call("grow", {Value::i32(0)}).values[0].as_i32(), 3u);
}

TEST(call_indirect_traps_are_distinguished) {
  wb::Module m;
  const u32 v_i = m.type({}, {wb::kI32});
  const u32 i_i = m.type({wb::kI32}, {wb::kI32});
  const u32 seven = m.func(v_i, wb::i32_const(7));
  const u32 ident = m.func(i_i, wb::local_get(0));
  m.table(4);
  m.elem(0, {seven, ident});
  // via(i): call_indirect (type v_i) table 0 at index i
  m.export_func("via", m.func(i_i, cat({wb::local_get(0), {0x11}, wb::uleb(v_i), {0x00}})));
  World w;
  REQUIRE(w.load(m.build()));
  CHECK_EQ(w.call("via", {Value::i32(0)}).values[0].as_i32(), 7u);
  CHECK(w.call("via", {Value::i32(1)}).trap == Trap::IndirectCallTypeMismatch);
  CHECK(w.call("via", {Value::i32(2)}).trap == Trap::UninitializedElement);
  CHECK(w.call("via", {Value::i32(4)}).trap == Trap::UndefinedElement);
  CHECK(w.call("via", {Value::i32(0xFFFFFFFF)}).trap == Trap::UndefinedElement);
}

// The property time travel rests on: an execution can be stopped at any step
// and continued, and the thread state at a step is plain data that can be
// copied out and put back.
TEST(execution_can_pause_at_every_step_and_resume) {
  Programs p;
  World w;
  REQUIRE(w.load(p.m.build()));
  const u32 fib = w.func("fib");
  const InvokeResult whole = w.call("fib", {Value::i32(12)});
  REQUIRE(whole.trap == Trap::None);
  const u64 total = whole.steps;
  CHECK(total > 1000);

  auto start = [&](Thread& t) {
    t.reset();
    t.slots[0] = 12;
    t.sp = 1;
    REQUIRE(enter_function(w.store, t, fib) == Trap::None);
  };

  Thread t(w.store.limits);
  for (u64 k = 0; k <= total; k += (k < 64 ? 1 : 37)) {
    start(t);
    RunResult r = run_reference(w.store, t, k);
    if (k < total) {
      REQUIRE(r.status == RunStatus::Paused);
      CHECK_EQ(t.steps, k);  // never overshoots
    }
    r = run_reference(w.store, t, kNoStepLimit);
    REQUIRE(r.status == RunStatus::Finished);
    CHECK_EQ(t.steps, total);
    CHECK_EQ(t.slots[0], 144ull);
    CHECK_EQ(t.sp, 1u);
  }
}

TEST(thread_state_at_a_step_is_deterministic_and_restorable) {
  Programs p;
  World w;
  REQUIRE(w.load(p.m.build()));
  const u32 fib = w.func("fib");
  struct Snapshot {
    std::vector<u64> slots;
    std::vector<Frame> frames;
    u64 steps;
  };
  auto run_to = [&](Thread& t, u64 k) {
    t.reset();
    t.slots[0] = 14;
    t.sp = 1;
    if (enter_function(w.store, t, fib) != Trap::None) return false;
    return run_reference(w.store, t, k).status == RunStatus::Paused;
  };
  auto snapshot = [](const Thread& t) {
    return Snapshot{std::vector<u64>(t.slots.get(), t.slots.get() + t.sp), t.frames, t.steps};
  };
  auto same = [](const Snapshot& a, const Snapshot& b) {
    return a.steps == b.steps && a.slots == b.slots && a.frames.size() == b.frames.size() &&
           std::equal(a.frames.begin(), a.frames.end(), b.frames.begin(), [](const Frame& x, const Frame& y) {
             return x.func == y.func && x.pc == y.pc && x.base == y.base;
           });
  };
  Thread a(w.store.limits), b(w.store.limits), c(w.store.limits);
  for (u64 k : {1ull, 2ull, 50ull, 999ull, 2500ull, 4000ull}) {
    REQUIRE(run_to(a, k));
    REQUIRE(run_to(b, k));
    const Snapshot sa = snapshot(a);
    CHECK(same(sa, snapshot(b)));  // two runs to the same step agree exactly
    // Restore the copy into a third thread and finish from there.
    c.reset();
    std::copy(sa.slots.begin(), sa.slots.end(), c.slots.get());
    c.sp = static_cast<u32>(sa.slots.size());
    c.frames = sa.frames;
    c.steps = sa.steps;
    REQUIRE(run_reference(w.store, c, kNoStepLimit).status == RunStatus::Finished);
    REQUIRE(run_reference(w.store, a, kNoStepLimit).status == RunStatus::Finished);
    CHECK_EQ(c.slots[0], 377ull);
    CHECK_EQ(c.steps, a.steps);
  }
}
