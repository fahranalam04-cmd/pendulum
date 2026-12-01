#pragma once

#include "base/common.h"

namespace pendulum {

// True if `bytes` is well-formed UTF-8 as the WebAssembly spec defines it:
// shortest encodings only, no surrogates, nothing above U+10FFFF.
bool is_valid_utf8(Bytes bytes);

}  // namespace pendulum
