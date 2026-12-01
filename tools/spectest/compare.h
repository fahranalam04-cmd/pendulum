// Conversion between the spec-test JSON value notation and engine values,
// and the result comparison the spec tests define (including NaN classes).
#pragma once

#include <optional>
#include <string>

#include "json.h"
#include "runtime/value.h"

namespace spectest {

// Parses an argument such as {"type":"i32","value":"7"}. Returns nullopt for
// a type this runner does not know.
std::optional<pendulum::Value> parse_value(const json::Value& v);

// True if `actual` satisfies the expectation `expected`, which may be an
// exact value, a NaN class ("nan:canonical", "nan:arithmetic"), a reference
// pattern, or {"type":"either","values":[...]}.
bool matches(const pendulum::Value& actual, const json::Value& expected);

// NaN classes on raw bits, exposed for unit tests.
bool is_canonical_nan32(pendulum::u32 bits);
bool is_arithmetic_nan32(pendulum::u32 bits);
bool is_canonical_nan64(pendulum::u64 bits);
bool is_arithmetic_nan64(pendulum::u64 bits);

std::string describe(const pendulum::Value& v);

}  // namespace spectest
