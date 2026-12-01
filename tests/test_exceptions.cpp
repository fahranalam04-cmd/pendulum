// Exception handling: try_table, throw, throw_ref.
#include "helpers.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

namespace {

wb::Module program() {
  wb::Module m;
  const u32 i_v = m.type({wb::kI32}, {});
  const u32 v_i = m.type({}, {wb::kI32});
  const u32 tag = m.tag(i_v);
  // 0: thrower(x): throw tag(x)
  const u32 thrower = m.func(i_v, cat({wb::local_get(0), wb::op1(0x08, tag)}));
  m.export_func("thrower", thrower);
  // 1: catcher(): block (result i32)  try_table (catch tag 0)  i32.const 7  call thrower  end  i32.const -1  end
  m.export_func("catcher", m.func(v_i,
      cat({{0x02, wb::kI32},
           {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00},
           wb::i32_const(7), wb::call(thrower),
           {wb::kEnd},
           wb::i32_const(-1),
           {wb::kEnd}})));
  // 2: rethrow(): catches the exception as a reference, rethrows it with
  //    throw_ref, and catches it again by tag.
  m.export_func("rethrow", m.func(v_i,
      cat({{0x02, wb::kI32},
           {0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00},   // try_table (catch tag 0)
           {0x02, 0x69},                                               //   block (result exnref)
           {0x1F, wb::kBlockVoid, 0x01, 0x03, 0x00},                   //     try_table (catch_all_ref 0)
           wb::i32_const(9), wb::call(thrower),
           {wb::kEnd},
           {0x00},                                                     //     unreachable
           {wb::kEnd},
           {0x0A},                                                     //   throw_ref
           {wb::kEnd},
           {0x00},
           {wb::kEnd}})));
  // 3: null_rethrow(): ref.null exn; throw_ref
  m.export_func("null_rethrow", m.func(m.type({}, {}), {0xD0, 0x69, 0x0A}));
  return m;
}

}  // namespace

TEST(an_exception_is_caught_across_a_call_frame) {
  World w;
  REQUIRE(w.load(program().build()));
  const InvokeResult r = w.call("catcher");
  REQUIRE(r.trap == Trap::None);
  CHECK_EQ(r.values[0].as_i32(), 7u);
  // block, try_table, const, call, local.get, throw, final end: the throw
  // counts as one completed step because control reached a handler.
  CHECK_EQ(r.steps, 7ull);
  CHECK(w.store.exns.empty());  // a plain catch never materialises an exception object
}

TEST(an_uncaught_exception_is_a_distinct_outcome_and_unwinds_nothing) {
  World w;
  REQUIRE(w.load(program().build()));
  const InvokeResult r = w.call("thrower", {Value::i32(5)});
  CHECK(r.trap == Trap::UncaughtException);
  CHECK_EQ(r.steps, 1ull);  // local.get completed; the throw did not
  CHECK_EQ(w.store.main_thread->frames.size(), std::size_t{1});
}

TEST(catch_ref_and_throw_ref_rethrow_the_same_exception) {
  World w;
  REQUIRE(w.load(program().build()));
  const InvokeResult r = w.call("rethrow");
  REQUIRE(r.trap == Trap::None);
  CHECK_EQ(r.values[0].as_i32(), 9u);
  CHECK_EQ(w.store.exns.size(), std::size_t{1});
  CHECK(w.call("null_rethrow").trap == Trap::NullReference);
}

TEST(exception_instructions_do_not_exist_in_wasm2) {
  CHECK(load_error(program().build(), Features::wasm2()) == ErrorKind::Malformed);
}

TEST(catch_clause_types_are_checked) {
  // catch tag(i32) into a label that expects no values.
  wb::Module m;
  const u32 tag = m.tag(m.type({wb::kI32}, {}));
  m.func(m.type({}, {}), cat({{0x1F, wb::kBlockVoid, 0x01, 0x00}, wb::uleb(tag), {0x00}, {wb::kEnd}}));
  CHECK(load_error(m.build()) == ErrorKind::Invalid);
  // A tag type must not have results.
  wb::Module r;
  r.tag(r.type({}, {wb::kI32}));
  CHECK(load_error(r.build()) == ErrorKind::Invalid);
}
