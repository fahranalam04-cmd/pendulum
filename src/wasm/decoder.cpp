// Binary decoder: bytes -> Module. Everything the specification calls
// "malformed" is detected here or, for function bodies, by decode_instr when
// the validator walks them.
#include <algorithm>

#include "base/reader.h"
#include "base/utf8.h"
#include "wasm/instr_decoder.h"
#include "wasm/module.h"

namespace pendulum {

namespace {

bool valtype_from_code(u8 code, const Features& f, ValType& out) {
  switch (code) {
    case 0x7F: out = ValType::i32(); return true;
    case 0x7E: out = ValType::i64(); return true;
    case 0x7D: out = ValType::f32(); return true;
    case 0x7C: out = ValType::f64(); return true;
    case 0x7B: out = ValType::v128(); return true;
    case 0x70: out = ValType::funcref(); return true;
    case 0x6F: out = ValType::externref(); return true;
    case 0x69:
      if (!f.exceptions) return false;
      out = ValType::exnref();
      return true;
    default: return false;
  }
}

[[noreturn]] void unsupported(const Reader& r, const char* what) {
  throw ModuleError(ErrorKind::Unsupported, what, r.offset());
}

// Called with a byte that is not a value type this build knows, before it is
// reported as malformed: at the 3.0 level it may be a type from a proposal
// that is not implemented.
void check_unsupported_type(const Reader& r, const Features& f, u8 code) {
  if (!f.report_unsupported) return;
  switch (code) {
    case 0x63:  // (ref null ht)
    case 0x64:  // (ref ht)
      unsupported(r, "typed function references are not implemented");
    case 0x6E:  // anyref
    case 0x6D:  // eqref
    case 0x6C:  // i31ref
    case 0x6B:  // structref
    case 0x6A:  // arrayref
    case 0x71:  // nullref
    case 0x72:  // nullexternref
    case 0x73:  // nullfuncref
    case 0x74:  // nullexnref
      unsupported(r, "GC reference types are not implemented");
    default: break;
  }
}

// A vector length. Every vector element in the binary format occupies at
// least one byte, so a count larger than the bytes that remain is malformed;
// checking it here means no count is ever trusted for an allocation.
u32 read_count(Reader& r) {
  const u32 n = r.leb_u32();
  if (n > r.remaining()) r.fail("unexpected end");
  return n;
}

std::string read_name(Reader& r) {
  const u32 n = read_count(r);
  const Bytes b = r.bytes(n);
  if (!is_valid_utf8(b)) r.fail("malformed UTF-8 encoding");
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

u32 read_memory_index(Reader& r, const Features& f) {
  if (f.multi_memory) return r.leb_u32();
  if (r.byte() != 0x00) r.fail("zero byte expected");
  return 0;
}

void read_memarg(Reader& r, const Features& f, DecodedInstr& d) {
  u32 flags = r.leb_u32();
  d.index = 0;
  if (f.multi_memory && (flags & 0x40)) {
    flags &= ~0x40u;
    d.index = r.leb_u32();
  }
  d.align = flags;
  d.value = f.memory64 ? r.leb_u64() : r.leb_u32();
}

BlockType read_blocktype(Reader& r, const Features& f) {
  BlockType bt;
  const u8 b = r.peek();
  ValType t;
  if (b == 0x40) {
    r.byte();
  } else if (valtype_from_code(b, f, t)) {
    r.byte();
    bt.kind = BlockType::Kind::Value;
    bt.value = t;
  } else {
    check_unsupported_type(r, f, b);
    const i64 v = r.leb_s33();
    if (v < 0) r.fail("malformed block type");
    bt.kind = BlockType::Kind::TypeIndex;
    bt.type_index = static_cast<u32>(v);
  }
  return bt;
}

Limits read_limits(Reader& r, const Features& f) {
  Limits l;
  const u8 flags = r.byte();
  const u8 allowed = f.memory64 ? 0x05 : 0x01;
  if (flags & ~allowed) r.fail("malformed limits flags");
  l.has_max = (flags & 0x01) != 0;
  l.is64 = (flags & 0x04) != 0;
  // With memory64 the grammar gives every limit 64 bits; whether a 32-bit
  // memory or table may be that large is a validation question.
  const bool wide = l.is64 || f.memory64;
  l.min = wide ? r.leb_u64() : r.leb_u32();
  if (l.has_max) l.max = wide ? r.leb_u64() : r.leb_u32();
  return l;
}

TableType read_tabletype(Reader& r, const Features& f) {
  TableType t;
  t.elem = read_reftype(r, f);
  t.limits = read_limits(r, f);
  return t;
}

GlobalType read_globaltype(Reader& r, const Features& f) {
  GlobalType g;
  g.type = read_valtype(r, f);
  const u8 m = r.byte();
  if (m > 1) r.fail("malformed mutability");
  g.mut = m == 1;
  return g;
}

// Reads a constant expression up to and including its `end`. Only the
// instruction *set* is restricted here; types are checked by the validator.
ConstExpr read_const_expr(Reader& r, const Features& f) {
  ConstExpr e;
  e.offset = r.offset();
  DecodedInstr d;
  for (;;) {
    decode_instr(r, f, d);
    if (d.op == Op::End) break;
    Instr ins;
    ins.op = static_cast<u16>(d.op);
    switch (d.op) {
      case Op::I32Const:
      case Op::I64Const:
      case Op::F32Const:
      case Op::F64Const:
        ins.b = d.value;
        break;
      case Op::V128Const:
        ins.a = static_cast<u32>(e.v128s.size());
        e.v128s.push_back(d.v128);
        break;
      case Op::RefNull:
        ins.a = d.index;  // heap type
        break;
      case Op::RefFunc:
      case Op::GlobalGet:
        ins.a = d.index;
        break;
      case Op::I32Add:
      case Op::I32Sub:
      case Op::I32Mul:
      case Op::I64Add:
      case Op::I64Sub:
      case Op::I64Mul:
        if (f.extended_const) break;
        [[fallthrough]];
      default:
        throw ModuleError(ErrorKind::Invalid, "constant expression required", d.offset);
    }
    e.instrs.push_back(ins);
  }
  return e;
}

ConstExpr ref_func_expr(u32 func_index, std::size_t offset) {
  ConstExpr e;
  e.offset = offset;
  Instr ins;
  ins.op = static_cast<u16>(Op::RefFunc);
  ins.a = func_index;
  e.instrs.push_back(ins);
  return e;
}

// The name section is advisory: any error in it is ignored.
void read_name_section(Reader r, Module& m) {
  try {
    while (!r.at_end()) {
      const u8 id = r.byte();
      const u32 size = r.leb_u32();
      Reader s = r.sub(size);
      if (id == 0) {
        m.name = read_name(s);
      } else if (id == 1) {
        const u32 n = read_count(s);
        for (u32 i = 0; i < n; ++i) {
          const u32 index = s.leb_u32();
          m.func_names[index] = read_name(s);
        }
      }
    }
  } catch (const ModuleError&) {
    // keep whatever was read before the error
  }
}

// Position of each section id in the required order (custom sections may
// appear anywhere). Tag (13) sits between memory and global; data count (12)
// between element and code.
int section_rank(u8 id, const Features& f) {
  switch (id) {
    case 1: return 1;    // type
    case 2: return 2;    // import
    case 3: return 3;    // function
    case 4: return 4;    // table
    case 5: return 5;    // memory
    case 13: return f.exceptions ? 6 : -1;  // tag
    case 6: return 7;    // global
    case 7: return 8;    // export
    case 8: return 9;    // start
    case 9: return 10;   // element
    case 12: return 11;  // data count
    case 10: return 12;  // code
    case 11: return 13;  // data
    default: return -1;
  }
}

class ModuleDecoder {
 public:
  ModuleDecoder(Bytes binary, Features features) : m_(std::make_shared<Module>()), f_(features) {
    m_->bytes.assign(binary.begin(), binary.end());
    m_->features = features;
  }

  std::shared_ptr<Module> run() {
    Reader r(Bytes(m_->bytes.data(), m_->bytes.size()));
    if (r.remaining() < 4 || std::memcmp(r.bytes(4).data(), "\0asm", 4) != 0)
      throw ModuleError(ErrorKind::Malformed, "magic header not detected", 0);
    if (r.remaining() < 4) r.fail("unexpected end");
    if (r.fixed_u32() != 1) throw ModuleError(ErrorKind::Malformed, "unknown binary version", 4);

    int last_rank = 0;
    bool have_code = false;
    while (!r.at_end()) {
      const u8 id = r.byte();
      const u32 size = r.leb_u32();
      if (size > r.remaining()) r.fail("unexpected end");
      Reader s = r.sub(size);
      if (id == 0) {
        const std::string name = read_name(s);
        if (name == "name") read_name_section(s, *m_);
        continue;  // the rest of a custom section is opaque
      }
      const int rank = section_rank(id, f_);
      if (rank < 0) s.fail("malformed section id");
      if (rank <= last_rank) s.fail("unexpected content after last section");
      last_rank = rank;
      switch (id) {
        case 1: type_section(s); break;
        case 2: import_section(s); break;
        case 3: function_section(s); break;
        case 4: table_section(s); break;
        case 5: memory_section(s); break;
        case 6: global_section(s); break;
        case 7: export_section(s); break;
        case 8: m_->start = s.leb_u32(); break;
        case 9: element_section(s); break;
        case 10: code_section(s); have_code = true; break;
        case 11: data_section(s); break;
        case 12: m_->data_count = s.leb_u32(); break;
        case 13: tag_section(s); break;
      }
      if (!s.at_end()) s.fail("section size mismatch");
    }
    (void)have_code;
    if (m_->funcs.size() - m_->num_imported_funcs != m_->bodies.size())
      r.fail("function and code section have inconsistent lengths");
    if (m_->data_count && *m_->data_count != m_->datas.size())
      r.fail("data count and data section have inconsistent lengths");
    return m_;
  }

 private:
  void type_section(Reader& s) {
    const u32 n = read_count(s);
    m_->types.reserve(n);
    for (u32 i = 0; i < n; ++i) {
      const u8 form = s.byte();
      if (f_.report_unsupported && (form == 0x4E || form == 0x4F || form == 0x50 || form == 0x5E || form == 0x5F))
        unsupported(s, "GC type definitions (rec, sub, struct, array) are not implemented");
      if (form != 0x60) s.fail("malformed type");
      FuncType t;
      const u32 np = read_count(s);
      t.params.reserve(np);
      for (u32 k = 0; k < np; ++k) t.params.push_back(read_valtype(s, f_));
      const u32 nr = read_count(s);
      t.results.reserve(nr);
      for (u32 k = 0; k < nr; ++k) t.results.push_back(read_valtype(s, f_));
      m_->types.push_back(std::move(t));
    }
  }

  void import_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) {
      Import imp;
      imp.module = read_name(s);
      imp.name = read_name(s);
      const u8 kind = s.byte();
      switch (kind) {
        case 0x00:
          imp.kind = ExternKind::Func;
          imp.index = static_cast<u32>(m_->funcs.size());
          m_->funcs.push_back(s.leb_u32());
          ++m_->num_imported_funcs;
          break;
        case 0x01:
          imp.kind = ExternKind::Table;
          imp.index = static_cast<u32>(m_->tables.size());
          m_->tables.push_back(read_tabletype(s, f_));
          ++m_->num_imported_tables;
          break;
        case 0x02:
          imp.kind = ExternKind::Memory;
          imp.index = static_cast<u32>(m_->memories.size());
          m_->memories.push_back(MemType{read_limits(s, f_)});
          ++m_->num_imported_memories;
          break;
        case 0x03:
          imp.kind = ExternKind::Global;
          imp.index = static_cast<u32>(m_->globals.size());
          m_->globals.push_back(read_globaltype(s, f_));
          ++m_->num_imported_globals;
          break;
        case 0x04:
          if (!f_.exceptions) s.fail("malformed import kind");
          if (s.byte() != 0x00) s.fail("malformed tag attribute");
          imp.kind = ExternKind::Tag;
          imp.index = static_cast<u32>(m_->tags.size());
          m_->tags.push_back(s.leb_u32());
          ++m_->num_imported_tags;
          break;
        default: s.fail("malformed import kind");
      }
      m_->imports.push_back(std::move(imp));
    }
  }

  void function_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) m_->funcs.push_back(s.leb_u32());
  }

  void table_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) {
      // 0x40 0x00 introduces a table with an explicit initialiser expression.
      if (f_.table_initializers && s.peek() == 0x40) {
        s.byte();
        if (s.byte() != 0x00) s.fail("malformed table");
        m_->tables.push_back(read_tabletype(s, f_));
        m_->table_inits.push_back(read_const_expr(s, f_));
      } else {
        m_->tables.push_back(read_tabletype(s, f_));
        m_->table_inits.emplace_back();
      }
    }
  }

  void memory_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) m_->memories.push_back(MemType{read_limits(s, f_)});
  }

  void tag_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) {
      if (s.byte() != 0x00) s.fail("malformed tag attribute");
      m_->tags.push_back(s.leb_u32());
    }
  }

  void global_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) {
      m_->globals.push_back(read_globaltype(s, f_));
      m_->global_inits.push_back(read_const_expr(s, f_));
    }
  }

  void export_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) {
      Export e;
      e.name = read_name(s);
      const u8 kind = s.byte();
      if (kind > (f_.exceptions ? 4 : 3)) s.fail("malformed export kind");
      e.kind = static_cast<ExternKind>(kind);
      e.index = s.leb_u32();
      m_->exports.push_back(std::move(e));
    }
  }

  void element_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) {
      ElemSegment seg;
      const u32 flags = s.leb_u32();
      if (flags > 7) s.fail("malformed elements segment kind");
      const bool passive_or_declarative = flags & 1;
      const bool explicit_index = flags & 2;  // with bit 0 set: declarative
      const bool expressions = flags & 4;
      if (passive_or_declarative) {
        seg.mode = explicit_index ? ElemSegment::Mode::Declarative : ElemSegment::Mode::Passive;
      } else {
        seg.mode = ElemSegment::Mode::Active;
        if (explicit_index) seg.table = s.leb_u32();
        seg.offset = read_const_expr(s, f_);
      }
      if (passive_or_declarative || explicit_index) {
        if (expressions) {
          seg.type = read_reftype(s, f_);
        } else if (s.byte() != 0x00) {
          s.fail("malformed element kind");
        }
      }
      const u32 count = read_count(s);
      seg.items.reserve(count);
      for (u32 k = 0; k < count; ++k) {
        if (expressions) {
          seg.items.push_back(read_const_expr(s, f_));
        } else {
          const std::size_t at = s.offset();
          seg.items.push_back(ref_func_expr(s.leb_u32(), at));
        }
      }
      m_->elems.push_back(std::move(seg));
    }
  }

  void code_section(Reader& s) {
    const u32 n = read_count(s);
    m_->bodies.reserve(n);
    for (u32 i = 0; i < n; ++i) {
      const u32 size = s.leb_u32();
      Reader b = s.sub(size);
      FuncBody body;
      const u32 groups = read_count(b);
      u64 total = 0;
      for (u32 g = 0; g < groups; ++g) {
        LocalGroup lg;
        lg.count = b.leb_u32();
        lg.type = read_valtype(b, f_);
        total += lg.count;
        if (total > 0xFFFF'FFFFull) b.fail("too many locals");
        if (lg.count != 0) body.locals.push_back(lg);
      }
      body.offset = static_cast<u32>(b.offset());
      body.size = static_cast<u32>(b.remaining());
      m_->bodies.push_back(std::move(body));
    }
  }

  void data_section(Reader& s) {
    const u32 n = read_count(s);
    for (u32 i = 0; i < n; ++i) {
      DataSegment seg;
      const u32 flags = s.leb_u32();
      if (flags > 2) s.fail("malformed data segment kind");
      if (flags == 1) {
        seg.mode = DataSegment::Mode::Passive;
      } else {
        seg.mode = DataSegment::Mode::Active;
        if (flags == 2) seg.memory = s.leb_u32();
        seg.offset = read_const_expr(s, f_);
      }
      const u32 size = read_count(s);
      seg.bytes_offset = static_cast<u32>(s.offset());
      seg.bytes_size = size;
      s.bytes(size);
      m_->datas.push_back(std::move(seg));
    }
  }

  std::shared_ptr<Module> m_;
  Features f_;
};

}  // namespace

ValType read_valtype(Reader& r, const Features& f) {
  ValType t;
  const u8 code = r.byte();
  if (!valtype_from_code(code, f, t)) {
    check_unsupported_type(r, f, code);
    r.fail("malformed value type");
  }
  return t;
}

ValType read_reftype(Reader& r, const Features& f) {
  ValType t;
  const u8 code = r.byte();
  if (!valtype_from_code(code, f, t) || !t.is_ref()) {
    check_unsupported_type(r, f, code);
    r.fail("malformed reference type");
  }
  return t;
}

void decode_instr(Reader& r, const Features& f, DecodedInstr& d) {
  d.offset = r.offset();
  const u8 first = r.byte();
  u8 prefix = 0;
  u32 code = first;
  if (first == 0xFC || first == 0xFD) {
    prefix = first;
    code = r.leb_u32();
  }
  const Op op = lookup_op(prefix, code);
  if (op == Op::Count && f.report_unsupported) {
    if (prefix == 0 && (first == 0x14 || first == 0x15 || (first >= 0xD4 && first <= 0xD6)))
      unsupported(r, "typed function reference instructions are not implemented");
    if (prefix == 0 && (first == 0xFB || first == 0xD3))
      unsupported(r, "GC instructions are not implemented");
    if (prefix == 0xFD && code >= 0x100 && code <= 0x113)
      unsupported(r, "relaxed SIMD instructions are not implemented");
  }
  if (op == Op::Count) throw ModuleError(ErrorKind::Malformed, "illegal opcode", d.offset);
  switch (op) {
    case Op::ReturnCall:
    case Op::ReturnCallIndirect:
      if (!f.tail_call) throw ModuleError(ErrorKind::Malformed, "illegal opcode", d.offset);
      break;
    case Op::Throw:
    case Op::ThrowRef:
    case Op::TryTable:
      if (!f.exceptions) throw ModuleError(ErrorKind::Malformed, "illegal opcode", d.offset);
      break;
    default: break;
  }
  d.op = op;
  d.index = 0;
  d.index2 = 0;
  d.value = 0;
  d.align = 0;
  d.lane = 0;

  switch (op_info(op).imm) {
    case ImmKind::None: break;
    case ImmKind::Block: d.block = read_blocktype(r, f); break;
    case ImmKind::TryTable: {
      d.block = read_blocktype(r, f);
      const u32 n = read_count(r);
      d.catches.clear();
      for (u32 i = 0; i < n; ++i) {
        CatchClause c;
        const u8 kind = r.byte();
        if (kind > 3) r.fail("malformed catch clause");
        c.kind = static_cast<CatchClause::Kind>(kind);
        if (kind < 2) c.tag = r.leb_u32();
        c.label = r.leb_u32();
        d.catches.push_back(c);
      }
      break;
    }
    case ImmKind::Label:
    case ImmKind::Func:
    case ImmKind::Local:
    case ImmKind::Global:
    case ImmKind::Table:
    case ImmKind::DataDrop:
    case ImmKind::ElemDrop:
    case ImmKind::Tag:
      d.index = r.leb_u32();
      break;
    case ImmKind::BrTable: {
      const u32 n = read_count(r);
      d.labels.clear();
      d.labels.reserve(n + 1);
      for (u32 i = 0; i <= n; ++i) d.labels.push_back(r.leb_u32());
      break;
    }
    case ImmKind::CallIndirect:
    case ImmKind::TableInit:
    case ImmKind::TableCopy:
      d.index = r.leb_u32();
      d.index2 = r.leb_u32();
      break;
    case ImmKind::Mem: read_memarg(r, f, d); break;
    case ImmKind::MemLane:
      read_memarg(r, f, d);
      d.lane = r.byte();
      break;
    case ImmKind::MemIdx: d.index = read_memory_index(r, f); break;
    case ImmKind::MemoryInit:
      d.index = r.leb_u32();
      d.index2 = read_memory_index(r, f);
      break;
    case ImmKind::MemoryCopy:
      d.index = read_memory_index(r, f);
      d.index2 = read_memory_index(r, f);
      break;
    case ImmKind::I32: d.value = static_cast<u32>(r.leb_s32()); break;
    case ImmKind::I64: d.value = static_cast<u64>(r.leb_s64()); break;
    case ImmKind::F32: d.value = r.fixed_u32(); break;
    case ImmKind::F64: d.value = r.fixed_u64(); break;
    case ImmKind::V128:
    case ImmKind::Shuffle:
      std::memcpy(d.v128.bytes, r.bytes(16).data(), 16);
      break;
    case ImmKind::Lane: d.lane = r.byte(); break;
    case ImmKind::RefNull: {
      ValType t;
      const u8 heap_code = r.peek();
      if (!valtype_from_code(heap_code, f, t) || !t.is_ref()) {
        check_unsupported_type(r, f, heap_code);
        // Anything else that decodes as a non-negative s33 is a type index.
        if (f.report_unsupported && r.leb_s33() >= 0)
          unsupported(r, "typed function references are not implemented");
        r.fail("malformed heap type");
      }
      r.byte();
      d.index = t.heap;
      break;
    }
    case ImmKind::SelectT: {
      const u32 n = read_count(r);
      d.types.clear();
      for (u32 i = 0; i < n; ++i) d.types.push_back(read_valtype(r, f));
      break;
    }
  }
}

std::shared_ptr<Module> decode_module(Bytes binary, Features features) {
  return ModuleDecoder(binary, features).run();
}

Result<std::shared_ptr<const Module>> load_module(Bytes binary, Features features) {
  try {
    std::shared_ptr<Module> m = decode_module(binary, features);
    validate_module(*m);
    return std::shared_ptr<const Module>(std::move(m));
  } catch (const ModuleError& e) {
    return e.error;
  }
}

std::string to_string(ValType t) {
  switch (t.kind) {
    case ValType::I32: return "i32";
    case ValType::I64: return "i64";
    case ValType::F32: return "f32";
    case ValType::F64: return "f64";
    case ValType::V128: return "v128";
    case ValType::Bot: return "<unknown>";
    case ValType::Ref:
      if (t.heap == kHeapFunc) return "funcref";
      if (t.heap == kHeapExtern) return "externref";
      if (t.heap == kHeapExn) return "exnref";
      return "ref";
  }
  return "?";
}

std::string to_string(const FuncType& t) {
  std::string s = "(";
  for (std::size_t i = 0; i < t.params.size(); ++i) s += (i ? " " : "") + to_string(t.params[i]);
  s += ") -> (";
  for (std::size_t i = 0; i < t.results.size(); ++i) s += (i ? " " : "") + to_string(t.results[i]);
  return s + ")";
}

}  // namespace pendulum
