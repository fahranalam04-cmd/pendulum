// A small JSON reader for the spec-test scripts produced by
// `wasm-tools json-from-wast`. Not a general-purpose library.
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace json {

struct Member;

struct Value {
  enum class Kind { Null, Bool, Number, String, Array, Object };
  Kind kind = Kind::Null;
  bool boolean = false;
  double number = 0;
  std::string string;
  std::vector<Value> array;
  std::vector<Member> object;  // Member is defined below, once Value is complete

  // Member lookup; nullptr if this is not an object or has no such key.
  const Value* get(std::string_view key) const;
  // The string member `key`, or `fallback` if absent.
  std::string str(std::string_view key, std::string_view fallback = "") const;
  bool has(std::string_view key) const { return get(key) != nullptr; }
};

struct Member {
  std::string key;
  Value value;
};

// Parses a complete JSON document. Throws std::runtime_error on bad input.
Value parse(std::string_view text);

}  // namespace json
