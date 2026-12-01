#include "runtime/linker.h"

#include <algorithm>

#include "runtime/exec.h"

namespace pendulum {

namespace {

Error unlinkable(std::string message) { return Error{ErrorKind::Unlinkable, std::move(message), 0}; }

// Import matching for limits: the provided object must be at least as large
// as required now, and must not be able to grow beyond the required maximum.
// `current` is the object's current size, which is what its minimum counts as.
bool limits_match(const Limits& provided, u64 current, const Limits& required) {
  if (provided.is64 != required.is64) return false;
  if (current < required.min) return false;
  if (required.has_max && (!provided.has_max || provided.max > required.max)) return false;
  return true;
}

}  // namespace

void Linker::define(std::string module, std::string name, Extern ext) {
  defs_[{std::move(module), std::move(name)}] = ext;
}

void Linker::define_instance(const std::string& module, const Instance& instance) {
  for (const Export& e : instance.module->exports) define(module, e.name, *instance.find_export(e.name));
}

u32 Linker::define_host_func(Store& store, std::string module, std::string name, const FuncType& type,
                             HostFunc fn) {
  const u32 addr = store.add_host_func(type, std::move(fn));
  define(std::move(module), std::move(name), Extern{ExternKind::Func, addr});
  return addr;
}

std::optional<Extern> Linker::resolve(const std::string& module, const std::string& name) const {
  const auto it = defs_.find({module, name});
  if (it == defs_.end()) return std::nullopt;
  return it->second;
}

Instantiation Linker::instantiate(Store& store, std::shared_ptr<const Module> mod, u64 start_step_limit) const {
  Instantiation out;
  const Module& m = *mod;

  // ---- 1. Resolve and check every import before touching the store. ----
  std::vector<u32> import_addrs;
  import_addrs.reserve(m.imports.size());
  for (const Import& imp : m.imports) {
    const std::optional<Extern> ext = resolve(imp.module, imp.name);
    const std::string what = imp.module + "." + imp.name;
    if (!ext) {
      out.error = unlinkable("unknown import: " + what);
      return out;
    }
    bool ok = ext->kind == imp.kind;
    if (ok) {
      switch (imp.kind) {
        case ExternKind::Func:
          ok = store.funcs[ext->addr].type_id == store.types.intern(m.func_type(imp.index));
          break;
        case ExternKind::Table: {
          const Table& t = store.tables[ext->addr];
          const TableType& want = m.tables[imp.index];
          ok = t.type.elem == want.elem && limits_match(t.type.limits, t.elems.size(), want.limits);
          break;
        }
        case ExternKind::Memory: {
          const Memory& mem = *store.memories[ext->addr];
          ok = limits_match(mem.type().limits, mem.pages(), m.memories[imp.index].limits);
          break;
        }
        case ExternKind::Global: {
          const Global& g = store.globals[ext->addr];
          const GlobalType& want = m.globals[imp.index];
          ok = g.type.mut == want.mut && g.type.type == want.type;
          break;
        }
        case ExternKind::Tag:
          ok = store.tags[ext->addr].type_id == store.types.intern(m.types[m.tags[imp.index]]);
          break;
      }
    }
    if (!ok) {
      out.error = unlinkable("incompatible import type: " + what);
      return out;
    }
    import_addrs.push_back(ext->addr);
  }

  // Resource limits are checked up front too, so that a refusal leaves the
  // store untouched.
  if (store.memories.size() + (m.memories.size() - m.num_imported_memories) > store.limits.max_memories) {
    out.error = unlinkable("the module would exceed the store's limit on memories");
    return out;
  }
  if (store.tables.size() + (m.tables.size() - m.num_imported_tables) > store.limits.max_tables) {
    out.error = unlinkable("the module would exceed the store's limit on tables");
    return out;
  }
  for (u32 i = m.num_imported_tables; i < m.tables.size(); ++i)
    if (m.tables[i].limits.min > store.limits.max_table_elems) {
      out.error = unlinkable("table minimum size exceeds the configured limit");
      return out;
    }
  for (u32 i = m.num_imported_memories; i < m.memories.size(); ++i)
    if (m.memories[i].limits.min > store.limits.max_memory_pages) {
      out.error = unlinkable("memory minimum size exceeds the configured limit");
      return out;
    }

  // ---- 2. Allocate. From here on the instance stays in the store. ----
  store.instances.push_back(std::make_unique<Instance>());
  Instance& inst = *store.instances.back();
  out.instance = &inst;
  inst.module = mod;

  inst.type_ids.reserve(m.types.size());
  for (const FuncType& t : m.types) inst.type_ids.push_back(store.types.intern(t));

  for (std::size_t i = 0; i < m.imports.size(); ++i) {
    switch (m.imports[i].kind) {
      case ExternKind::Func: inst.funcs.push_back(import_addrs[i]); break;
      case ExternKind::Table: inst.tables.push_back(import_addrs[i]); break;
      case ExternKind::Memory: inst.memories.push_back(import_addrs[i]); break;
      case ExternKind::Global: inst.globals.push_back(import_addrs[i]); break;
      case ExternKind::Tag: inst.tags.push_back(import_addrs[i]); break;
    }
  }

  for (u32 i = 0; i < m.bodies.size(); ++i) {
    const u32 func_index = m.num_imported_funcs + i;
    FuncInst f;
    f.type_id = inst.type_ids[m.funcs[func_index]];
    f.type = &store.types.get(f.type_id);
    f.instance = &inst;
    f.code = &m.code[i];
    f.func_index = func_index;
    f.param_slots = m.code[i].param_slots;
    f.result_slots = m.code[i].result_slots;
    store.funcs.push_back(f);
    inst.funcs.push_back(static_cast<u32>(store.funcs.size() - 1));
  }
  for (u32 i = m.num_imported_tables; i < m.tables.size(); ++i) {
    const std::optional<u32> addr = store.add_table(m.tables[i]);
    if (!addr) {
      out.error = unlinkable("a table's minimum size exceeds a store limit or what the host can allocate");
      return out;
    }
    inst.tables.push_back(*addr);
  }
  for (u32 i = m.num_imported_memories; i < m.memories.size(); ++i) {
    const std::optional<u32> addr = store.add_memory(m.memories[i]);
    if (!addr) {
      out.error = unlinkable("a memory's minimum size exceeds a store limit or what the host can allocate");
      return out;
    }
    inst.memories.push_back(*addr);
  }
  for (u32 i = m.num_imported_tags; i < m.tags.size(); ++i) {
    store.tags.push_back(Tag{inst.type_ids[m.tags[i]], slot_count(m.types[m.tags[i]].params)});
    inst.tags.push_back(static_cast<u32>(store.tags.size() - 1));
  }
  // Globals are initialised in order; an initialiser may read imported
  // globals, earlier globals (3.0) and function references.
  for (u32 i = m.num_imported_globals; i < m.globals.size(); ++i) {
    const Value v = eval_const(store, inst, m.global_inits[i - m.num_imported_globals], m.globals[i].type);
    inst.globals.push_back(store.add_global(m.globals[i], v));
  }

  // Table initialisers may read globals, so they run after the globals exist.
  for (u32 i = m.num_imported_tables; i < m.tables.size(); ++i) {
    const ConstExpr& init = m.table_inits[i - m.num_imported_tables];
    if (init.instrs.empty()) continue;
    Table& table = store.tables[inst.tables[i]];
    std::fill(table.elems.begin(), table.elems.end(), eval_const(store, inst, init, table.type.elem).lo);
  }

  for (u32 a : inst.memories) inst.memory_ptrs.push_back(store.memories[a].get());
  for (u32 a : inst.tables) inst.table_ptrs.push_back(&store.tables[a]);
  for (u32 a : inst.globals) inst.global_ptrs.push_back(&store.globals[a]);

  inst.elems.resize(m.elems.size());
  for (std::size_t i = 0; i < m.elems.size(); ++i) {
    const ElemSegment& seg = m.elems[i];
    inst.elems[i].refs.reserve(seg.items.size());
    for (const ConstExpr& item : seg.items)
      inst.elems[i].refs.push_back(eval_const(store, inst, item, seg.type).lo);
  }
  inst.datas.resize(m.datas.size());
  for (std::size_t i = 0; i < m.datas.size(); ++i) {
    inst.datas[i].bytes = m.bytes.data() + m.datas[i].bytes_offset;
    inst.datas[i].size = m.datas[i].bytes_size;
  }

  // ---- 3. Active element segments, in order. Each is all-or-nothing, but
  //         the effects of earlier segments persist if a later one traps. ----
  for (std::size_t i = 0; i < m.elems.size(); ++i) {
    const ElemSegment& seg = m.elems[i];
    if (seg.mode == ElemSegment::Mode::Active) {
      Table& table = *inst.table_ptrs[seg.table];
      const u64 offset =
          eval_const(store, inst, seg.offset, table.type.limits.is64 ? ValType::i64() : ValType::i32()).lo;
      const u64 n = inst.elems[i].refs.size();
      if (n > table.elems.size() || offset > table.elems.size() - n) {
        out.trap = Trap::TableOutOfBounds;
        return out;
      }
      std::copy(inst.elems[i].refs.begin(), inst.elems[i].refs.end(),
                table.elems.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    if (seg.mode != ElemSegment::Mode::Passive) inst.elems[i].refs = {};  // elem.drop
  }

  // ---- 4. Active data segments. ----
  for (std::size_t i = 0; i < m.datas.size(); ++i) {
    const DataSegment& seg = m.datas[i];
    if (seg.mode != DataSegment::Mode::Active) continue;
    Memory& mem = *inst.memory_ptrs[seg.memory];
    const u64 offset = eval_const(store, inst, seg.offset, mem.is64() ? ValType::i64() : ValType::i32()).lo;
    const u64 n = inst.datas[i].size;
    if (!mem.in_bounds(offset, n)) {
      out.trap = Trap::MemoryOutOfBounds;
      return out;
    }
    if (n) std::memcpy(mem.write_ptr(offset, n), inst.datas[i].bytes, static_cast<std::size_t>(n));
    inst.datas[i].size = 0;  // data.drop
  }

  // ---- 5. Start function. ----
  if (m.start) out.trap = invoke(store, inst.funcs[*m.start], {}, start_step_limit).trap;
  return out;
}

}  // namespace pendulum
