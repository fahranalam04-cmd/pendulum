// The fast engine's handlers, written once and included three times by
// fast_run.cpp: as the cases of a switch, as the labels of a computed goto,
// and as functions chained by tail calls.
//
// The includer defines:
//   FOP(Name)    introduces the handler of one internal opcode
//   DISPATCH()   goes to the handler of the instruction at `ip`
//   LEAVE()      leaves the engine (cx->result has been set)
// and provides the variables every handler sees:
//   const FInstr* ip   the current instruction
//   u64* fp            the frame: fp[n] is frame slot n
//   FastCtx* cx        everything else
//   i64 left           steps that may still be taken before the engine must
//                      stop and let the driver look at the step limit
//
// A handler must check everything that can trap before it changes any state.

#define NEXT(k)     \
  {                 \
    ip += (k);      \
    DISPATCH();     \
  }
// A taken branch may be a loop: the one place straight-line code checks the
// step budget.
#define TAKEN()                          \
  {                                      \
    if (left <= 0) [[unlikely]] {        \
      cx->left = left;                   \
      fast_stop_at_head(cx, ip, fp);     \
      LEAVE();                           \
    }                                    \
    DISPATCH();                          \
  }
#define TRAP(kind)                       \
  {                                      \
    cx->left = left;                     \
    fast_trap(cx, ip, fp, (kind));       \
    LEAVE();                             \
  }
// After a helper that may have changed the frame: it returns the next
// instruction, or null if the engine must stop.
#define RESUME()                         \
  {                                      \
    if (ip == nullptr) LEAVE();          \
    fp = cx->fp;                         \
    left = cx->left;                     \
    DISPATCH();                          \
  }

FOP(Charge) {
  left -= ip->imm();
  NEXT(1);
}
FOP(Copy) {
  fp[ip->a] = fp[ip->b];
  NEXT(1);
}
FOP(Const) {
  fp[ip->a] = ip->imm();
  NEXT(1);
}
FOP(Const64) {
  fp[ip->a] = ip[1].op;
  NEXT(2);
}
FOP(GlobalGet) {
  fp[ip->a] = cx->globals[ip->imm()]->lo;
  NEXT(1);
}
FOP(GlobalSet) {
  cx->globals[ip->imm()]->lo = fp[ip->a];
  NEXT(1);
}
FOP(Select) {
  fp[ip->a] = static_cast<u32>(fp[ip->d]) != 0 ? fp[ip->b] : fp[ip->c];
  NEXT(1);
}

FOP(Br) {
  left -= ip->a;
  ip += static_cast<i32>(ip->imm());
  TAKEN();
}
FOP(BrIf) {
  left -= ip->b;
  if (static_cast<u32>(fp[ip->a]) != 0) {
    ip += static_cast<i32>(ip->imm());
    TAKEN();
  }
  NEXT(1);
}
FOP(BrUnless) {
  left -= ip->b;
  if (static_cast<u32>(fp[ip->a]) == 0) {
    ip += static_cast<i32>(ip->imm());
    TAKEN();
  }
  NEXT(1);
}
FOP(BrTable) {
  left -= ip->b;
  const u32 index = static_cast<u32>(fp[ip->a]);
  const u32 count = ip->imm();  // labels plus the default, which is last
  const u32 chosen = index < count - 1 ? index : count - 1;
  ip += static_cast<i32>(ip[1 + chosen].imm());
  TAKEN();
}

FOP(Call) {
  cx->left = left;
  ip = fast_call(cx, ip, fp, cx->inst->funcs[ip->imm()], ip->a, false);
  RESUME();
}
FOP(TailCall) {
  cx->left = left;
  ip = fast_call(cx, ip, fp, cx->inst->funcs[ip->imm()], ip->a, true);
  RESUME();
}
FOP(CallIndirect) {
  cx->left = left;
  ip = fast_call_indirect(cx, ip, fp);
  RESUME();
}
FOP(Ret) {
  cx->left = left;
  ip = fast_return(cx, ip, fp);
  RESUME();
}
FOP(Fallback) {
  cx->left = left;
  ip = fast_fallback(cx, ip, fp);
  RESUME();
}
FOP(Unreachable) {
  TRAP(Trap::Unreachable);
}
// Stands in for the first instruction of a segment that contains a
// breakpoint: stop here, at the segment head, and let the caller look.
FOP(Break) {
  cx->left = left;
  fast_break(cx, ip, fp);
  LEAVE();
}

// fp[a] = fp[b] op fp[c], and fp[a] = fp[b] op immediate.
#define X(Name, T, R, expr, has_imm)                                  \
  FOP(Name) {                                                         \
    const T a = from_slot<T>(fp[ip->b]);                              \
    const T b = from_slot<T>(fp[ip->c]);                              \
    fp[ip->a] = to_slot<R>(static_cast<R>(expr));                     \
    NEXT(1);                                                          \
  }                                                                   \
  FOP(Name##Imm) {                                                    \
    const T a = from_slot<T>(fp[ip->b]);                              \
    const T b = static_cast<T>(static_cast<i32>(ip->imm()));          \
    fp[ip->a] = to_slot<R>(static_cast<R>(expr));                     \
    NEXT(1);                                                          \
  }
PEN_FAST_BINOPS(X)
#undef X

#define X(Name, T, R, expr)                                           \
  FOP(Name) {                                                         \
    const T a = from_slot<T>(fp[ip->b]);                              \
    fp[ip->a] = to_slot<R>(static_cast<R>(expr));                     \
    NEXT(1);                                                          \
  }
PEN_FAST_UNOPS(X)
#undef X

#define X(Name, U, fn)                                                \
  FOP(Name) {                                                         \
    const U a = from_slot<U>(fp[ip->b]);                              \
    const U b = from_slot<U>(fp[ip->c]);                              \
    U r;                                                              \
    const Trap tr = fn(a, b, r);                                      \
    if (tr != Trap::None) [[unlikely]] TRAP(tr);                      \
    fp[ip->a] = to_slot<U>(r);                                        \
    NEXT(1);                                                          \
  }
PEN_FAST_DIVS(X)
#undef X

#define X(Name, F, I)                                                 \
  FOP(Name) {                                                         \
    I r;                                                              \
    const Trap tr = num::trunc<I, F>(from_slot<F>(fp[ip->b]), r);     \
    if (tr != Trap::None) [[unlikely]] TRAP(tr);                      \
    fp[ip->a] = to_slot<I>(r);                                        \
    NEXT(1);                                                          \
  }
PEN_FAST_TRUNCS(X)
#undef X

// Memory 0 with 32-bit addresses: the address is a zero-extended i32 and the
// offset fits 32 bits, so the sum cannot overflow 64 bits.
#define X(Name, MT, R)                                                        \
  FOP(Name) {                                                                 \
    const u64 ea = static_cast<u64>(static_cast<u32>(fp[ip->b])) + ip->imm(); \
    if (ea + sizeof(MT) > cx->mem_size) [[unlikely]] TRAP(Trap::MemoryOutOfBounds); \
    MT v;                                                                     \
    std::memcpy(&v, cx->mem_base + ea, sizeof(MT));                           \
    fp[ip->a] = to_slot<R>(static_cast<R>(v));                                \
    NEXT(1);                                                                  \
  }
PEN_FAST_LOADS(X)
#undef X

#define X(Name, MT)                                                           \
  FOP(Name) {                                                                 \
    const u64 ea = static_cast<u64>(static_cast<u32>(fp[ip->a])) + ip->imm(); \
    if (ea + sizeof(MT) > cx->mem_size) [[unlikely]] TRAP(Trap::MemoryOutOfBounds); \
    const MT v = static_cast<MT>(fp[ip->b]);                                  \
    std::memcpy(cx->mem->write_ptr(ea, sizeof(MT)), &v, sizeof(MT));          \
    NEXT(1);                                                                  \
  }
PEN_FAST_STORES(X)
#undef X

// if (fp[a] cmp fp[b]) branch, and if (fp[a] cmp immediate) branch.
#define X(Name, T, expr, Neg)                                         \
  FOP(Br##Name) {                                                     \
    left -= ip->c;                                                    \
    const T a = from_slot<T>(fp[ip->a]);                              \
    const T b = from_slot<T>(fp[ip->b]);                              \
    if (expr) {                                                       \
      ip += static_cast<i16>(ip->d);                                  \
      TAKEN();                                                        \
    }                                                                 \
    NEXT(1);                                                          \
  }                                                                   \
  FOP(BrImm##Name) {                                                  \
    left -= ip->c;                                                    \
    const T a = from_slot<T>(fp[ip->a]);                              \
    const T b = static_cast<T>(static_cast<i16>(ip->b));              \
    if (expr) {                                                       \
      ip += static_cast<i16>(ip->d);                                  \
      TAKEN();                                                        \
    }                                                                 \
    NEXT(1);                                                          \
  }
PEN_FAST_CMP_BRANCHES(X)
#undef X

#undef NEXT
#undef TAKEN
#undef TRAP
#undef RESUME
