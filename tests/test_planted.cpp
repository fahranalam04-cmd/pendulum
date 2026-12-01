// Negative control at the unit level: with a planted bug switched on, the
// engine must really misbehave. (That the conformance harness then reports
// it is checked by scripts/conformance.py --expect-failures.) Compiled only
// when PENDULUM_PLANTED_BUGS is on.
#include "helpers.h"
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
