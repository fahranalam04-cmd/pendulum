// Negative control at the unit level: with a planted bug switched on, the
// engine must really misbehave. (That the conformance harness then reports
// it is checked by scripts/conformance.py --expect-failures.) Compiled only
// when PENDULUM_PLANTED_BUGS is on.
#include "debug/session.h"
#include "helpers.h"
#include "runtime/fast.h"
#include "runtime/planted.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

TEST(planted_bugs_change_behaviour_only_when_enabled) {
  wb::Module m;
  const u32 t = m.type({}, {wb::kF32});
  // f32.min(+0, -0)
  m.export_func("min", m.func(t, {0x43, 0, 0, 0, 0, 0x43, 0, 0, 0, 0x80, 0x96}));
  World w;
  REQUIRE(w.load(m.build()));
  CHECK_EQ(w.call("min").values[0].as_i32(), 0x80000000u);
  REQUIRE(planted::enable("min-zero-sign"));
  CHECK_EQ(w.call("min").values[0].as_i32(), 0x00000000u);
  planted::min_ignores_zero_sign = false;
  CHECK_EQ(w.call("min").values[0].as_i32(), 0x80000000u);
  CHECK(!planted::enable("no-such-bug"));
}

// The two bugs that exist only in the fast engine. One changes a result; the
// other changes nothing but the step count, which is what the step-count
// comparison between engines is for.
TEST(fast_engine_planted_bugs_change_what_they_claim_to) {
  wb::Module m;
  const u32 t = m.type({wb::kI32}, {wb::kI32});
  // below(x): block (result i32)  1  x  -3 (as unsigned: 4294967293)  i32.lt_u  br_if 0  drop  0  end
  m.export_func("below", m.func(t, cat({{0x02, wb::kI32}, wb::i32_const(1), wb::local_get(0), wb::i32_const(-3), {0x49},
                                        wb::br_if(0), {0x1A}, wb::i32_const(0), {wb::kEnd}})));
  const wb::Bytes binary = m.build();
  struct Result {
    u32 value;
    u64 steps;
  };
  auto run = [&](const char* engine) {
    World w;
    const bool ready = select_engine(w.store, engine) && w.load(binary);
    CHECK(ready);
    if (!ready) return Result{99, 0};
    const InvokeResult r = w.call("below", {Value::i32(5)});
    return Result{r.values.empty() ? 99u : r.values[0].as_i32(), r.steps};
  };
  const Result reference = run("reference");
  const Result correct = run("fast-switch");
  CHECK_EQ(reference.value, 1u);  // 5 < 4294967293 unsigned
  CHECK_EQ(correct.value, 1u);
  CHECK_EQ(correct.steps, reference.steps);

  REQUIRE(planted::enable("fast-branch-signedness"));
  const Result signedness = run("fast-switch");
  planted::fast_branch_signedness = false;
  CHECK_EQ(signedness.value, 0u);  // 5 < -3 signed is false: a wrong result

  REQUIRE(planted::enable("fast-fused-branch-steps"));
  const Result miscount = run("fast-switch");
  planted::fast_fused_branch_steps = false;
  CHECK_EQ(miscount.value, 1u);  // the right result ...
  CHECK(miscount.steps != reference.steps);  // ... in the wrong number of steps

  // Neither touches the reference engine, and both are off again.
  CHECK_EQ(run("fast-switch").steps, reference.steps);
}

// The two bugs planted in time travel. Each must make "go back, compare
// with a fresh run forward" fail on a program that writes across page
// boundaries and reads what a host function wrote.
namespace {

wb::Bytes scribbler() {
  wb::Module m;
  const u32 i_i = m.type({wb::kI32}, {wb::kI32});
  const u32 ii_i = m.type({wb::kI32, wb::kI32}, {wb::kI32});
  const u32 fill = m.import_func("env", "fill", ii_i);
  m.memory(1);
  // scribble(n): for i in 0..n: mem32[4094 + 4096 * (i & 3)] += i   (every store straddles two pages)
  //              every 8th round: fill(100 + i, 16), then add up what it wrote
  m.export_func("scribble", m.func(i_i,
      cat({{0x02, wb::kBlockVoid, 0x03, wb::kBlockVoid},
           wb::local_get(1), wb::local_get(0), {0x4F}, wb::br_if(1),
           wb::local_get(1), wb::i32_const(3), {0x71}, wb::i32_const(12), {0x74}, wb::i32_const(4094), {0x6A}, wb::local_tee(3),
           wb::local_get(3), {0x28, 0x00, 0x00}, wb::local_get(1), {0x6A}, {0x36, 0x00, 0x00},
           wb::local_get(1), wb::i32_const(7), {0x71}, {0x45}, {0x04, wb::kBlockVoid},
           wb::local_get(1), wb::i32_const(100), {0x6A}, wb::i32_const(16), wb::call(fill), {0x1A},
           wb::local_get(2), wb::local_get(1), wb::i32_const(100), {0x6A}, {0x28, 0x00, 0x00}, {0x6A}, wb::local_set(2),
           {wb::kEnd},
           wb::local_get(1), wb::i32_const(1), {0x6A}, wb::local_set(1),
           wb::br(0), {wb::kEnd, wb::kEnd},
           wb::local_get(2), wb::i32_const(4094), {0x28, 0x00, 0x00}, {0x6A}}),
      {1, 3, wb::kI32}));
  (void)fill;
  return m.build();
}

struct Scribble {
  World w;
  u32 seed = 77;
  bool ok = false;
  explicit Scribble(const wb::Bytes& binary) {
    w.linker.define_host_func(w.store, "env", "fill", FuncType{{ValType::i32(), ValType::i32()}, {ValType::i32()}},
                              [this](HostContext& cx, std::span<const Value> args, std::span<Value> results) {
                                Memory& mem = *cx.caller->memory_ptrs[0];
                                u8* p = mem.write_ptr(args[0].as_i32(), args[1].as_i32());
                                for (u32 i = 0; i < args[1].as_i32(); ++i) p[i] = static_cast<u8>(seed = seed * 1103515245u + 12345u);
                                results[0] = Value::i32(0);
                                return Trap::None;
                              });
    ok = w.load(binary);
  }
};

// How many of a fixed set of (N, k) positions disagree with a fresh run.
int disagreements(const wb::Bytes& binary) {
  Scribble back(binary);
  if (!back.ok) return -1;
  SessionOptions options;
  options.checkpoint_interval = 97;
  Session s(back.w.store, options);
  s.start(back.w.func("scribble"), std::vector<Value>{Value::i32(200)});
  s.run();
  const u64 end = s.now();
  int bad = 0;
  for (u64 n = end; n > 200; n -= end / 9) {
    for (u64 k : std::initializer_list<u64>{1, 50, 180}) {
      s.run_to(n);
      s.run_to(n - k);
      Scribble fresh(binary);
      SessionOptions plain;
      plain.time_travel = false;
      Session f(fresh.w.store, plain);
      f.start(fresh.w.func("scribble"), std::vector<Value>{Value::i32(200)});
      f.run_to(n - k);
      bad += s.state_hash() != f.state_hash();
    }
  }
  return bad;
}

}  // namespace

TEST(time_travel_planted_bugs_break_the_reverse_property) {
  const wb::Bytes binary = scribbler();
  CHECK_EQ(disagreements(binary), 0);

  REQUIRE(planted::enable("dirty-page-not-tracked"));
  const int untracked = disagreements(binary);
  planted::dirty_page_not_tracked = false;
  CHECK(untracked > 0);

  REQUIRE(planted::enable("host-writes-not-logged"));
  const int unlogged = disagreements(binary);
  planted::host_writes_not_logged = false;
  CHECK(unlogged > 0);

  CHECK_EQ(disagreements(binary), 0);
}

// The bug milestone 4 found and fixed, planted back: landing in catch_all_ref
// pushes the exception's values under the reference. The reference engine
// still returns the right answer (it works from the top of the stack); the
// fast engine reads the reference where the validator says it is, finds the
// payload there, and goes wrong. That is why only a comparison of the two
// engines, or of the fast engine with wasmtime, can see it.
TEST(catch_all_planted_bug_shows_on_the_fast_engine_only) {
  wb::Module m;
  const u32 i_v = m.type({wb::kI32}, {});
  const u32 i_i = m.type({wb::kI32}, {wb::kI32});
  const u32 tag = m.tag(i_v);
  const u32 thrower = m.func(i_v, cat({wb::local_get(0), wb::op1(0x08, tag)}));
  // block (result i32)
  //   try_table (catch tag 0)
  //     block (result exnref)
  //       try_table (catch_all_ref 0)  local.get 0  call thrower  end
  //       unreachable
  //     end
  //     throw_ref
  //   end
  //   unreachable
  // end
  m.export_func("rethrow", m.func(i_i, cat({{0x02, wb::kI32}, {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00},
                                            {0x02, 0x69}, {0x1F, wb::kBlockVoid, 0x01, 0x03, 0x00}, wb::local_get(0),
                                            wb::call(thrower), {wb::kEnd}, {0x00}, {wb::kEnd}, {0x0A}, {wb::kEnd},
                                            {0x00}, {wb::kEnd}})));
  const wb::Bytes binary = m.build();
  auto run = [&](const char* engine) {
    World w;
    const bool ready = select_engine(w.store, engine) && w.load(binary);
    CHECK(ready);
    if (!ready) return InvokeResult{};
    return w.call("rethrow", {Value::i32(7)});
  };
  auto returned_seven = [](const InvokeResult& r) {
    return r.trap == Trap::None && r.values.size() == 1 && r.values[0].as_i32() == 7u;
  };
  CHECK(returned_seven(run("reference")));
  CHECK(returned_seven(run("fast-switch")));

  REQUIRE(planted::enable("catch-all-receives-values"));
  const InvokeResult reference = run("reference");
  const InvokeResult fast = run("fast-switch");
  planted::catch_all_receives_values = false;
  CHECK(returned_seven(reference));  // the reference engine alone does not show it
  CHECK(!returned_seven(fast));      // the fast engine does

  CHECK(returned_seven(run("fast-switch")));
}
