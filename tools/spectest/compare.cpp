#include "compare.h"

#include <cstdio>
#include <cstdlib>

namespace spectest {

using namespace pendulum;

// A canonical NaN has only the top mantissa bit set; its sign is free.
bool is_canonical_nan32(u32 bits) { return (bits & 0x7FFF'FFFFu) == 0x7FC0'0000u; }
bool is_canonical_nan64(u64 bits) { return (bits & 0x7FFF'FFFF'FFFF'FFFFull) == 0x7FF8'0000'0000'0000ull; }
// An arithmetic NaN is any quiet NaN: exponent all ones and the top mantissa
// bit set; the rest of the payload and the sign are free.
bool is_arithmetic_nan32(u32 bits) { return (bits & 0x7FC0'0000u) == 0x7FC0'0000u; }
bool is_arithmetic_nan64(u64 bits) { return (bits & 0x7FF8'0000'0000'0000ull) == 0x7FF8'0000'0000'0000ull; }

namespace {

// Integers appear in decimal, either unsigned or (in a few scripts) with a
// minus sign; both denote the same two's-complement bits once truncated.
u64 parse_u64(const std::string& s) {
  if (!s.empty() && s[0] == '-') return static_cast<u64>(std::strtoll(s.c_str(), nullptr, 10));
  return std::strtoull(s.c_str(), nullptr, 10);
}

unsigned lane_bytes(const std::string& lane_type) {
  if (lane_type == "i8") return 1;
  if (lane_type == "i16") return 2;
  if (lane_type == "i32" || lane_type == "f32") return 4;
  return 8;
}

bool float_matches(const std::string& expected, u64 actual_bits, bool is32) {
  if (expected == "nan:canonical")
    return is32 ? is_canonical_nan32(static_cast<u32>(actual_bits)) : is_canonical_nan64(actual_bits);
  if (expected == "nan:arithmetic")
    return is32 ? is_arithmetic_nan32(static_cast<u32>(actual_bits)) : is_arithmetic_nan64(actual_bits);
  return parse_u64(expected) == actual_bits;
}

}  // namespace

std::optional<Value> parse_value(const json::Value& v) {
  const std::string type = v.str("type");
  const json::Value* val = v.get("value");
  if (type == "i32" && val) return Value::i32(static_cast<u32>(parse_u64(val->string)));
  if (type == "i64" && val) return Value::i64(parse_u64(val->string));
  if (type == "f32" && val) return Value::f32_bits(static_cast<u32>(parse_u64(val->string)));
  if (type == "f64" && val) return Value::f64_bits(parse_u64(val->string));
  if (type == "v128" && val) {
    const unsigned n = lane_bytes(v.str("lane_type"));
    V128 bytes;
    for (std::size_t i = 0; i < val->array.size() && (i + 1) * n <= 16; ++i) {
      const u64 lane = parse_u64(val->array[i].string);
      std::memcpy(bytes.bytes + i * n, &lane, n);
    }
    return Value::v128(bytes);
  }
  if (type == "externref" && val)
    return val->string == "null" ? Value::null_ref(ValType::externref())
                                 : Value::extern_ref(parse_u64(val->string));
  if (type == "funcref" && val && val->string == "null") return Value::null_ref(ValType::funcref());
  return std::nullopt;
}

bool matches(const Value& actual, const json::Value& expected) {
  const std::string type = expected.str("type");
  const json::Value* val = expected.get("value");
  if (type == "either") {
    const json::Value* alts = expected.get("values");
    if (!alts) return false;
    for (const json::Value& alt : alts->array)
      if (matches(actual, alt)) return true;
    return false;
  }
  switch (actual.type.kind) {
    case ValType::I32: return type == "i32" && val && static_cast<u32>(parse_u64(val->string)) == actual.as_i32();
    case ValType::I64: return type == "i64" && val && parse_u64(val->string) == actual.as_i64();
    case ValType::F32: return type == "f32" && val && float_matches(val->string, actual.lo, true);
    case ValType::F64: return type == "f64" && val && float_matches(val->string, actual.lo, false);
    case ValType::V128: {
      if (type != "v128" || !val) return false;
      const std::string lane_type = expected.str("lane_type");
      const unsigned n = lane_bytes(lane_type);
      if (val->array.size() * n != 16) return false;
      const V128 bytes = actual.as_v128();
      for (std::size_t i = 0; i < val->array.size(); ++i) {
        u64 lane = 0;
        std::memcpy(&lane, bytes.bytes + i * n, n);
        const std::string& want = val->array[i].string;
        const bool ok = lane_type == "f32"   ? float_matches(want, lane, true)
                        : lane_type == "f64" ? float_matches(want, lane, false)
                                             : (parse_u64(want) & (n == 8 ? ~0ull : (1ull << (n * 8)) - 1)) == lane;
        if (!ok) return false;
      }
      return true;
    }
    case ValType::Ref: {
      const bool is_func = actual.type.heap == kHeapFunc;
      const bool is_extern = actual.type.heap == kHeapExtern;
      if (type == "funcref" && !is_func) return false;
      if (type == "externref" && !is_extern) return false;
      const bool is_exn = actual.type.heap == kHeapExn;
      if (type == "exnref" && !is_exn) return false;
      if (type != "funcref" && type != "externref" && type != "exnref" && type != "refnull") return false;
      if (type == "refnull") return actual.is_null_ref();
      if (!val) return !actual.is_null_ref();  // "any non-null reference of this type"
      if (val->string == "null") return actual.is_null_ref();
      return is_extern && !actual.is_null_ref() && actual.ref_payload() == parse_u64(val->string);
    }
    default: return false;
  }
}

std::string describe(const Value& v) {
  char buf[96];
  switch (v.type.kind) {
    case ValType::I32: std::snprintf(buf, sizeof buf, "i32:%u", v.as_i32()); break;
    case ValType::I64: std::snprintf(buf, sizeof buf, "i64:%llu", static_cast<unsigned long long>(v.lo)); break;
    case ValType::F32: std::snprintf(buf, sizeof buf, "f32:0x%08x", v.as_i32()); break;
    case ValType::F64: std::snprintf(buf, sizeof buf, "f64:0x%016llx", static_cast<unsigned long long>(v.lo)); break;
    case ValType::V128:
      std::snprintf(buf, sizeof buf, "v128:0x%016llx%016llx", static_cast<unsigned long long>(v.hi),
                    static_cast<unsigned long long>(v.lo));
      break;
    default:
      std::snprintf(buf, sizeof buf, "ref:%s%llu", v.is_null_ref() ? "null/" : "",
                    static_cast<unsigned long long>(v.lo));
  }
  return buf;
}

}  // namespace spectest
