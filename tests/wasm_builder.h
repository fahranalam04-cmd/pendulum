// Assembles small WebAssembly binaries for tests, section by section.
// Function bodies are given as raw instruction bytes; see the kOp constants
// and the leb()/sleb() helpers.
#pragma once

#include <initializer_list>
#include <string>
#include <vector>

#include "base/common.h"

namespace wb {

using pendulum::u32;
using pendulum::u64;
using pendulum::u8;
using Bytes = std::vector<u8>;

inline void leb(Bytes& out, u64 v) {
  do {
    u8 b = v & 0x7F;
    v >>= 7;
    if (v) b |= 0x80;
    out.push_back(b);
  } while (v);
}

inline void sleb(Bytes& out, pendulum::i64 v) {
  for (;;) {
    const u8 b = v & 0x7F;
    v >>= 7;  // arithmetic
    if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) {
      out.push_back(b);
      return;
    }
    out.push_back(b | 0x80);
  }
}

inline Bytes uleb(u64 v) {
  Bytes b;
  leb(b, v);
  return b;
}

// Concatenates byte sequences: cat({a, b, {0x0B}}).
inline Bytes cat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}

inline Bytes i32_const(pendulum::i32 v) {
  Bytes b{0x41};
  sleb(b, v);
  return b;
}
inline Bytes i64_const(pendulum::i64 v) {
  Bytes b{0x42};
  sleb(b, v);
  return b;
}
inline Bytes op1(u8 opcode, u32 index) {  // an opcode with one LEB index
  Bytes b{opcode};
  leb(b, index);
  return b;
}
inline Bytes local_get(u32 i) { return op1(0x20, i); }
inline Bytes local_set(u32 i) { return op1(0x21, i); }
inline Bytes local_tee(u32 i) { return op1(0x22, i); }
inline Bytes call(u32 f) { return op1(0x10, f); }
inline Bytes br(u32 l) { return op1(0x0C, l); }
inline Bytes br_if(u32 l) { return op1(0x0D, l); }

inline constexpr u8 kI32 = 0x7F, kI64 = 0x7E, kF32 = 0x7D, kF64 = 0x7C, kV128 = 0x7B;
inline constexpr u8 kFuncref = 0x70, kExternref = 0x6F;
inline constexpr u8 kEnd = 0x0B, kBlockVoid = 0x40;

struct Func {
  u32 type;
  Bytes locals;  // already-encoded local declarations, e.g. {1, 1, kI32} = one group of one i32
  Bytes body;    // instructions, without the final end
};

class Module {
 public:
  u32 type(Bytes params, Bytes results) {
    Bytes t{0x60};
    leb(t, params.size());
    t.insert(t.end(), params.begin(), params.end());
    leb(t, results.size());
    t.insert(t.end(), results.begin(), results.end());
    types_.push_back(t);
    return static_cast<u32>(types_.size() - 1);
  }
  u32 import_func(const std::string& module, const std::string& name, u32 type_index) {
    Bytes e;
    name_to(e, module);
    name_to(e, name);
    e.push_back(0x00);
    leb(e, type_index);
    imports_.push_back(e);
    return num_imported_funcs_++;
  }
  // Any other import: `desc` is the encoded import description, e.g.
  // {0x01, kFuncref, 0x00, 10} for a funcref table with minimum 10.
  void import_raw(const std::string& module, const std::string& name, Bytes desc) {
    Bytes e;
    name_to(e, module);
    name_to(e, name);
    e.insert(e.end(), desc.begin(), desc.end());
    imports_.push_back(e);
  }
  // Returns the function index (imports come first, so add imports first).
  u32 func(u32 type_index, Bytes body, Bytes locals = {0}) {
    funcs_.push_back(Func{type_index, std::move(locals), std::move(body)});
    return num_imported_funcs_ + static_cast<u32>(funcs_.size() - 1);
  }
  void memory(u32 min) { memories_.push_back(cat({{0x00}, uleb(min)})); }
  void memory(u32 min, u32 max) { memories_.push_back(cat({{0x01}, uleb(min), uleb(max)})); }
  void table(u32 min) { tables_.push_back(cat({{kFuncref, 0x00}, uleb(min)})); }
  // An exception tag whose parameters are those of function type `type_index`.
  u32 tag(u32 type_index) {
    tags_.push_back(cat({{0x00}, uleb(type_index)}));
    return static_cast<u32>(tags_.size() - 1);
  }
  // A global: `init` is its initialiser without the final end, e.g. i32_const(7).
  u32 global(u8 type, bool mutable_, Bytes init) {
    globals_.push_back(cat({{type, static_cast<u8>(mutable_ ? 1 : 0)}, init, {kEnd}}));
    return static_cast<u32>(globals_.size() - 1);
  }
  void export_func(const std::string& name, u32 index) { export_(name, 0, index); }
  void export_memory(const std::string& name, u32 index) { export_(name, 2, index); }
  void export_table(const std::string& name, u32 index) { export_(name, 1, index); }
  void start(u32 func_index) { start_ = uleb(func_index); }
  // An active element segment for table 0 at a constant offset.
  void elem(u32 offset, std::vector<u32> funcs) {
    Bytes e = cat({{0x00}, i32_const(static_cast<pendulum::i32>(offset)), {kEnd}});
    leb(e, funcs.size());
    for (u32 f : funcs) leb(e, f);
    elems_.push_back(e);
  }
  // An active data segment for memory 0 at a constant offset.
  void data(u32 offset, Bytes bytes) {
    Bytes d = cat({{0x00}, i32_const(static_cast<pendulum::i32>(offset)), {kEnd}});
    leb(d, bytes.size());
    d.insert(d.end(), bytes.begin(), bytes.end());
    datas_.push_back(d);
  }

  Bytes build() const {
    Bytes out{0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00};
    section(out, 1, types_);
    section(out, 2, imports_);
    if (!funcs_.empty()) {
      std::vector<Bytes> decls;
      for (const Func& f : funcs_) decls.push_back(uleb(f.type));
      section(out, 3, decls);
    }
    section(out, 4, tables_);
    section(out, 5, memories_);
    section(out, 13, tags_);
    section(out, 6, globals_);
    section(out, 7, exports_);
    if (!start_.empty()) raw_section(out, 8, start_);
    section(out, 9, elems_);
    if (!funcs_.empty()) {
      std::vector<Bytes> bodies;
      for (const Func& f : funcs_) {
        Bytes b = cat({f.locals, f.body, {kEnd}});
        bodies.push_back(cat({uleb(b.size()), b}));
      }
      section(out, 10, bodies);
    }
    section(out, 11, datas_);
    return out;
  }

 private:
  static void name_to(Bytes& out, const std::string& s) {
    leb(out, s.size());
    out.insert(out.end(), s.begin(), s.end());
  }
  void export_(const std::string& name, u8 kind, u32 index) {
    Bytes e;
    name_to(e, name);
    e.push_back(kind);
    leb(e, index);
    exports_.push_back(e);
  }
  static void raw_section(Bytes& out, u8 id, const Bytes& payload) {
    out.push_back(id);
    leb(out, payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
  }
  static void section(Bytes& out, u8 id, const std::vector<Bytes>& entries) {
    if (entries.empty()) return;
    Bytes payload = uleb(entries.size());
    for (const Bytes& e : entries) payload.insert(payload.end(), e.begin(), e.end());
    raw_section(out, id, payload);
  }

  std::vector<Bytes> types_, imports_, tables_, memories_, tags_, globals_, exports_, elems_, datas_;
  std::vector<Func> funcs_;
  Bytes start_;
  u32 num_imported_funcs_ = 0;
};

}  // namespace wb
