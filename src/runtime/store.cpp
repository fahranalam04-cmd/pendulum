#include "runtime/store.h"

#include "runtime/thread.h"

namespace pendulum {

u32 TypeRegistry::intern(const FuncType& t) {
  for (u32 i = 0; i < types_.size(); ++i)
    if (types_[i] == t) return i;
  types_.push_back(t);
  return static_cast<u32>(types_.size() - 1);
}

Store::Store(StoreLimits l) : limits(l) {
  // Slot offsets are 32-bit and frames are capped at kMaxFrameSlots.
  if (limits.max_slots > (1u << 30)) limits.max_slots = 1u << 30;
  if (limits.max_slots < 64) limits.max_slots = 64;
  if (limits.max_frames < 1) limits.max_frames = 1;
}

Store::~Store() = default;

u32 Store::add_host_func(const FuncType& type, HostFunc fn) {
  FuncInst f;
  f.type_id = types.intern(type);
  f.type = &types.get(f.type_id);
  f.param_slots = slot_count(type.params);
  f.result_slots = slot_count(type.results);
  host_funcs.push_back(std::move(fn));
  f.host = &host_funcs.back();
  funcs.push_back(f);
  return static_cast<u32>(funcs.size() - 1);
}

u32 Store::add_table(const TableType& type) {
  Table t;
  t.type = type;
  t.elems.assign(static_cast<std::size_t>(type.limits.min), kNullRef);
  tables.push_back(std::move(t));
  return static_cast<u32>(tables.size() - 1);
}

std::optional<u32> Store::add_memory(const MemType& type) {
  auto m = std::make_unique<Memory>(type, limits.max_memory_pages);
  if (!m->ok()) return std::nullopt;
  memories.push_back(std::move(m));
  return static_cast<u32>(memories.size() - 1);
}

u32 Store::add_global(const GlobalType& type, Value init) {
  Global g;
  g.type = type;
  g.lo = init.lo;
  g.hi = init.hi;
  globals.push_back(g);
  return static_cast<u32>(globals.size() - 1);
}

Value Store::global_value(u32 addr) const {
  const Global& g = globals[addr];
  return Value{g.type.type, g.lo, g.hi};
}

std::optional<Extern> Instance::find_export(std::string_view name) const {
  const Export* e = module->find_export(name);
  if (!e) return std::nullopt;
  switch (e->kind) {
    case ExternKind::Func: return Extern{e->kind, funcs[e->index]};
    case ExternKind::Table: return Extern{e->kind, tables[e->index]};
    case ExternKind::Memory: return Extern{e->kind, memories[e->index]};
    case ExternKind::Global: return Extern{e->kind, globals[e->index]};
    case ExternKind::Tag: return Extern{e->kind, tags[e->index]};
  }
  return std::nullopt;
}

}  // namespace pendulum
