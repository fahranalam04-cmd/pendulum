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
