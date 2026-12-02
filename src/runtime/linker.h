// Import resolution and instantiation.
#pragma once

#include <map>
#include <optional>
#include <string>

#include "runtime/store.h"

namespace pendulum {

// The outcome of instantiating a module. Exactly one of three cases:
//   - error is set: the module was refused. If an import could not be
//     resolved or did not match (the module is "unlinkable"), or a declared
//     minimum exceeds a per-object limit, nothing was added to the store. If
//     a store-wide budget ran out part-way through allocation, the objects
//     already allocated stay in the store, unreachable, until it is destroyed;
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

  // `start_step_limit` bounds the module's start function, which otherwise
  // runs to completion: without it a hostile module can hang instantiation.
  // Reaching it is reported as Trap::FuelExhausted.
  Instantiation instantiate(Store& store, std::shared_ptr<const Module> module,
                            u64 start_step_limit = ~static_cast<u64>(0)) const;

 private:
  std::map<std::pair<std::string, std::string>, Extern> defs_;
};

}  // namespace pendulum
