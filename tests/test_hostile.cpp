// Hostile input: randomly damaged binaries must end in a clean error, a trap
// or a normal result. Run under the sanitizer build this also checks that no
// path through the decoder, validator or interpreter has undefined behaviour.
#include "helpers.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

namespace {

struct Rng {
  u64 s;
  u64 next() {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545F4914F6CDD1Dull;
  }
  u32 below(u32 n) { return static_cast<u32>(next() % n); }
};

std::vector<wb::Bytes> seeds() {
  std::vector<wb::Bytes> out;
  {
    wb::Module m;  // arithmetic, control flow, calls
    const u32 i_i = m.type({wb::kI32}, {wb::kI32});
    m.export_func("a", m.func(i_i,
        cat({{0x03, wb::kBlockVoid}, wb::local_get(1), wb::i32_const(1), {0x6A}, wb::local_tee(1), wb::local_get(0),
             {0x49}, wb::br_if(0), {wb::kEnd}, wb::local_get(1)}),
        {1, 1, wb::kI32}));
    m.export_func("b", m.func(i_i,
        cat({wb::local_get(0), {0x04, wb::kI32}, wb::local_get(0), wb::call(0), {0x05}, wb::i32_const(2), {wb::kEnd}})));
    out.push_back(m.build());
  }
  {
    wb::Module m;  // memory, table, segments, indirect calls
    const u32 i_i = m.type({wb::kI32}, {wb::kI32});
    const u32 v_i = m.type({}, {wb::kI32});
    m.memory(1, 2);
    m.table(3);
    const u32 f = m.func(v_i, wb::i32_const(5));
    m.elem(0, {f, f});
    m.data(16, {1, 2, 3, 4, 5, 6, 7, 8});
    m.export_func("a", m.func(i_i, cat({wb::local_get(0), {0x28, 0x02, 0x10}, wb::local_get(0), {0x11}, wb::uleb(v_i),
                                        {0x00, 0x6A}})));
    m.export_func("b", m.func(i_i, cat({wb::local_get(0), {0x40, 0x00}, wb::local_get(0), wb::local_get(0),
                                        wb::local_get(0), {0xFC, 0x0B, 0x00}})));
    out.push_back(m.build());
  }
  {
    wb::Module m;  // SIMD and floats
    const u32 i_i = m.type({wb::kI32}, {wb::kI32});
    m.export_func("a", m.func(i_i,
        cat({wb::local_get(0), {0xFD, 0x11},              // i32x4.splat
             wb::local_get(0), {0xFD, 0x11},
             {0xFD, 0xB5, 0x01},                          // i32x4.mul
             {0xFD, 0x1B, 0x02},                          // i32x4.extract_lane 2
             {0xB2, 0x91, 0xA8}})));                      // f32.convert_i32_s, f32.sqrt, i32.trunc_f32_s
    out.push_back(m.build());
  }
  return out;
}

void mutate(wb::Bytes& b, Rng& rng) {
  const u32 edits = 1 + rng.below(3);
  for (u32 e = 0; e < edits && !b.empty(); ++e) {
    const u32 at = rng.below(static_cast<u32>(b.size()));
    switch (rng.below(5)) {
      case 0: b[at] ^= static_cast<u8>(1u << rng.below(8)); break;
      case 1: b[at] = static_cast<u8>(rng.next()); break;
      case 2: b.erase(b.begin() + at); break;
      case 3: b.insert(b.begin() + at, static_cast<u8>(rng.next())); break;
      case 4: b.resize(at); break;
    }
  }
}

}  // namespace

TEST(mutated_modules_never_crash_the_engine) {
  Rng rng{0xC0FFEE1234567ull};
  const std::vector<wb::Bytes> bases = seeds();
  for (const wb::Bytes& b : bases) REQUIRE(!load_error(b));
  int loaded = 0, ran = 0, trapped = 0;
  const int kRounds = 30000;
  StoreLimits limits;
  limits.max_memory_pages = 16;  // keep damaged "memory.grow" calls cheap
  limits.max_table_elems = 4096;
  limits.max_frames = 256;
  limits.max_slots = 1 << 14;
  for (int i = 0; i < kRounds; ++i) {
    wb::Bytes b = bases[static_cast<std::size_t>(i) % bases.size()];
    mutate(b, rng);
    auto m = load_module(pendulum::Bytes(b));
    if (!m) continue;
    ++loaded;
    Store store(limits);
    Linker linker;
    const Instantiation inst = linker.instantiate(store, *m);
    if (!inst.ok()) continue;
    for (const Export& e : (*m)->exports) {
      if (e.kind != ExternKind::Func) continue;
      const u32 addr = inst.instance->funcs[e.index];
      std::vector<Value> args;
      for (ValType t : store.funcs[addr].type->params) args.push_back(Value{t, rng.next() & 0xFFFF, 0});
      const InvokeResult r = invoke(store, addr, args, 20000);
      ++ran;
      if (r.trap != Trap::None) ++trapped;
    }
  }
  std::printf("  %d mutants: %d loaded, %d calls, %d trapped\n", kRounds, loaded, ran, trapped);
  // The mutation must be strong enough to matter: some mutants are rejected,
  // some still load, and some of those trap.
  CHECK(loaded > 100);
  CHECK(loaded < kRounds);
  CHECK(trapped > 0);
}

// ---------------------------------------------------------------------------
// A corpus of modules written to exhaust something. Each must end in a clean
// refusal, a trap or a failed grow; none may crash, hang or take the host's
// memory with it.
// ---------------------------------------------------------------------------

namespace {

StoreLimits tight() {
  StoreLimits l;
  l.max_frames = 512;
  l.max_slots = 1 << 14;
  l.max_memory_pages = 64;       // 4 MiB per memory
  l.max_total_memory_pages = 96;
  l.max_table_elems = 4096;
  l.max_total_table_elems = 8192;
  l.max_memories = 8;
  l.max_tables = 8;
  return l;
}

constexpr u64 kFuel = 2'000'000;

}  // namespace

TEST(hostile_unbounded_recursion_direct_and_indirect) {
  wb::Module m;
  const u32 v_v = m.type({}, {});
  m.table(2);
  const u32 direct = m.func(v_v, wb::call(0));
  // a <-> b through the table
  const u32 a = m.func(v_v, cat({wb::i32_const(1), {0x11}, wb::uleb(v_v), {0x00}}));
  const u32 b = m.func(v_v, cat({wb::i32_const(0), {0x11}, wb::uleb(v_v), {0x00}}));
  m.elem(0, {a, b});
  m.export_func("direct", direct);
  m.export_func("indirect", a);
  World w(tight());
  REQUIRE(w.load(m.build()));
  CHECK(w.call("direct", {}, kFuel).trap == Trap::StackExhausted);
  CHECK(w.call("indirect", {}, kFuel).trap == Trap::StackExhausted);
}

TEST(hostile_recursion_with_huge_frames_hits_the_slot_limit_first) {
  // Each frame has 1000 i64 locals; 512 frames would need 512,000 slots.
  wb::Module m;
  m.export_func("f", m.func(m.type({}, {}), wb::call(0), {1, 0xE8, 0x07, wb::kI64}));
  World w(tight());
  REQUIRE(w.load(m.build()));
  const InvokeResult r = w.call("f", {}, kFuel);
  CHECK(r.trap == Trap::StackExhausted);
  CHECK(r.steps < 20);  // stopped by slots, long before 512 frames
}

TEST(hostile_infinite_loops_stop_at_the_step_limit) {
  wb::Module m;
  const u32 v_v = m.type({}, {});
  m.memory(1);
  m.export_func("spin", m.func(v_v, cat({{0x03, wb::kBlockVoid}, wb::br(0), {wb::kEnd}})));
  // A loop that also writes memory and grows it every iteration.
  m.export_func("churn", m.func(v_v, cat({{0x03, wb::kBlockVoid}, wb::i32_const(0), wb::i32_const(1), {0x36, 0x02, 0x00},
                                          wb::i32_const(1), {0x40, 0x00, 0x1A}, wb::br(0), {wb::kEnd}})));
  World w(tight());
  REQUIRE(w.load(m.build()));
  CHECK(w.call("spin", {}, kFuel).trap == Trap::FuelExhausted);
  const InvokeResult r = w.call("churn", {}, kFuel);
  CHECK(r.trap == Trap::FuelExhausted);
  CHECK_EQ(r.steps, kFuel);
  CHECK(w.instance->memory_ptrs[0]->pages() <= 64);  // growth stopped at the cap, the loop kept going
}

TEST(hostile_start_function_that_never_returns) {
  wb::Module m;
  m.start(m.func(m.type({}, {}), cat({{0x03, wb::kBlockVoid}, wb::br(0), {wb::kEnd}})));
  auto loaded = load_module(pendulum::Bytes(m.build()));
  REQUIRE(loaded.ok());
  Store store(tight());
  Linker linker;
  const Instantiation inst = linker.instantiate(store, *loaded, kFuel);
  CHECK(inst.trap == Trap::FuelExhausted);
}

TEST(hostile_memory_and_table_requests) {
  // A 4 GiB minimum, a table of 2^32-1 entries, and more memories than allowed.
  wb::Module big_memory;
  big_memory.memory(65536);
  wb::Module big_table;
  big_table.table(0xFFFFFFFF);
  wb::Module many;
  for (int i = 0; i < 9; ++i) many.memory(0);
  for (wb::Module* m : {&big_memory, &big_table, &many}) {
    World w(tight());
    CHECK(!w.load(m->build()));
    CHECK(w.result.error.has_value());       // refused, not trapped and not crashed
    CHECK(w.store.memories.empty());
    CHECK(w.store.tables.empty());
  }
  // The same 4 GiB request is also refused when it merely exceeds the budget.
  wb::Module three;
  three.memory(40);
  three.memory(40);
  three.memory(40);  // 120 pages > the 96-page store budget
  World w(tight());
  CHECK(!w.load(three.build()));
  CHECK(w.result.error.has_value());
}

TEST(hostile_growth_inside_a_running_program_is_bounded) {
  wb::Module m;
  m.memory(1);
  m.table(1);
  const u32 v_i = m.type({}, {wb::kI32});
  // Grow memory by 65535 pages, then by 1 page until it fails; return the size.
  m.export_func("mem", m.func(v_i, cat({wb::i32_const(65535), {0x40, 0x00, 0x1A},
                                        {0x03, wb::kBlockVoid}, wb::i32_const(1), {0x40, 0x00}, wb::i32_const(-1), {0x47},
                                        wb::br_if(0), {wb::kEnd}, {0x3F, 0x00}})));
  // table.grow by 2^32-1, then by 1000 until it fails; return the size.
  m.export_func("tab", m.func(v_i, cat({{0xD0, 0x70}, wb::i32_const(-1), {0xFC, 0x0F, 0x00, 0x1A},
                                        {0x03, wb::kBlockVoid}, {0xD0, 0x70}, wb::i32_const(1000), {0xFC, 0x0F, 0x00},
                                        wb::i32_const(-1), {0x47}, wb::br_if(0), {wb::kEnd}, {0xFC, 0x10, 0x00}})));
  World w(tight());
  REQUIRE(w.load(m.build()));
  const InvokeResult mem = w.call("mem", {}, kFuel);
  REQUIRE(mem.trap == Trap::None);
  CHECK_EQ(mem.values[0].as_i32(), 64u);
  const InvokeResult tab = w.call("tab", {}, kFuel);
  REQUIRE(tab.trap == Trap::None);
  CHECK_EQ(tab.values[0].as_i32(), 4001u);  // 1 + 4 * 1000; the fifth grow would pass 4096
}

TEST(hostile_shapes_the_validator_must_survive) {
  // 200,000 nested blocks: validation must not recurse on the host stack.
  wb::Bytes nested;
  for (int i = 0; i < 200000; ++i) nested.insert(nested.end(), {0x02, wb::kBlockVoid});
  for (int i = 0; i < 200000; ++i) nested.push_back(wb::kEnd);
  wb::Module deep;
  deep.export_func("f", deep.func(deep.type({}, {}), nested));
  World w(tight());
  REQUIRE(w.load(deep.build()));
  CHECK(w.call("f", {}, kFuel).trap == Trap::None);

  // br_table with 100,000 targets.
  wb::Bytes table = cat({{0x02, wb::kBlockVoid}, wb::i32_const(7), {0x0E}, wb::uleb(100000)});
  for (int i = 0; i <= 100000; ++i) table.push_back(0x00);
  table.push_back(wb::kEnd);
  wb::Module wide;
  wide.export_func("f", wide.func(wide.type({}, {}), table));
  World w2(tight());
  REQUIRE(w2.load(wide.build()));
  CHECK(w2.call("f", {}, kFuel).trap == Trap::None);

  // A function whose declared body size runs past the end of the file, and a
  // section whose vector claims four billion entries.
  wb::Bytes cut = deep.build();
  cut.resize(cut.size() / 2);
  CHECK(load_error(cut) == ErrorKind::Malformed);
  CHECK(load_error({0x00, 'a', 's', 'm', 1, 0, 0, 0, 0x03, 0x05, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F}) ==
        ErrorKind::Malformed);
}
