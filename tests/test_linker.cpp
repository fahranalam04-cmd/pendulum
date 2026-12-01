// Linking, host functions and instantiation order.
#include "helpers.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

TEST(host_functions_receive_arguments_and_return_results) {
  wb::Module m;
  const u32 ii_i = m.type({wb::kI32, wb::kI32}, {wb::kI32});
  const u32 host = m.import_func("env", "add3", ii_i);
  m.export_func("f", m.func(ii_i, cat({wb::local_get(0), wb::local_get(1), wb::call(host), wb::i32_const(1), {0x6A}})));
  World w;
  int calls = 0;
  w.linker.define_host_func(w.store, "env", "add3", FuncType{{ValType::i32(), ValType::i32()}, {ValType::i32()}},
                            [&](HostContext& cx, std::span<const Value> args, std::span<Value> results) {
                              ++calls;
                              CHECK(cx.caller != nullptr);
                              results[0] = Value::i32(args[0].as_i32() + args[1].as_i32() + 3);
                              return Trap::None;
                            });
  REQUIRE(w.load(m.build()));
  const InvokeResult r = w.call("f", {Value::i32(10), Value::i32(20)});
  REQUIRE(r.trap == Trap::None);
  CHECK_EQ(r.values[0].as_i32(), 34u);
  CHECK_EQ(calls, 1);
  // local.get, local.get, call (the host's work counts as that one step), const, add, end
  CHECK_EQ(r.steps, 6ull);
}

TEST(a_host_trap_stops_the_guest_before_the_call_completes) {
  wb::Module m;
  const u32 v_v = m.type({}, {});
  const u32 host = m.import_func("env", "fail", v_v);
  m.export_func("f", m.func(v_v, cat({{0x01}, wb::call(host), {0x01}})));
  World w;
  w.linker.define_host_func(w.store, "env", "fail", FuncType{},
                            [](HostContext&, std::span<const Value>, std::span<Value>) { return Trap::HostError; });
  REQUIRE(w.load(m.build()));
  const InvokeResult r = w.call("f");
  CHECK(r.trap == Trap::HostError);
  CHECK_EQ(r.steps, 1ull);  // only the nop before the call completed
}

TEST(a_host_function_may_call_back_into_the_guest_up_to_a_limit) {
  wb::Module m;
  const u32 i_i = m.type({wb::kI32}, {wb::kI32});
  const u32 host = m.import_func("env", "again", i_i);
  m.export_func("f", m.func(i_i, cat({wb::local_get(0), wb::call(host)})));
  StoreLimits limits;
  limits.max_host_reentry = 8;
  World w(limits);
  u32 f_addr = 0;
  w.linker.define_host_func(w.store, "env", "again", FuncType{{ValType::i32()}, {ValType::i32()}},
                            [&](HostContext& cx, std::span<const Value> args, std::span<Value> results) {
                              if (args[0].as_i32() == 0) {
                                results[0] = Value::i32(100);
                                return Trap::None;
                              }
                              const Value next = Value::i32(args[0].as_i32() - 1);
                              const InvokeResult r = invoke(cx.store, f_addr, std::span<const Value>(&next, 1));
                              if (r.trap != Trap::None) return r.trap;
                              results[0] = Value::i32(r.values[0].as_i32() + 1);
                              return Trap::None;
                            });
  REQUIRE(w.load(m.build()));
  f_addr = w.func("f");
  CHECK_EQ(w.call("f", {Value::i32(5)}).values[0].as_i32(), 105u);
  // Unbounded host recursion ends in a trap, not a host stack overflow.
  CHECK(w.call("f", {Value::i32(1000)}).trap == Trap::StackExhausted);
}

TEST(imports_must_exist_and_match) {
  wb::Module m;
  m.import_func("env", "f", m.type({wb::kI32}, {}));
  auto loaded = load_module(pendulum::Bytes(m.build()));
  REQUIRE(loaded.ok());
  {
    Store store;
    Linker linker;
    const Instantiation i = linker.instantiate(store, *loaded);
    REQUIRE(i.error.has_value());
    CHECK(i.error->kind == ErrorKind::Unlinkable);
    CHECK(store.instances.empty());  // nothing was allocated
  }
  {
    Store store;
    Linker linker;
    linker.define_host_func(store, "env", "f", FuncType{{ValType::i64()}, {}},
                            [](HostContext&, std::span<const Value>, std::span<Value>) { return Trap::None; });
    CHECK(linker.instantiate(store, *loaded).error.has_value());  // wrong signature
  }
  {
    Store store;
    Linker linker;
    linker.define("env", "f", Extern{ExternKind::Global, store.add_global(GlobalType{ValType::i32(), false}, Value::i32(0))});
    CHECK(linker.instantiate(store, *loaded).error.has_value());  // wrong kind
  }
}

TEST(memory_imports_check_limits_against_the_current_size) {
  wb::Module exporter;
  exporter.memory(2, 4);
  exporter.export_memory("mem", 0);
  auto want = [](wb::Bytes limits) {
    wb::Module m;
    m.import_raw("a", "mem", cat({{0x02}, limits}));
    return m.build();
  };
  World w;
  REQUIRE(w.load(exporter.build()));
  w.linker.define_instance("a", *w.instance);
  auto links = [&](wb::Bytes limits) {
    auto m = load_module(pendulum::Bytes(want(std::move(limits))));
    return m.ok() && w.linker.instantiate(w.store, *m).ok();
  };
  CHECK(links({0x00, 2}));         // min 2, no max required
  CHECK(links({0x00, 1}));
  CHECK(!links({0x00, 3}));        // it only has 2 pages
  CHECK(links({0x01, 2, 4}));
  CHECK(links({0x01, 2, 5}));
  CHECK(!links({0x01, 2, 3}));     // it could grow beyond 3
}

TEST(a_failed_instantiation_is_not_rolled_back) {
  // Module A owns a table and can call through it. Module B imports the
  // table and has two active element segments: the first is in bounds, the
  // second is not. B must fail to instantiate, but its first segment has
  // already written B's function into A's table, and that function must stay
  // callable.
  wb::Module a;
  const u32 v_i = a.type({}, {wb::kI32});
  a.table(4);
  a.export_table("tab", 0);
  a.export_func("call0", a.func(v_i, cat({wb::i32_const(0), {0x11}, wb::uleb(v_i), {0x00}})));

  wb::Module b;
  const u32 bv_i = b.type({}, {wb::kI32});
  b.import_raw("a", "tab", {0x01, wb::kFuncref, 0x00, 4});
  const u32 f = b.func(bv_i, wb::i32_const(1234));
  b.elem(0, {f});
  b.elem(10, {f});  // out of bounds

  World w;
  REQUIRE(w.load(a.build()));
  Instance* inst_a = w.instance;
  w.linker.define_instance("a", *inst_a);
  CHECK(invoke(w.store, inst_a->find_export("call0")->addr, {}).trap == Trap::UninitializedElement);

  auto mb = load_module(pendulum::Bytes(b.build()));
  REQUIRE(mb.ok());
  const Instantiation ib = w.linker.instantiate(w.store, *mb);
  CHECK(!ib.error.has_value());
  CHECK(ib.trap == Trap::TableOutOfBounds);
  const InvokeResult r = invoke(w.store, inst_a->find_export("call0")->addr, {});
  REQUIRE(r.trap == Trap::None);
  CHECK_EQ(r.values[0].as_i32(), 1234u);
}

TEST(start_function_runs_and_its_trap_fails_instantiation) {
  wb::Module ok;
  ok.memory(1);
  ok.export_memory("mem", 0);
  const u32 v_v = ok.type({}, {});
  ok.start(ok.func(v_v, cat({wb::i32_const(8), wb::i32_const(99), {0x36, 0x02, 0x00}})));
  World w;
  REQUIRE(w.load(ok.build()));
  CHECK_EQ(w.instance->memory_ptrs[0]->read_ptr(8)[0], 99);

  wb::Module bad;
  bad.start(bad.func(bad.type({}, {}), {0x00}));  // unreachable
  World w2;
  CHECK(!w2.load(bad.build()));
  CHECK(w2.result.trap == Trap::Unreachable);
}

TEST(data_segments_are_copied_in_order_and_checked) {
  wb::Module m;
  m.memory(1);
  m.export_memory("mem", 0);
  m.data(0, {1, 2, 3});
  m.data(65534, {9, 9, 9});  // one byte too long
  World w;
  CHECK(!w.load(m.build()));
  CHECK(w.result.trap == Trap::MemoryOutOfBounds);
  REQUIRE(w.instance != nullptr);
  const Memory& mem = *w.instance->memory_ptrs[0];
  CHECK_EQ(mem.read_ptr(0)[2], 3);       // the first segment was written
  CHECK_EQ(mem.read_ptr(65534)[0], 0);   // the failing segment wrote nothing
}

TEST(invoke_rejects_arguments_of_the_wrong_type) {
  wb::Module m;
  m.export_func("id", m.func(m.type({wb::kI32}, {wb::kI32}), wb::local_get(0)));
  World w;
  REQUIRE(w.load(m.build()));
  CHECK(w.call("id", {Value::i32(1)}).trap == Trap::None);
  CHECK(w.call("id", {}).trap == Trap::HostError);
  CHECK(w.call("id", {Value::i64(1)}).trap == Trap::HostError);
  CHECK(w.call("id", {Value::i32(1), Value::i32(2)}).trap == Trap::HostError);
}
