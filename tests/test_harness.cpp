// The conformance harness's own pieces: the JSON reader and the comparison
// that decides whether a result matches an expectation.
#include "compare.h"
#include "json.h"
#include "test.h"

using namespace pendulum;

TEST(json_parses_the_shapes_the_spec_scripts_use) {
  const json::Value v = json::parse(
      R"({"source_filename":"x.wast","commands":[{"type":"assert_return","line":12,)"
      R"("action":{"type":"invoke","field":"a\u0000b\"\\\né😀","args":[]},"expected":[]}]})");
  const json::Value* cmds = v.get("commands");
  REQUIRE(cmds != nullptr);
  REQUIRE(cmds->array.size() == 1);
  CHECK_EQ(cmds->array[0].get("line")->number, 12.0);
  const std::string field = cmds->array[0].get("action")->str("field");
  // NUL, quote, backslash, newline, U+00E9 as two bytes, U+1F600 as four.
  const std::string want = std::string("a\0b\"\\\n", 6) + "\xC3\xA9" + "\xF0\x9F\x98\x80";
  CHECK(field == want);
  CHECK(v.str("missing", "fallback") == "fallback");
  bool threw = false;
  try {
    json::parse("{\"a\": [1, 2");
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(nan_classes_follow_the_specification) {
  using namespace spectest;
  // canonical: only the top mantissa bit, either sign
  CHECK(is_canonical_nan32(0x7FC00000u));
  CHECK(is_canonical_nan32(0xFFC00000u));
  CHECK(!is_canonical_nan32(0x7FC00001u));
  CHECK(!is_canonical_nan32(0x7FA00000u));
  CHECK(!is_canonical_nan32(0x7F800000u));  // infinity
  CHECK(is_canonical_nan64(0xFFF8000000000000ull));
  CHECK(!is_canonical_nan64(0x7FF8000000000001ull));
  // arithmetic: any quiet NaN
  CHECK(is_arithmetic_nan32(0x7FC00000u));
  CHECK(is_arithmetic_nan32(0xFFC12345u));
  CHECK(!is_arithmetic_nan32(0x7FA00000u));  // signalling: top mantissa bit clear
  CHECK(!is_arithmetic_nan32(0x7F800000u));
  CHECK(!is_arithmetic_nan32(0x3F800000u));  // 1.0
  CHECK(is_arithmetic_nan64(0x7FFFFFFFFFFFFFFFull));
  CHECK(!is_arithmetic_nan64(0x7FF4000000000000ull));
}

TEST(result_matching) {
  using namespace spectest;
  auto exp = [](const char* text) { return json::parse(text); };
  CHECK(matches(Value::i32(0xFFFFFFFF), exp(R"({"type":"i32","value":"4294967295"})")));
  CHECK(matches(Value::i32(0xFFFFFFFF), exp(R"({"type":"i32","value":"-1"})")));
  CHECK(!matches(Value::i32(1), exp(R"({"type":"i32","value":"2"})")));
  CHECK(!matches(Value::i32(1), exp(R"({"type":"i64","value":"1"})")));  // the type must match too
  CHECK(matches(Value::i64(~0ull), exp(R"({"type":"i64","value":"18446744073709551615"})")));
  // Floats compare by bit pattern: -0 is not +0, and a NaN is not "any NaN".
  CHECK(matches(Value::f32_bits(0x80000000u), exp(R"({"type":"f32","value":"2147483648"})")));
  CHECK(!matches(Value::f32_bits(0x00000000u), exp(R"({"type":"f32","value":"2147483648"})")));
  CHECK(matches(Value::f32_bits(0xFFC00000u), exp(R"({"type":"f32","value":"nan:canonical"})")));
  CHECK(!matches(Value::f32_bits(0x7FC00001u), exp(R"({"type":"f32","value":"nan:canonical"})")));
  CHECK(matches(Value::f32_bits(0x7FC00001u), exp(R"({"type":"f32","value":"nan:arithmetic"})")));
  CHECK(!matches(Value::f64_bits(0x7FF0000000000000ull), exp(R"({"type":"f64","value":"nan:arithmetic"})")));
  CHECK(!matches(Value::f32_bits(0x7FC00000u), exp(R"({"type":"f32","value":"2143289345"})")));
  // v128 by lanes, with NaN classes per lane.
  V128 v;
  for (unsigned i = 0; i < 16; ++i) v.bytes[i] = static_cast<u8>(i);
  CHECK(matches(Value::v128(v), exp(R"({"type":"v128","lane_type":"i32","value":["50462976","117835012","185207048","252579084"]})")));
  CHECK(!matches(Value::v128(v), exp(R"({"type":"v128","lane_type":"i32","value":["50462976","117835012","185207048","0"]})")));
  V128 nans;
  const u32 lanes[4] = {0x7FC00000u, 0xFFC00000u, 0x7FC00123u, 0x3F800000u};
  std::memcpy(nans.bytes, lanes, 16);
  CHECK(matches(Value::v128(nans), exp(R"({"type":"v128","lane_type":"f32","value":["nan:canonical","nan:canonical","nan:arithmetic","1065353216"]})")));
  CHECK(!matches(Value::v128(nans), exp(R"({"type":"v128","lane_type":"f32","value":["nan:canonical","nan:canonical","nan:canonical","1065353216"]})")));
  // References.
  CHECK(matches(Value::null_ref(ValType::externref()), exp(R"({"type":"externref","value":"null"})")));
  CHECK(matches(Value::extern_ref(7), exp(R"({"type":"externref","value":"7"})")));
  CHECK(!matches(Value::extern_ref(7), exp(R"({"type":"externref","value":"8"})")));
  CHECK(!matches(Value::extern_ref(0), exp(R"({"type":"externref","value":"null"})")));
  CHECK(!matches(Value::null_ref(ValType::funcref()), exp(R"({"type":"externref","value":"null"})")));
  CHECK(matches(Value::func_ref(3), exp(R"({"type":"funcref"})")));
  CHECK(!matches(Value::null_ref(ValType::funcref()), exp(R"({"type":"funcref"})")));
  // Alternatives.
  CHECK(matches(Value::i32(2), exp(R"({"type":"either","values":[{"type":"i32","value":"1"},{"type":"i32","value":"2"}]})")));
  CHECK(!matches(Value::i32(3), exp(R"({"type":"either","values":[{"type":"i32","value":"1"},{"type":"i32","value":"2"}]})")));
}

TEST(argument_parsing) {
  using namespace spectest;
  auto arg = [](const char* text) { return parse_value(json::parse(text)); };
  CHECK_EQ(arg(R"({"type":"i32","value":"4294967295"})")->as_i32(), 0xFFFFFFFFu);
  CHECK_EQ(arg(R"({"type":"f64","value":"9221120237041090560"})")->lo, 0x7FF8000000000000ull);
  const auto v = arg(R"({"type":"v128","lane_type":"i16","value":["1","2","3","4","5","6","7","65535"]})");
  REQUIRE(v.has_value());
  CHECK_EQ(v->as_v128().bytes[0], 1);
  CHECK_EQ(v->as_v128().bytes[15], 0xFF);
  CHECK(arg(R"({"type":"externref","value":"null"})")->is_null_ref());
  CHECK_EQ(arg(R"({"type":"externref","value":"5"})")->ref_payload(), 5ull);
  CHECK(!arg(R"({"type":"structref"})").has_value());
}
