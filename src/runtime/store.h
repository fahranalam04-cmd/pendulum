// The store: every piece of mutable state a set of module instances shares.
//
// Everything is addressed by index ("store address"), never by pointer, so
// the store can be snapshotted and restored without fix-ups. Instances keep
// index vectors mapping their module's index spaces to store addresses.
#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/common.h"
#include "runtime/memory.h"
#include "runtime/value.h"
#include "wasm/module.h"

namespace pendulum {

class Store;
struct Instance;
class Thread;
struct FastState;

// Limits on canonical state (docs/DESIGN.md section 7). They are part of the
// definition of an execution: two runs with different limits may differ.
struct StoreLimits {
  u32 max_frames = 65536;           // call depth
  u32 max_slots = 1u << 20;         // value-stack slots (8 MiB)
  u64 max_memory_pages = 65536;     // per memory (4 GiB)
  u64 max_table_elems = 10'000'000; // per table
  // Store-wide budgets: per-object caps alone do not bound a module that
  // declares many memories or tables.
  u64 max_total_memory_pages = 4 * 65536;  // all memories together (16 GiB)
  u64 max_total_table_elems = 20'000'000;  // all tables together
  u32 max_exceptions = 1u << 20;    // exception objects alive in the store
  u32 max_memories = 1024;          // memory instances in the store
  u32 max_tables = 4096;            // table instances in the store
  u32 max_host_reentry = 64;        // nested invokes from host functions
};

// What a host function sees of its caller.
struct HostContext {
  Store& store;
  Instance* caller;  // the instance whose code made the call; null if called from the API
  // A host function ends the whole invocation (WASI proc_exit) by setting
  // these and returning Trap::None. The driver then stops without resuming
  // the guest; the call instruction does not complete and is not a step.
  bool exit = false;
  u32 exit_code = 0;
};

// A host function: reads `args`, writes `results` (already sized and typed),
// returns Trap::None or a trap.
using HostFunc = std::function<Trap(HostContext&, std::span<const Value> args, std::span<Value> results)>;

struct FuncInst {
  u32 type_id = 0;                // canonical (store-wide) function type id
  const FuncType* type = nullptr;
  Instance* instance = nullptr;   // null for host functions
  const Code* code = nullptr;     // null for host functions
  u32 func_index = 0;             // index in its module
  u32 param_slots = 0;
  u32 result_slots = 0;
  const HostFunc* host = nullptr; // into Store::host_funcs; stable

  bool is_host() const { return code == nullptr; }
};

struct Table {
  TableType type;
  std::vector<u64> elems;  // reference slots
};

struct Global {
  GlobalType type;
  u64 lo = 0;
  u64 hi = 0;  // v128 only
};

struct Tag {
  u32 type_id = 0;
  u32 param_slots = 0;
};

// An exception that has been captured as a reference (catch_ref,
// catch_all_ref). An exnref slot holds its index in Store::exns plus one.
struct ExnObject {
  u32 tag = 0;  // store address of the tag
  std::vector<u64> payload;
};

struct Extern {
  ExternKind kind = ExternKind::Func;
  u32 addr = 0;
};

struct ElemInst {
  std::vector<u64> refs;  // emptied by elem.drop
};

struct DataInst {
  const u8* bytes = nullptr;  // into the module's binary
  u64 size = 0;               // set to 0 by data.drop
};

struct Instance {
  std::shared_ptr<const Module> module;
  // Store addresses, by module index space.
  std::vector<u32> funcs;
  std::vector<u32> tables;
  std::vector<u32> memories;
  std::vector<u32> globals;
  std::vector<u32> tags;
  std::vector<u32> type_ids;  // canonical id of each module type
  std::vector<ElemInst> elems;
  std::vector<DataInst> datas;
  // Direct pointers for the engines; the pointees have stable addresses.
  std::vector<Memory*> memory_ptrs;
  std::vector<Table*> table_ptrs;
  std::vector<Global*> global_ptrs;

  std::optional<Extern> find_export(std::string_view name) const;
};

// Interns function types so that type equality is integer equality.
class TypeRegistry {
 public:
  u32 intern(const FuncType& t);
  const FuncType& get(u32 id) const { return types_[id]; }

 private:
  std::deque<FuncType> types_;  // stable references
};

class Store {
 public:
  explicit Store(StoreLimits limits = {});
  ~Store();
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  StoreLimits limits;
  PageBudget page_budget;      // declared before `memories`, which refer to it
  u64 total_table_elems = 0;
  TypeRegistry types;
  // FuncInst is plain data and this vector may reallocate when a module is
  // instantiated, so code that can re-enter the store copies the entry.
  std::vector<FuncInst> funcs;
  std::deque<HostFunc> host_funcs;
  std::vector<std::unique_ptr<Memory>> memories;
  std::deque<Table> tables;
  std::deque<Global> globals;
  std::vector<Tag> tags;
  std::vector<ExnObject> exns;  // never reclaimed yet; see docs/DESIGN.md section 12
  std::vector<std::unique_ptr<Instance>> instances;

  // Allocation. Each returns the new store address.
  u32 add_host_func(const FuncType& type, HostFunc fn);
  // These two return nullopt if a limit or the host refuses the allocation.
  std::optional<u32> add_table(const TableType& type);  // min elements, all null
  std::optional<u32> add_memory(const MemType& type);
  // Grows a table by `n` elements set to `ref`. False if a limit, the
  // table's declared maximum or the host refuses.
  bool grow_table(Table& table, u64 n, u64 ref);
  // Turns an exception into an object. Returns its reference (index + 1), or
  // kNullRef if the store's exception limit is reached.
  u64 add_exception(u32 tag, const u64* payload, u32 slots);
  u32 add_global(const GlobalType& type, Value init);

  Value global_value(u32 addr) const;

  // The fast engine's options and translated code; null means every
  // invocation runs on the reference engine. Set with use_fast_engine()
  // (runtime/fast.h).
  std::unique_ptr<FastState> fast;

  // Execution support (see exec.cpp).
  std::unique_ptr<Thread> main_thread;
  u32 invoke_depth = 0;
  u64 invoke_count = 0;  // invocations started, ever; lets a recorder notice a host function re-entering
};

}  // namespace pendulum
