// Decoder and validator: rejection classes, and the shape of emitted code.
#include "helpers.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;

namespace {

wb::Bytes minimal() {
  wb::Module m;
  const u32 t = m.type({}, {wb::kI32});
  m.export_func("f", m.func(t, wb::i32_const(42)));
  return m.build();
}

std::shared_ptr<const Module> must_load(const wb::Bytes& b) {
  auto m = load_module(pendulum::Bytes(b));
  if (!m) {
    std::printf("  unexpected load failure: %s\n", m.error().message.c_str());
    return nullptr;
  }
  return *m;
}

}  // namespace

TEST(decode_accepts_a_minimal_module) {
  const auto m = must_load(minimal());
  REQUIRE(m != nullptr);
  CHECK_EQ(m->funcs.size(), std::size_t{1});
  CHECK_EQ(m->code[0].instrs.size(), std::size_t{2});  // i32.const, end
  CHECK(m->code[0].instrs[1].opcode() == Op::FuncEnd);
}

TEST(decode_rejects_bad_preamble) {
  CHECK(load_error({}) == ErrorKind::Malformed);
  CHECK(load_error({0x00, 'a', 's'}) == ErrorKind::Malformed);
  CHECK(load_error({0x00, 'a', 's', 'n', 1, 0, 0, 0}) == ErrorKind::Malformed);
  CHECK(load_error({0x00, 'a', 's', 'm', 2, 0, 0, 0}) == ErrorKind::Malformed);
  CHECK(load_error({0x00, 'a', 's', 'm', 1, 0, 0}) == ErrorKind::Malformed);
  CHECK(!load_error({0x00, 'a', 's', 'm', 1, 0, 0, 0}));  // the empty module is valid
}

TEST(decode_rejects_structural_errors) {
  const wb::Bytes good = minimal();
  // Truncation must be detected everywhere except exactly between two
  // sections, where what remains is a shorter but complete binary.
  std::vector<bool> boundary(good.size(), false);
  for (std::size_t at = 8; at < good.size();) {
    boundary[at] = true;
    at += 2 + good[at + 1];  // id, one-byte size, payload (sections here are tiny)
  }
  int rejected = 0;
  for (std::size_t n = 9; n < good.size(); ++n) {
    wb::Bytes cut(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n));
    const auto err = load_error(cut);
    if (!boundary[n]) CHECK(err == ErrorKind::Malformed);
    if (err) ++rejected;
  }
  CHECK(rejected > 10);
  // A section may appear only once and in order: append a second type section.
  wb::Bytes twice = good;
  twice.insert(twice.end(), {0x01, 0x01, 0x00});
  CHECK(load_error(twice) == ErrorKind::Malformed);
  // Unknown section id.
  wb::Bytes unknown = good;
  unknown.insert(unknown.end(), {0x7F, 0x00});
  CHECK(load_error(unknown) == ErrorKind::Malformed);
  // A function section without a code section.
  CHECK(load_error({0x00, 'a', 's', 'm', 1, 0, 0, 0, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00}) ==
        ErrorKind::Malformed);
  // A vector count far larger than the section is rejected without allocating.
  CHECK(load_error({0x00, 'a', 's', 'm', 1, 0, 0, 0, 0x01, 0x05, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F}) ==
        ErrorKind::Malformed);
}

TEST(decode_reads_the_name_section_and_ignores_a_broken_one) {
  wb::Bytes b = minimal();
  // custom section "name": subsection 1 (function names) = { 0 -> "answer" }
  const wb::Bytes names = {0x04, 'n', 'a', 'm', 'e', 0x01, 0x09, 0x01, 0x00, 0x06, 'a', 'n', 's', 'w', 'e', 'r'};
  wb::Bytes with = b;
  with.push_back(0x00);
  wb::leb(with, names.size());
  with.insert(with.end(), names.begin(), names.end());
  const auto m = must_load(with);
  REQUIRE(m != nullptr);
  REQUIRE(m->func_names.count(0) == 1);
  CHECK(m->func_names.at(0) == "answer");
  // A name section whose contents are garbage does not make the module invalid.
  wb::Bytes broken = b;
  broken.insert(broken.end(), {0x00, 0x07, 0x04, 'n', 'a', 'm', 'e', 0x01, 0x7F});
  CHECK(!load_error(broken));
  // But a custom section whose own name is not UTF-8 does.
  wb::Bytes bad_utf8 = b;
  bad_utf8.insert(bad_utf8.end(), {0x00, 0x02, 0x01, 0xFF});
  CHECK(load_error(bad_utf8) == ErrorKind::Malformed);
}

TEST(feature_levels_gate_proposals) {
  // Two memories: invalid in 2.0, valid with multi-memory.
  wb::Module two;
  two.memory(1);
  two.memory(1);
  CHECK(load_error(two.build(), Features::wasm2()) == ErrorKind::Invalid);
  CHECK(!load_error(two.build(), Features::wasm3()));
  // return_call: not an instruction in 2.0.
  wb::Module tail;
  const u32 t = tail.type({}, {});
  tail.func(t, wb::op1(0x12, 0));
  CHECK(load_error(tail.build(), Features::wasm2()) == ErrorKind::Malformed);
  CHECK(!load_error(tail.build(), Features::wasm3()));
}

TEST(validator_rejects_ill_typed_code) {
  auto body_error = [](wb::Bytes params, wb::Bytes results, wb::Bytes body) {
    wb::Module m;
    m.func(m.type(std::move(params), std::move(results)), std::move(body));
    return load_error(m.build());
  };
  CHECK(body_error({}, {wb::kI32}, {}) == ErrorKind::Invalid);                       // missing result
  CHECK(body_error({}, {}, wb::i32_const(1)) == ErrorKind::Invalid);                 // value left over
  CHECK(body_error({}, {wb::kI32}, wb::i64_const(1)) == ErrorKind::Invalid);         // wrong type
  CHECK(body_error({}, {}, {0x6A}) == ErrorKind::Invalid);                           // i32.add on empty stack
  CHECK(body_error({}, {}, wb::local_get(0)) == ErrorKind::Invalid);                 // unknown local
  CHECK(body_error({}, {}, wb::br(1)) == ErrorKind::Invalid);                        // unknown label
  CHECK(body_error({}, {}, wb::call(5)) == ErrorKind::Invalid);                      // unknown function
  CHECK(body_error({}, {}, cat({wb::i32_const(0), {0x28, 0x02, 0x00, 0x1A}})) == ErrorKind::Invalid);  // no memory
  CHECK(body_error({}, {}, {0x05}) == ErrorKind::Invalid);                           // else without if
  CHECK(body_error({}, {}, {0xFE}) == ErrorKind::Malformed);                         // no such opcode
  CHECK(body_error({}, {}, {0x0B, 0x01}) == ErrorKind::Invalid);                     // code after the final end
  // if without else must have matching parameter and result types.
  CHECK(body_error({}, {wb::kI32}, cat({wb::i32_const(1), {0x04, wb::kI32}, wb::i32_const(2), {wb::kEnd}})) ==
        ErrorKind::Invalid);
  // Unreachable code is still type-checked, with a polymorphic stack.
  CHECK(!body_error({}, {wb::kI32}, {0x00, 0x6A}));                                  // unreachable; i32.add
  CHECK(body_error({}, {wb::kI32}, cat({{0x00}, wb::i64_const(0), {0x6A}})) == ErrorKind::Invalid);
}

TEST(validator_resolves_forward_branches_and_heights) {
  // (func (param i32) (result i32)
  //   block (result i32)  i32.const 7  local.get 0  br_if 0  drop  i32.const 9  end)
  wb::Module m;
  const u32 t = m.type({wb::kI32}, {wb::kI32});
  m.func(t, cat({{0x02, wb::kI32}, wb::i32_const(7), wb::local_get(0), wb::br_if(0), {0x1A}, wb::i32_const(9),
                 {wb::kEnd}}));
  const auto mod = must_load(m.build());
  REQUIRE(mod != nullptr);
  const Code& c = mod->code[0];
  REQUIRE(c.instrs.size() == 8);
  CHECK(c.instrs[3].opcode() == Op::BrIf);
  CHECK_EQ(c.instrs[3].a, 7u);                             // just after the block's end (index 6)
  CHECK_EQ(static_cast<u32>(c.instrs[3].b), 1u);           // carries one slot
  CHECK_EQ(static_cast<u32>(c.instrs[3].b >> 32), 1u);     // down to just above the one local
  CHECK(c.instrs[6].opcode() == Op::End);
  CHECK(c.instrs[7].opcode() == Op::FuncEnd);
  CHECK_EQ(c.local_slots, 1u);
  CHECK_EQ(c.max_slots, 3u);  // one local, two operands at the deepest point
  CHECK_EQ(c.offsets.size(), c.instrs.size());
}

TEST(validator_resolves_loops_ifs_and_returns) {
  // (func (param i32) (result i32) (local i32)
  //   loop  local.get 1  i32.const 1  i32.add  local.tee 1  local.get 0  i32.lt_u  br_if 0  end
  //   local.get 1)
  wb::Module m;
  const u32 t = m.type({wb::kI32}, {wb::kI32});
  m.func(t,
         cat({{0x03, wb::kBlockVoid}, wb::local_get(1), wb::i32_const(1), {0x6A}, wb::local_tee(1), wb::local_get(0),
              {0x49}, wb::br_if(0), {wb::kEnd}, wb::local_get(1)}),
         {1, 1, wb::kI32});
  // (func (param i32) (result i32)  local.get 0  if (result i32) i32.const 1 else i32.const 2 end)
  m.func(t, cat({wb::local_get(0), {0x04, wb::kI32}, wb::i32_const(1), {0x05}, wb::i32_const(2), {wb::kEnd}}));
  // (func (result i32)  i32.const 5  br 0)   -- a branch to the function label
  m.func(m.type({}, {wb::kI32}), cat({wb::i32_const(5), wb::br(0)}));
  const auto mod = must_load(m.build());
  REQUIRE(mod != nullptr);

  const Code& loop = mod->code[0];
  CHECK_EQ(loop.instrs[7].a, 0u);                         // back to the loop instruction itself
  CHECK_EQ(static_cast<u32>(loop.instrs[7].b), 0u);       // a loop label without parameters carries nothing
  CHECK_EQ(static_cast<u32>(loop.instrs[7].b >> 32), 2u); // two locals
  CHECK_EQ(loop.max_slots, 4u);

  const Code& ifelse = mod->code[1];
  CHECK(ifelse.instrs[1].opcode() == Op::If);
  CHECK_EQ(ifelse.instrs[1].a, 4u);  // false: continue after the else
  CHECK(ifelse.instrs[3].opcode() == Op::Else);
  CHECK_EQ(ifelse.instrs[3].a, 6u);  // end of the then-arm: continue after the end

  const Code& ret = mod->code[2];
  CHECK_EQ(ret.instrs[1].a, 2u);  // the function label is the final end
  CHECK(ret.instrs[2].opcode() == Op::FuncEnd);
}

TEST(a_function_may_declare_four_billion_locals) {
  // Legal to declare, impossible to call: the module must load without
  // allocating per-local storage, and a call must trap rather than crash.
  wb::Module m;
  const u32 t = m.type({}, {});
  m.export_func("big", m.func(t, {}, {0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, wb::kI64}));
  World w;
  REQUIRE(w.load(m.build()));
  CHECK(w.instance->module->code[0].max_slots > kMaxFrameSlots);
  CHECK(w.call("big").trap == Trap::StackExhausted);
}

TEST(unimplemented_proposals_are_reported_as_unsupported_not_malformed) {
  // A function type with a (ref null 0) parameter: byte 0x63 followed by a
  // type index. That is a typed function reference.
  const wb::Bytes typed_ref = {0x00, 'a', 's', 'm', 1, 0, 0, 0, 0x01, 0x06, 0x01, 0x60, 0x01, 0x63, 0x00, 0x00};
  CHECK(load_error(typed_ref, Features::wasm3()) == ErrorKind::Unsupported);
  CHECK(load_error(typed_ref, Features::wasm2()) == ErrorKind::Malformed);  // no such byte in 2.0
  // A struct type definition (GC).
  const wb::Bytes gc_struct = {0x00, 'a', 's', 'm', 1, 0, 0, 0, 0x01, 0x03, 0x01, 0x5F, 0x00};
  CHECK(load_error(gc_struct, Features::wasm3()) == ErrorKind::Unsupported);
  // call_ref inside a function body.
  wb::Module m;
  m.func(m.type({}, {}), {0x14, 0x00});
  CHECK(load_error(m.build(), Features::wasm3()) == ErrorKind::Unsupported);
  CHECK(load_error(m.build(), Features::wasm2()) == ErrorKind::Malformed);
  // A byte that is no value type in any version is still plain malformed.
  const wb::Bytes junk = {0x00, 'a', 's', 'm', 1, 0, 0, 0, 0x01, 0x05, 0x01, 0x60, 0x01, 0x12, 0x00};
  CHECK(load_error(junk, Features::wasm3()) == ErrorKind::Malformed);
}
