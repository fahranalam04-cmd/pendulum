// libFuzzer entry point for the decoder and validator.
//
// Built only with Clang and -DPENDULUM_LIBFUZZER=ON (see CMakeLists.txt); run
// by the manually triggered "fuzz" workflow under AddressSanitizer and
// UndefinedBehaviorSanitizer. Any input must end in a module or an error.
#include <cstddef>
#include <cstdint>

#include "wasm/module.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace pendulum;
  // Both language levels: they take different paths through the decoder.
  (void)load_module(Bytes(data, size), Features::wasm3());
  (void)load_module(Bytes(data, size), Features::wasm2());
  return 0;
}
