// Import resolution and instantiation.
#pragma once

#include <map>
#include <optional>
#include <string>

#include "runtime/store.h"

namespace pendulum {

// The outcome of instantiating a module. Exactly one of three cases:
//   - error is set: an import could not be resolved or did not match
//     (the module is "unlinkable"); nothing was added to the store;
//   - trap != None: a segment was out of bounds or the start function
//     trapped. The instance exists and stays alive: writes made before the
//     trap persist and its functions may already be referenced from shared
//     tables, as the specification requires;
//   - otherwise: success.
struct Instantiation {
  Instance* instance = nullptr;
  std::optional<Error> error;
  Trap trap = Trap::None;

  bool ok() const { return !error && trap == Trap::None; }
};

class Linker {
 public:
  // Makes `ext` available to imports of (module, name).
  void define(std::string module, std::string name, Extern ext);
  // Makes every export of `instance` available under `module`.
  void define_instance(const std::string& module, const Instance& instance);
  // Allocates a host function in the store and defines it.
  u32 define_host_func(Store& store, std::string module, std::string name, const FuncType& type,
                       HostFunc fn);

  std::optional<Extern> resolve(const std::string& module, const std::string& name) const;

  Instantiation instantiate(Store& store, std::shared_ptr<const Module> module) const;

 private:
  std::map<std::pair<std::string, std::string>, Extern> defs_;
};

}  // namespace pendulum
