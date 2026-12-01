// Resource limits and the memory representation behind them.
#include "base/vmem.h"
#include "helpers.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

TEST(memory_base_is_stable_and_growth_is_zero_filled) {
  MemType type;
  type.limits = Limits{1, 0, false, false};
  Memory mem(type, 256);
  REQUIRE(mem.ok());
  CHECK_EQ(mem.pages(), 1ull);
  const u8* base = mem.data();
  std::memset(mem.write_ptr(0, kPageSize), 0xAB, kPageSize);
  CHECK_EQ(mem.grow(100), 1ull);
  CHECK_EQ(mem.pages(), 101ull);
  // Old contents survive; every new byte reads as zero.
  CHECK_EQ(mem.read_ptr(0)[0], 0xAB);
  CHECK_EQ(mem.read_ptr(kPageSize - 1)[0], 0xAB);
  bool all_zero = true;
  for (u64 i = kPageSize; i < mem.size(); ++i) all_zero = all_zero && mem.read_ptr(i)[0] == 0;
  CHECK(all_zero);
  if (vmem::supported()) {
    CHECK(mem.stable_base());
    CHECK(mem.data() == base);  // growing did not move the memory
  }
  // The cap is exact: 256 pages are allowed, 257 are not.
  CHECK_EQ(mem.grow(155), 101ull);
  CHECK_EQ(mem.grow(1), Memory::kGrowFailed);
  CHECK_EQ(mem.grow(0), 256ull);
  CHECK(mem.in_bounds(256 * kPageSize - 1, 1));
  CHECK(!mem.in_bounds(256 * kPageSize, 1));
  CHECK(mem.in_bounds(256 * kPageSize, 0));  // an empty range at the end is in bounds
  CHECK(!mem.in_bounds(~0ull, 2));           // no wrap-around
}

TEST(a_large_declared_maximum_costs_nothing_until_used) {
  // 4 GiB of maximum, zero pages of minimum: must be cheap to create many times.
  MemType type;
  type.limits = Limits{0, 65536, true, false};
  for (int i = 0; i < 200; ++i) {
    Memory mem(type, 65536);
    REQUIRE(mem.ok());
    CHECK_EQ(mem.size(), 0ull);
    CHECK_EQ(mem.grow(1), 0ull);
    mem.write_ptr(0, 1)[0] = 1;
  }
}

TEST(the_declared_maximum_bounds_growth) {
  MemType type;
  type.limits = Limits{1, 2, true, false};
  Memory mem(type, 65536);
  REQUIRE(mem.ok());
  CHECK_EQ(mem.grow(1), 1ull);
  CHECK_EQ(mem.grow(1), Memory::kGrowFailed);
  CHECK_EQ(mem.grow(~0ull), Memory::kGrowFailed);
}

TEST(the_store_page_budget_spans_all_memories) {
  // Two modules with one memory each, sharing a budget of 5 pages.
  wb::Module m;
  m.memory(2);
  m.export_func("grow", m.func(m.type({wb::kI32}, {wb::kI32}), cat({wb::local_get(0), {0x40, 0x00}})));
  StoreLimits limits;
  limits.max_total_memory_pages = 5;
  World w(limits);
  REQUIRE(w.load(m.build()));
  Instance* first = w.instance;
  REQUIRE(w.load(m.build()));  // 4 of 5 pages now in use
  CHECK_EQ(w.call("grow", {Value::i32(1)}).values[0].as_i32(), 2u);
  CHECK_EQ(w.call("grow", {Value::i32(1)}).values[0].as_i32(), 0xFFFFFFFFu);  // budget exhausted
  const Value one = Value::i32(1);
  CHECK_EQ(invoke(w.store, first->find_export("grow")->addr, std::span<const Value>(&one, 1)).values[0].as_i32(),
           0xFFFFFFFFu);
  // A third instance cannot even get its minimum, and is refused cleanly.
  CHECK(!w.load(m.build()));
  CHECK(w.result.error.has_value());
}

TEST(table_limits_bound_growth_and_instantiation) {
  wb::Module m;
  m.table(4);
  // grow(n): table.grow 0 (ref.null func) n
  m.export_func("grow", m.func(m.type({wb::kI32}, {wb::kI32}),
                               cat({{0xD0, 0x70}, wb::local_get(0), {0xFC, 0x0F, 0x00}})));
  StoreLimits limits;
  limits.max_table_elems = 10;
  limits.max_total_table_elems = 12;
  World w(limits);
  REQUIRE(w.load(m.build()));
  CHECK_EQ(w.call("grow", {Value::i32(6)}).values[0].as_i32(), 4u);
  CHECK_EQ(w.call("grow", {Value::i32(1)}).values[0].as_i32(), 0xFFFFFFFFu);  // per-table cap of 10
  CHECK_EQ(w.call("grow", {Value::i32(0xFFFFFFFF)}).values[0].as_i32(), 0xFFFFFFFFu);
  // Store-wide: 10 elements used, 2 left; a new table of 4 does not fit.
  CHECK(!w.load(m.build()));
  CHECK(w.result.error.has_value());
}

TEST(exception_objects_are_capped) {
  // loop: catch a thrown exception as a reference, drop it, repeat forever.
  wb::Module m;
  const u32 tag = m.tag(m.type({}, {}));
  m.export_func("leak", m.func(m.type({}, {}),
      cat({{0x03, wb::kBlockVoid},               // loop
           {0x02, 0x69},                         //   block (result exnref)
           {0x1F, wb::kBlockVoid, 0x01, 0x03, 0x00},  //     try_table (catch_all_ref 0)
           wb::op1(0x08, tag),                   //       throw
           {wb::kEnd},
           {0x00},
           {wb::kEnd},
           {0x1A},                               //   drop
           wb::br(0),
           {wb::kEnd}})));
  StoreLimits limits;
  limits.max_exceptions = 100;
  World w(limits);
  REQUIRE(w.load(m.build()));
  const InvokeResult r = w.call("leak", {}, 1'000'000);
  CHECK(r.trap == Trap::ResourceLimit);
  CHECK_EQ(w.store.exns.size(), std::size_t{100});
}
