// Slot <-> typed value, shared by the engines.
//
// A slot holds an i32 or f32 zero-extended to 64 bits; floats are stored as
// their bit patterns.
#pragma once

#include <bit>
#include <type_traits>

#include "base/common.h"

namespace pendulum {

template <class T>
inline T from_slot(u64 s) {
  if constexpr (std::is_same_v<T, f32>) {
    return std::bit_cast<f32>(static_cast<u32>(s));
  } else if constexpr (std::is_same_v<T, f64>) {
    return std::bit_cast<f64>(s);
  } else {
    return static_cast<T>(s);
  }
}

template <class T>
inline u64 to_slot(T v) {
  if constexpr (std::is_same_v<T, f32>) {
    return std::bit_cast<u32>(v);
  } else if constexpr (std::is_same_v<T, f64>) {
    return std::bit_cast<u64>(v);
  } else if constexpr (sizeof(T) == 8) {
    return static_cast<u64>(v);
  } else {
    return static_cast<u32>(v);  // zero-extend, including from i32
  }
}

}  // namespace pendulum
