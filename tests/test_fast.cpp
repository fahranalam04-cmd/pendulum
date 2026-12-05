// The fast engine against the reference engine: the same results, the same
// traps, the same step counts, and the same thread state at every step an
// execution is stopped on. The programs are chosen for the places where a
// register-style translation can go wrong: values still "in" a local when
// the local is overwritten, values moved by branches and returns, fused
// comparisons, traps in the middle of a straight-line run, and code the fast
// engine hands to the reference engine.
#include <algorithm>

#include "helpers.h"
#include "runtime/fast.h"
#include "runtime/planted.h"
#include "runtime/thread.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

namespace {

const wb::Bytes kLg0 = wb::local_get(0), kLg1 = wb::local_get(1), kLg2 = wb::local_get(2);

struct Call {
  const char* name;
  std::vector<Value> args;
};

// Built in one go so that function indices are known while writing bodies.
struct Zoo {
  wb::Module m;
  std::vector<Call> calls;

  Zoo() {
    const u32 i_i = m.type({wb::kI32}, {wb::kI32});
    const u32 ii_i = m.type({wb::kI32, wb::kI32}, {wb::kI32});
    const u32 ii_ii = m.type({wb::kI32, wb::kI32}, {wb::kI32, wb::kI32});
    const u32 v_i = m.type({}, {wb::kI32});
    const u32 l_l = m.type({wb::kI64}, {wb::kI64});
    const u32 il_l = m.type({wb::kI32, wb::kI64}, {wb::kI64});
    const u32 i_d = m.type({wb::kI32}, {wb::kF64});
    const u32 i_v = m.type({wb::kI32}, {});

    const u32 host_add = m.import_func("env", "add3", i_i);  // function 0
    m.memory(1);
    m.table(8);
    const u32 g = m.global(wb::kI32, true, wb::i32_const(5));
    const u32 tag = m.tag(i_v);
    u32 next = 1;  // index the next m.func() will get

    auto def = [&](const char* name, u32 type, wb::Bytes body, wb::Bytes locals = {0}) {
      const u32 index = m.func(type, std::move(body), std::move(locals));
      m.export_func(name, index);
      next = index + 1;
      return index;
    };
    auto i32s = [](std::initializer_list<u32> v) {
      std::vector<Value> out;
      for (u32 x : v) out.push_back(Value::i32(x));
      return out;
    };

    // count(n): a loop whose back edge is a fused compare-and-branch.
    const u32 count = def("count", i_i,
        cat({{0x03, wb::kBlockVoid}, kLg1, wb::i32_const(1), {0x6A}, wb::local_tee(1), kLg0, {0x49}, wb::br_if(0),
             {wb::kEnd}, kLg1}),
        {1, 1, wb::kI32});
    calls.push_back({"count", i32s({1})});
    calls.push_back({"count", i32s({300})});

    // fib(n): calls, returns, if/else with a result.
    const u32 fib = next;
    def("fib", i_i,
        cat({kLg0, wb::i32_const(2), {0x49}, {0x04, wb::kI32}, kLg0, {0x05},
             kLg0, wb::i32_const(1), {0x6B}, wb::call(fib),
             kLg0, wb::i32_const(2), {0x6B}, wb::call(fib), {0x6A}, {wb::kEnd}}));
    calls.push_back({"fib", i32s({11})});

    // old(x) - new(x) where the first operand is read before x is
    // overwritten: must be -1, and is 0 if the pending read is lost.
    def("hazard_set", i_i,
        cat({kLg0, kLg0, wb::i32_const(1), {0x6A}, wb::local_set(0), kLg0, {0x6B}}));
    calls.push_back({"hazard_set", i32s({41})});
    // The same with local.tee, and the value read again afterwards.
    def("hazard_tee", i_i, cat({kLg0, wb::i32_const(5), wb::local_tee(0), {0x6A}, kLg0, {0x6A}}));
    calls.push_back({"hazard_tee", i32s({100})});
    // A value computed straight into a local that an older operand still names.
    def("hazard_forward", ii_i,
        cat({kLg0, kLg0, kLg1, {0x6C}, wb::local_set(0), kLg0, {0x6B}}));
    calls.push_back({"hazard_forward", i32s({7, 9})});

    // swap(a, b) = (b, a): the results overwrite the locals they are read from.
    const u32 swap = def("swap", ii_ii, cat({kLg1, kLg0}));
    calls.push_back({"swap", i32s({3, 4})});
    // The same through an explicit return from inside a block.
    def("swap_return", ii_ii, cat({{0x02, wb::kBlockVoid}, kLg1, kLg0, {0x0F}, {wb::kEnd}, kLg0, kLg1}));
    calls.push_back({"swap_return", i32s({3, 4})});

    // carry(c): a br_if that carries a value past another operand.
    def("carry", i_i,
        cat({wb::i32_const(100), {0x02, wb::kI32}, wb::i32_const(1), wb::i32_const(2), kLg0, wb::br_if(0), {0x6A},
             {wb::kEnd}, {0x6A}}));
    calls.push_back({"carry", i32s({0})});
    calls.push_back({"carry", i32s({1})});
    // The carried value is a local and a comparison decides.
    def("carry_cmp", ii_i,
        cat({{0x02, wb::kI32}, wb::i32_const(9), kLg1, kLg0, wb::i32_const(10), {0x48}, wb::br_if(0), {0x6A},
             {wb::kEnd}}));
    calls.push_back({"carry_cmp", i32s({3, 50})});
    calls.push_back({"carry_cmp", i32s({30, 50})});

    // br_table without and with carried values.
    def("table_plain", i_i,
        cat({{0x02, wb::kBlockVoid, 0x02, wb::kBlockVoid, 0x02, wb::kBlockVoid}, kLg0, {0x0E, 0x02, 0x00, 0x01, 0x02},
             {wb::kEnd}, wb::i32_const(10), {0x0F}, {wb::kEnd}, wb::i32_const(20), {0x0F}, {wb::kEnd},
             wb::i32_const(30)}));
    for (u32 i : {0u, 1u, 2u, 3u, 0xFFFFFFFFu}) calls.push_back({"table_plain", i32s({i})});
    def("table_carry", i_i,
        cat({{0x02, wb::kI32, 0x02, wb::kI32}, wb::i32_const(7), wb::i32_const(8), kLg0, {0x0E, 0x01, 0x00, 0x01},
             {wb::kEnd}, wb::i32_const(100), {0x6A}, {wb::kEnd}}));
    for (u32 i : {0u, 1u, 9u}) calls.push_back({"table_carry", i32s({i})});

    def("sel", i_i, cat({wb::i32_const(11), wb::i32_const(22), kLg0, {0x1B}}));
    calls.push_back({"sel", i32s({0})});
    calls.push_back({"sel", i32s({7})});

    // gcount(n): a global updated in a loop.
    def("gcount", i_i,
        cat({{0x03, wb::kBlockVoid}, wb::op1(0x23, g), wb::i32_const(3), {0x6A}, wb::op1(0x24, g),
             kLg0, wb::i32_const(1), {0x6B}, wb::local_tee(0), wb::br_if(0), {wb::kEnd}, wb::op1(0x23, g)}));
    calls.push_back({"gcount", i32s({40})});

    // mem(addr, v): stores and loads of several widths; traps out of bounds.
    def("mem", ii_i,
        cat({kLg0, kLg1, {0x36, 0x02, 0x04}, kLg0, {0x28, 0x02, 0x04}, kLg0, {0x2D, 0x00, 0x04}, {0x6A},
             kLg0, {0x2E, 0x01, 0x04}, {0x6A}, kLg0, wb::i32_const(-1), {0x3A, 0x00, 0x00}, kLg0, {0x2C, 0x00, 0x00},
             {0x6A}}));
    calls.push_back({"mem", i32s({16, 0x8234F6F8u})});
    calls.push_back({"mem", i32s({65528, 1})});   // the store fits, exactly
    calls.push_back({"mem", i32s({65529, 1})});   // the store traps
    calls.push_back({"mem", i32s({0xFFFFFFFFu, 1})});
    // A load that traps after two stores in the same straight-line run.
    def("mem_late", i_i,
        cat({wb::i32_const(0), wb::i32_const(1), {0x36, 0x02, 0x00}, wb::i32_const(8), wb::i32_const(2),
             {0x36, 0x02, 0x00}, kLg0, {0x28, 0x02, 0x00}, wb::i32_const(0), {0x28, 0x02, 0x00}, {0x6A}}));
    calls.push_back({"mem_late", i32s({8})});
    calls.push_back({"mem_late", i32s({70000})});

    // divmid(a, b): a division that traps in the middle of a segment.
    def("divmid", ii_i,
        cat({kLg0, wb::i32_const(1), {0x6A}, wb::local_set(0), kLg0, kLg1, {0x6D}, kLg0, {0x6A}}));
    calls.push_back({"divmid", i32s({20, 3})});
    calls.push_back({"divmid", i32s({20, 0})});
    calls.push_back({"divmid", i32s({0x7FFFFFFFu, 0xFFFFFFFFu})});  // overflow

    // 64-bit constants that do and do not fit a sign-extended 32-bit immediate.
    def("i64imm", l_l,
        cat({kLg0, wb::i64_const(-1), {0x7C}, wb::i64_const(0x80000000ll), {0x85}, wb::i64_const(0xFFFFFFFFll), {0x83},
             wb::i64_const(5), {0x7E}, wb::i64_const(-0x80000000ll), {0x7C}, wb::i64_const(0x123456789All), {0x84}}));
    calls.push_back({"i64imm", {Value::i64(0)}});
    calls.push_back({"i64imm", {Value::i64(0xFFFFFFFF00000001ull)}});

    // cmp(a, b): every comparison, fused with `if` (two registers) and with
    // br_if (an immediate), collected into a bit mask.
    {
      wb::Bytes body;
      for (u8 op = 0x46; op <= 0x4F; ++op) {
        body = cat({body, kLg2, wb::i32_const(1), {0x74}, kLg0, kLg1, {op}, {0x04, wb::kI32}, wb::i32_const(1), {0x05},
                    wb::i32_const(0), {wb::kEnd}, {0x72}, wb::local_set(2)});
        body = cat({body, kLg2, wb::i32_const(1), {0x74}, wb::local_set(2), {0x02, wb::kBlockVoid}, kLg0,
                    wb::i32_const(-3), {op}, wb::br_if(0), kLg2, wb::i32_const(1), {0x72}, wb::local_set(2),
                    {wb::kEnd}});
      }
      body = cat({body, kLg2, wb::i32_const(1), {0x74}, kLg0, {0x45}, {0x04, wb::kI32}, wb::i32_const(1), {0x05},
                  wb::i32_const(0), {wb::kEnd}, {0x72}});
      def("cmp", ii_i, body, {1, 1, wb::kI32});
    }
    for (u32 a : {0u, 1u, 5u, 0xFFFFFFFDu, 0x80000000u, 0x7FFFFFFFu})
      for (u32 b : {0u, 5u, 0xFFFFFFFDu, 0x80000000u}) calls.push_back({"cmp", i32s({a, b})});

    // big(x): 70,000 locals, too large a frame for the fast engine; it calls
    // fib, and is called from a function the fast engine does run.
    const u32 big = def("big", i_i, cat({kLg0, wb::call(fib), wb::i32_const(1), {0x6A}}),
                        cat({{1}, wb::uleb(70000), {wb::kI64}}));
    def("call_big", i_i, cat({kLg0, wb::call(big), wb::i32_const(2), {0x6C}, kLg0, wb::call(count), {0x6A}}));
    calls.push_back({"big", i32s({9})});
    calls.push_back({"call_big", i32s({9})});

    // Indirect calls: in range, null, out of range, wrong type.
    m.elem(0, {count, fib, swap});
    def("ind", ii_i, cat({kLg1, kLg0, {0x11}, wb::uleb(i_i), {0x00}}));
    for (u32 i : {0u, 1u, 2u, 3u, 99u}) calls.push_back({"ind", i32s({i, 6})});

    // Tail calls, to a wasm function and to a host function.
    const u32 tailsum = next;
    def("tailsum", il_l,
        cat({kLg0, {0x45}, {0x04, wb::kI64}, kLg1, {0x05}, kLg0, wb::i32_const(1), {0x6B}, kLg1, wb::i64_const(3),
             {0x7C}, wb::op1(0x12, tailsum), {wb::kEnd}}));
    calls.push_back({"tailsum", {Value::i32(50), Value::i64(1)}});
    def("host", i_i, cat({kLg0, wb::call(host_add), wb::i32_const(1), {0x6A}, wb::call(host_add)}));
    def("host_tail", i_i, cat({kLg0, wb::i32_const(2), {0x6C}, wb::op1(0x12, host_add)}));
    calls.push_back({"host", i32s({10})});
    calls.push_back({"host_tail", i32s({10})});

    // Exceptions: thrown and caught in one function, and across a call.
    const u32 thrower = def("thrower", i_v, cat({kLg0, wb::op1(0x08, tag)}));
    def("catch_local", i_i,
        cat({{0x02, wb::kI32}, {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00}, kLg0, wb::i32_const(1), {0x6A},
             wb::op1(0x08, tag), {wb::kEnd}, wb::i32_const(-1), {wb::kEnd}, wb::i32_const(1000), {0x6A}}));
    def("catch_call", i_i,
        cat({{0x02, wb::kI32}, {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00}, kLg0, wb::call(thrower),
             {wb::kEnd}, wb::i32_const(-1), {wb::kEnd}, kLg0, wb::call(fib), {0x6A}}));
    calls.push_back({"catch_local", i32s({5})});
    calls.push_back({"catch_call", i32s({8})});
    calls.push_back({"thrower", i32s({8})});  // uncaught
    // The same with a function too large for the fast engine in between: the
    // exception unwinds out of a frame the reference engine is running, into
    // a handler in a frame the fast engine then continues.
    const u32 big_thrower = def("big_thrower", i_v, cat({kLg0, wb::call(thrower)}),
                                cat({{1}, wb::uleb(70000), {wb::kI64}}));
    def("catch_big", i_i,
        cat({{0x02, wb::kI32}, {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00}, kLg0, wb::call(big_thrower),
             {wb::kEnd}, wb::i32_const(-1), {wb::kEnd}, kLg0, wb::call(fib), {0x6A}}));
    calls.push_back({"catch_big", i32s({8})});
    calls.push_back({"big_thrower", i32s({8})});  // uncaught, through the large frame

    // catch_all on a tag that carries a value: the handler receives nothing,
    // so the stack at the landing point is one slot lower than the payload
    // would make it. And catch_all_ref followed by throw_ref: the reference
    // must be where the validator says it is. (Both engines used to agree on
    // results here while disagreeing about the stack; the comparison of
    // stopped states below is what sees that.)
    def("catch_all", i_i,
        cat({{0x02, wb::kBlockVoid}, {0x1F, wb::kBlockVoid, 0x01, 0x02, 0x00}, kLg0, wb::call(thrower), {wb::kEnd},
             wb::i32_const(-1), {0x0F}, {wb::kEnd}, kLg0, wb::i32_const(1000), {0x6A}}));
    def("rethrow_ref", i_i,
        cat({{0x02, wb::kI32}, {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00}, {0x02, 0x69},
             {0x1F, wb::kBlockVoid, 0x01, 0x03, 0x00}, kLg0, wb::call(thrower), {wb::kEnd}, {0x00}, {wb::kEnd}, {0x0A},
             {wb::kEnd}, {0x00}, {wb::kEnd}}));
    calls.push_back({"catch_all", i32s({5})});
    calls.push_back({"rethrow_ref", i32s({7})});

    // Memory grown by an instruction the reference engine runs, then used.
    def("grow", v_i,
        cat({wb::i32_const(1), {0x40, 0x00}, {0x1A}, wb::i32_const(70000), wb::i32_const(42), {0x36, 0x02, 0x00},
             wb::i32_const(70000), {0x28, 0x02, 0x00}, {0x3F, 0x00}, {0x6A}}));
    calls.push_back({"grow", {}});

    // A v128 local: two slots, handled by copies and reference-engine SIMD.
    def("vec", i_i,
        cat({kLg0, {0xFD, 0x11}, wb::local_set(1), kLg0, wb::i32_const(1), {0x6A}, wb::local_set(0), kLg1,
             {0xFD, 0x1B, 0x02}, kLg0, {0x6A}}),
        {1, 1, wb::kV128});
    calls.push_back({"vec", i32s({77})});

    // Dead code after a return, containing a block and a branch.
    def("dead", i_i,
        cat({{0x02, wb::kBlockVoid}, kLg0, wb::br_if(0), wb::i32_const(1), {0x0F}, {wb::kEnd}, wb::i32_const(2), {0x0F},
             {0x02, wb::kBlockVoid}, wb::br(0), {wb::kEnd}, {0x00}}));
    calls.push_back({"dead", i32s({0})});
    calls.push_back({"dead", i32s({1})});
    def("trap", v_i, cat({wb::i32_const(1), {0x1A}, {0x00}}));
    calls.push_back({"trap", {}});

    // Floating point in a loop, with a float comparison deciding the branch
    // and a truncation that can trap.
    def("fsum", i_d,
        cat({{0x03, wb::kBlockVoid}, kLg1, kLg0, {0xB7}, {0x44, 0, 0, 0, 0, 0, 0, 0xE0, 0x3F}, {0xA2}, {0xA0},
             wb::local_set(1), kLg0, wb::i32_const(1), {0x6B}, wb::local_tee(0), {0xB7},
             {0x44, 0, 0, 0, 0, 0, 0, 0, 0}, {0x64}, wb::br_if(0), {wb::kEnd}, kLg1}),
        {1, 1, wb::kF64});
    calls.push_back({"fsum", i32s({25})});
    def("ftrunc", i_i, cat({kLg0, {0xB7}, {0x44, 0, 0, 0, 0, 0, 0, 0xF0, 0x41}, {0xA2}, {0xAA}}));
    calls.push_back({"ftrunc", i32s({0})});
    calls.push_back({"ftrunc", i32s({1})});  // 2^32: out of range, traps

    // collatz(n): nested control with an if/else whose arms set a local.
    def("collatz", i_i,
        cat({{0x02, wb::kBlockVoid, 0x03, wb::kBlockVoid}, kLg0, wb::i32_const(1), {0x4D}, wb::br_if(1),
             kLg0, wb::i32_const(1), {0x71}, {0x04, wb::kBlockVoid}, kLg0, wb::i32_const(3), {0x6C}, wb::i32_const(1),
             {0x6A}, wb::local_set(0), {0x05}, kLg0, wb::i32_const(1), {0x76}, wb::local_set(0), {wb::kEnd},
             kLg1, wb::i32_const(1), {0x6A}, wb::local_set(1), wb::br(0), {wb::kEnd, wb::kEnd}, kLg1}),
        {1, 1, wb::kI32});
    calls.push_back({"collatz", i32s({27})});
  }
};

// Where an invocation ended, as far as the two engines must agree.
struct Outcome {
  Trap trap = Trap::None;
  std::vector<Value> values;
  u64 steps = 0;
  std::vector<u64> slots;  // only when the run was stopped by the step limit
  std::vector<Frame> frames;
  u64 memory_sum = 0;
};

bool same_frames(const std::vector<Frame>& a, const std::vector<Frame>& b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const Frame& x, const Frame& y) {
    return x.func == y.func && x.pc == y.pc && x.base == y.base;
  });
}

bool same_values(const std::vector<Value>& a, const std::vector<Value>& b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](const Value& x, const Value& y) { return x.lo == y.lo && x.hi == y.hi; });
}

struct Machine {
  World w;
  bool ok = false;

  Machine(const wb::Bytes& binary, const std::string& engine) {
    if (!select_engine(w.store, engine)) return;
    w.linker.define_host_func(w.store, "env", "add3", FuncType{{ValType::i32()}, {ValType::i32()}},
                              [](HostContext&, std::span<const Value> args, std::span<Value> results) {
                                results[0] = Value::i32(static_cast<u32>(args[0].lo) + 3);
                                return Trap::None;
                              });
    ok = w.load(binary);
  }

  Outcome run(const Call& c, u64 limit = kNoStepLimit) {
    const InvokeResult r = w.call(c.name, c.args, limit);
    Outcome o;
    o.trap = r.trap;
    o.values = r.values;
    o.steps = r.steps;
    const Thread& t = *w.store.main_thread;
    o.frames = t.frames;
    if (r.trap == Trap::FuelExhausted) o.slots.assign(t.slots.get(), t.slots.get() + t.sp);
    const Memory& mem = *w.store.memories[0];
    for (u64 i = 0; i < mem.size(); i += 8) {
      u64 word;
      std::memcpy(&word, mem.data() + i, 8);
      o.memory_sum = o.memory_sum * 1099511628211ull + word;
    }
    return o;
  }
};

std::vector<std::string> fast_engines() {
  std::vector<std::string> out;
  for (const char* name : {"fast-switch", "fast-switch-plain", "fast-goto", "fast-goto-plain", "fast-tail",
                           "fast-tail-plain"}) {
    Store probe;
    if (select_engine(probe, name)) out.push_back(name);
  }
  return out;
}

}  // namespace

TEST(fast_engine_has_a_portable_dispatch_and_reports_the_others) {
  CHECK(dispatch_available(Dispatch::Switch));
  Store s;
  CHECK(select_engine(s, "reference"));
  CHECK(s.fast == nullptr);
  CHECK(select_engine(s, "fast"));
  REQUIRE(s.fast != nullptr);
  CHECK(s.fast->options.dispatch == best_dispatch());
  CHECK(select_engine(s, "fast-switch-plain"));
  CHECK(!s.fast->options.fusion);
  CHECK(!select_engine(s, "faster"));
  CHECK(!select_engine(s, "-plain"));
#if defined(__GNUC__) && !defined(PENDULUM_PORTABLE_DISPATCH_ONLY)
  // The threaded variants exist on the compilers that can build them.
  CHECK(dispatch_available(Dispatch::Goto));
#endif
#if defined(PENDULUM_PORTABLE_DISPATCH_ONLY)
  // The build every compiler can make: nothing but the switch.
  CHECK(!dispatch_available(Dispatch::Goto));
  CHECK(!dispatch_available(Dispatch::Tail));
  CHECK(best_dispatch() == Dispatch::Switch);
#endif
}

TEST(fast_engine_agrees_with_the_reference_engine_on_results_traps_and_steps) {
  const Zoo zoo;
  const wb::Bytes binary = zoo.m.build();
  const std::vector<std::string> engines = fast_engines();
  REQUIRE(engines.size() >= 2);
  for (const std::string& engine : engines) {
    Machine ref(binary, "reference"), fast(binary, engine);
    REQUIRE(ref.ok && fast.ok);
    for (const Call& c : zoo.calls) {
      const Outcome a = ref.run(c), b = fast.run(c);
      const bool same = a.trap == b.trap && same_values(a.values, b.values) && a.steps == b.steps &&
                        same_frames(a.frames, b.frames) && a.memory_sum == b.memory_sum;
      if (!same)
        std::printf("  %s: %s(%llu...) differs: trap %d/%d steps %llu/%llu\n", engine.c_str(), c.name,
                    static_cast<unsigned long long>(c.args.empty() ? 0 : c.args[0].lo), static_cast<int>(a.trap),
                    static_cast<int>(b.trap), static_cast<unsigned long long>(a.steps),
                    static_cast<unsigned long long>(b.steps));
      CHECK(same);
    }
    // Only the two functions with 70,000 locals are beyond the fast engine,
    // and the programs did run on it rather than on the reference engine.
    const FastState& fs = *fast.w.store.fast;
    CHECK_EQ(fs.functions_unusable, 2ull);
    CHECK(fs.functions_translated > 25);
    CHECK(fs.fallback_instrs < fs.source_instrs / 10);
  }
}

// The property time travel rests on, for the fast engine: stopped on any
// step, the thread is exactly where the reference engine would be.
TEST(fast_engine_stops_on_every_step_in_the_reference_engines_state) {
  const Zoo zoo;
  const wb::Bytes binary = zoo.m.build();
  for (const std::string& engine : fast_engines()) {
    Machine ref(binary, "reference"), fast(binary, engine);
    REQUIRE(ref.ok && fast.ok);
    u64 stops = 0;
    for (const Call& c : zoo.calls) {
      // Each machine keeps its memory and globals between calls, so both are
      // driven through the same sequence of invocations.
      const u64 total = ref.run(c).steps;
      (void)fast.run(c);
      for (u64 k = 0; k <= total + 1; k += (total < 400 ? 1 : 7)) {
        const Outcome a = ref.run(c, k), b = fast.run(c, k);
        const bool same = a.trap == b.trap && a.steps == b.steps && same_values(a.values, b.values) &&
                          same_frames(a.frames, b.frames) && a.slots == b.slots && a.memory_sum == b.memory_sum;
        if (!same) {
          std::printf("  %s: %s stopped at %llu differs (trap %d/%d, steps %llu/%llu)\n", engine.c_str(), c.name,
                      static_cast<unsigned long long>(k), static_cast<int>(a.trap), static_cast<int>(b.trap),
                      static_cast<unsigned long long>(a.steps), static_cast<unsigned long long>(b.steps));
          CHECK(same);
          break;
        }
        if (a.trap == Trap::FuelExhausted) {
          CHECK_EQ(a.steps, k);
          ++stops;
        }
      }
    }
    CHECK(stops > 2000);
  }
}

// A paused fast-engine run can be resumed, from a segment head or from the
// middle of a segment, and finishes with the same count.
TEST(fast_engine_resumes_a_paused_thread) {
  const Zoo zoo;
  const wb::Bytes binary = zoo.m.build();
  for (const std::string& engine : fast_engines()) {
    Machine ref(binary, "reference"), fast(binary, engine);
    REQUIRE(ref.ok && fast.ok);
    const u32 fib = fast.w.func("fib");
    const InvokeResult whole = ref.w.call("fib", {Value::i32(13)});
    Thread t(fast.w.store.limits);
    for (u64 k = 0; k <= whole.steps; k += 11) {
      t.reset();
      t.slots[0] = 13;
      t.sp = 1;
      REQUIRE(enter_function(fast.w.store, t, fib) == Trap::None);
      RunResult r = run_engine(fast.w.store, t, k);
      if (k < whole.steps) {
        REQUIRE(r.status == RunStatus::Paused);
        CHECK_EQ(t.steps, k);
      }
      // Resume in two more pieces, the first of which stops mid-way again.
      r = run_engine(fast.w.store, t, std::min(whole.steps, k + 5));
      r = run_engine(fast.w.store, t, kNoStepLimit);
      REQUIRE(r.status == RunStatus::Finished);
      CHECK_EQ(t.steps, whole.steps);
      CHECK_EQ(t.slots[0], whole.values[0].lo);
      CHECK_EQ(t.sp, 1u);
    }
  }
}

TEST(fast_translation_keeps_every_source_position_addressable) {
  const Zoo zoo;
  auto m = load_module(pendulum::Bytes(zoo.m.build()), Features::wasm3());
  REQUIRE(static_cast<bool>(m));
  for (const bool fusion : {true, false}) {
    FastOptions options;
    options.fusion = fusion;
    u64 usable = 0;
    for (const Code& code : (*m)->code) {
      REQUIRE(code.heights.size() == code.instrs.size());
      const auto fc = translate_fast(**m, code, options);
      if (!fc->usable) continue;
      ++usable;
      REQUIRE(fc->code.size() == fc->src_of.size());
      REQUIRE(fc->code.size() == fc->seg_start_of.size());
      CHECK_EQ(fc->entry_of[0], 0u);
      for (std::size_t i = 0; i < fc->code.size(); ++i) {
        // An instruction belongs to the segment it was emitted in.
        CHECK(fc->seg_start_of[i] <= fc->src_of[i]);
        CHECK(fc->src_of[i] < code.instrs.size());
      }
      for (std::size_t pc = 0; pc < code.instrs.size(); ++pc) {
        const u32 e = fc->entry_of[pc];
        if (e == kNoEntry) continue;
        REQUIRE(e < fc->code.size());
        CHECK_EQ(fc->seg_start_of[e], static_cast<u32>(pc));  // an entry is the head of its own segment
        CHECK(code.heights[pc] != kUnreachableHeight);
      }
      // A return lands on the instruction after the call, so that must be
      // the head of a segment.
      for (std::size_t pc = 0; pc + 1 < code.instrs.size(); ++pc) {
        const Op op = code.instrs[pc].opcode();
        if ((op == Op::Call || op == Op::CallIndirect) && code.heights[pc] != kUnreachableHeight)
          CHECK(fc->entry_of[pc + 1] != kNoEntry);
      }
    }
    CHECK(usable > 25);
  }
}

// Functions large enough to leave the translator's comfortable ranges: a
// fused branch whose target is more than 32,767 internal instructions away
// (it must fall back to the unfused form), and a straight-line run longer
// than one segment may be (it must be cut, and still count every step).
TEST(fast_translation_handles_far_branches_and_very_long_segments) {
  wb::Module m;
  const u32 ii_i = m.type({wb::kI32, wb::kI32}, {wb::kI32});
  wb::Bytes body = cat({{0x02, wb::kBlockVoid}, kLg0, wb::i32_const(5), {0x49}, wb::br_if(0)});
  const wb::Bytes step = cat({kLg1, wb::i32_const(3), {0x6A}, wb::local_set(1)});
  for (int i = 0; i < 70000; ++i) body.insert(body.end(), step.begin(), step.end());
  body = cat({body, {wb::kEnd}, kLg1});
  m.export_func("far", m.func(ii_i, body));
  m.memory(1);
  const wb::Bytes binary = m.build();

  auto loaded = load_module(pendulum::Bytes(binary), Features::wasm3());
  REQUIRE(static_cast<bool>(loaded));
  const Code& code = (*loaded)->code[0];
  const auto fc = translate_fast(**loaded, code, FastOptions{});
  REQUIRE(fc->usable);
  CHECK(fc->code.size() > 70000);
  // The long run was cut into several segments, each with its own head.
  u64 heads = 0;
  for (u32 e : fc->entry_of) heads += e != kNoEntry;
  CHECK(heads >= 6);

  for (const std::string& engine : fast_engines()) {
    Machine ref(binary, "reference"), fast(binary, engine);
    REQUIRE(ref.ok && fast.ok);
    for (u32 a : {0u, 9u}) {
      const Call c{"far", {Value::i32(a), Value::i32(1)}};
      const Outcome x = ref.run(c), y = fast.run(c);
      CHECK(x.trap == Trap::None && y.trap == Trap::None);
      CHECK(same_values(x.values, y.values));
      CHECK_EQ(x.steps, y.steps);
      // Stops deep inside the long run land on the same state too.
      for (u64 k : std::initializer_list<u64>{1, 59999, 60000, 60001, 123457, x.steps - 1}) {
        if (k >= x.steps) continue;
        const Outcome p = ref.run(c, k), q = fast.run(c, k);
        CHECK(p.trap == Trap::FuelExhausted && q.trap == Trap::FuelExhausted);
        CHECK_EQ(q.steps, k);
        CHECK(p.slots == q.slots && same_frames(p.frames, q.frames));
      }
    }
  }
}

// After a trap the fast engine reports the position and the step count the
// reference engine reports. (The trapping frame's operand slots are the one
// thing it does not promise; see fast_trap in fast_run.cpp.)
TEST(fast_engine_traps_at_the_reference_engines_position) {
  const Zoo zoo;
  const wb::Bytes binary = zoo.m.build();
  for (const std::string& engine : fast_engines()) {
    Machine ref(binary, "reference"), fast(binary, engine);
    REQUIRE(ref.ok && fast.ok);
    u64 traps = 0;
    for (const Call& c : zoo.calls) {
      const Outcome a = ref.run(c), b = fast.run(c);
      if (a.trap == Trap::None) continue;
      ++traps;
      CHECK(a.trap == b.trap);
      CHECK_EQ(a.steps, b.steps);
      CHECK(same_frames(a.frames, b.frames));
      const Thread& ta = *ref.w.store.main_thread;
      const Thread& tb = *fast.w.store.main_thread;
      CHECK_EQ(ta.sp, tb.sp);
    }
    CHECK(traps >= 10);
  }
}
