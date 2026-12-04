// Negative control at the unit level: with a planted bug switched on, the
// engine must really misbehave. (That the conformance harness then reports
// it is checked by scripts/conformance.py --expect-failures.) Compiled only
// when PENDULUM_PLANTED_BUGS is on.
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
