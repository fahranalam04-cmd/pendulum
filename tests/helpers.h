// Shared helpers for tests that load and run small modules.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "runtime/exec.h"
#include "runtime/linker.h"
#include "test.h"
#include "wasm/module.h"
#include "wasm_builder.h"

namespace helpers {

using namespace pendulum;

// The kind of error loading `binary` produces, or nullopt if it loads.
inline std::optional<ErrorKind> load_error(const wb::Bytes& binary, Features f = Features::wasm3()) {
  auto m = load_module(pendulum::Bytes(binary), f);
  if (m) return std::nullopt;
  return m.error().kind;
}

// A store with one instantiated module.
struct World {
  Store store;
  Linker linker;
  Instance* instance = nullptr;
  Instantiation result;

  explicit World(StoreLimits limits = {}) : store(limits) {}

  bool load(const wb::Bytes& binary, Features f = Features::wasm3()) {
    auto m = load_module(pendulum::Bytes(binary), f);
    if (!m) {
      std::printf("  load failed: %s\n", m.error().message.c_str());
      return false;
    }
    result = linker.instantiate(store, *m);
    instance = result.instance;
    return result.ok();
  }

  u32 func(const std::string& name) const { return instance->find_export(name)->addr; }

  InvokeResult call(const std::string& name, std::vector<Value> args = {}, u64 limit = kNoStepLimit) {
    return invoke(store, func(name), args, limit);
  }
};

}  // namespace helpers
