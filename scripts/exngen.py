#!/usr/bin/env python3
"""Generator revision 6 of the differential fuzzer: modules shaped around
exception handling.

Revision 5 switched on wasm-tools smith's exception-handling support, and
the planted counters showed that its modules almost never land an exception
in a catch_all or catch_all_ref clause for a tag that carries values
(reports/fuzz_observability_rev5.json): 0 times in 1,232 modules. That is the
one situation in which the milestone 4 bug changed anything, so smith alone
cannot find that class of bug however long it runs.

This generator writes the shape directly, from a seed, as WebAssembly text
that `wasm-tools parse` assembles:

  - one to four tags, each with zero to three parameters of i32/i64/f32/f64;
  - functions (param i32) (result i32), each exported, that call only
    functions defined after them (so every call terminates) and contain
    nested try_table blocks with one to three clauses of every kind (catch,
    catch_ref, catch_all, catch_all_ref) on any tag;
  - throws of any tag at any depth, in the same function or in a callee,
    guarded by conditions on the argument so that the same function throws
    for some calls and returns for others;
  - handlers that fold the caught values into the result, write them to an
    exported global and to exported memory, and sometimes rethrow the
    caught exception with throw_ref, so that a value or reference in the
    wrong stack slot changes something the comparison sees.

It is not a general generator: no loops, no tables, no SIMD. It exists to
cover what smith leaves out, next to smith, not instead of it.

  python scripts/exngen.py SEED > module.wat
"""
from __future__ import annotations

import random
import sys

NUM = ["i32", "i64", "f32", "f64"]


class Gen:
    def __init__(self, seed: int):
        self.r = random.Random(seed ^ 0xE8C3)
        self.tags = [[self.r.choice(NUM) for _ in range(self.r.choice([0, 1, 1, 2, 2, 3]))]
                     for _ in range(self.r.randint(1, 4))]
        # At least one tag that carries values: the case the bug class needs.
        if all(not t for t in self.tags):
            self.tags[0] = [self.r.choice(NUM)]
        self.nfuncs = self.r.randint(3, 7)
        self.label = 0

    def fresh(self, stem: str) -> str:
        self.label += 1
        return f"${stem}{self.label}"

    # ---- values ----

    def const(self, t: str) -> str:
        r = self.r
        if t == "i32":
            return f"(i32.const {r.choice([0, 1, -1, 7, 0x7fffffff, -0x80000000, r.randint(-1000, 1000)])})"
        if t == "i64":
            return f"(i64.const {r.choice([0, 1, -1, 0x7fffffffffffffff, r.randint(-10**12, 10**12)])})"
        if t == "f32":
            return f"(f32.const {r.choice(['0', '-0', '1.5', '-2.25', 'inf', '1e10', str(r.randint(-500, 500))])})"
        return f"(f64.const {r.choice(['0', '-0', '0.5', '-7.75', '-inf', '1e300', str(r.randint(-500, 500))])})"

    def value(self, t: str, depth: int, f: int) -> str:
        """An expression of type t (only i32 is built from the argument)."""
        if t == "i32":
            return self.i32(depth, f)
        base = {"i64": "(i64.extend_i32_s {})", "f32": "(f32.convert_i32_s {})", "f64": "(f64.convert_i32_u {})"}[t]
        return base.format(self.i32(depth - 1, f)) if self.r.random() < 0.6 else self.const(t)

    @staticmethod
    def to_i32(t: str) -> str:
        """Instructions that turn a value of type t on the stack into an i32."""
        return {"i32": "", "i64": "i32.wrap_i64", "f32": "i32.trunc_sat_f32_s", "f64": "i32.trunc_sat_f64_s"}[t]

    # ---- expressions of type i32 ----

    def i32(self, depth: int, f: int) -> str:
        r = self.r
        choices = ["const", "arg", "arg"]
        if depth > 0:
            choices += ["bin", "bin", "try", "try", "try", "throw", "throw"]
            if f + 1 < self.nfuncs:
                choices += ["call", "call"]
        kind = r.choice(choices)
        if kind == "const":
            return self.const("i32")
        if kind == "arg":
            return r.choice(["(local.get 0)", "(i32.add (local.get 0) (i32.const 1))", "(i32.shr_u (local.get 0) (i32.const 3))"])
        if kind == "bin":
            op = r.choice(["add", "sub", "mul", "xor", "and", "or", "rotl"])
            return f"(i32.{op} {self.i32(depth - 1, f)} {self.i32(depth - 1, f)})"
        if kind == "call":
            callee = r.randint(f + 1, self.nfuncs - 1)
            return f"(call $f{callee} {self.i32(depth - 1, f)})"
        if kind == "throw":
            return self.throw(depth, f)
        return self.try_block(depth, f)

    def throw(self, depth: int, f: int) -> str:
        """Throws a tag when a condition on the argument holds, else a value."""
        tag = self.r.randrange(len(self.tags))
        args = " ".join(self.value(t, depth - 1, f) for t in self.tags[tag])
        bit = self.r.randint(0, 5)
        cond = f"(i32.and (local.get 0) (i32.const {1 << bit}))"
        if self.r.random() < 0.5:
            cond = f"(i32.eqz {cond})"
        return f"(if (result i32) {cond} (then {args} (throw $t{tag})) (else {self.i32(depth - 1, f)}))"

    def try_block(self, depth: int, f: int) -> str:
        """A try_table of type i32 with one to three clauses, each landing in
        its own handler block, every handler producing an i32."""
        r = self.r
        done = self.fresh("done")
        clauses = []
        for _ in range(r.choice([1, 1, 2, 3])):
            kind = r.choice(["catch", "catch_ref", "catch_all", "catch_all_ref", "catch_all", "catch_all_ref"])
            tag = r.randrange(len(self.tags)) if kind in ("catch", "catch_ref") else None
            carried = list(self.tags[tag]) if tag is not None else []
            if kind.endswith("_ref"):
                carried.append("exnref")
            clauses.append((kind, tag, carried, self.fresh("h")))
        # Nest the handler blocks: the first clause's block is innermost.
        text = f"(block {done} (result i32)\n"
        for kind, tag, carried, label in reversed(clauses):
            text += f"(block {label} (result {' '.join(carried)})\n" if carried else f"(block {label}\n"
        clause_text = " ".join(f"({kind} $t{tag} {label})" if tag is not None else f"({kind} {label})"
                               for kind, tag, carried, label in clauses)
        text += f"(try_table (result i32) {clause_text} {self.i32(depth - 1, f)})\n(br {done})\n)\n"
        for i, (kind, tag, carried, label) in enumerate(clauses):
            text += self.handler(carried, depth, f)
            text += f"(br {done})\n" if i + 1 < len(clauses) else ""
            text += ")\n"
        return text

    def handler(self, carried: list[str], depth: int, f: int) -> str:
        """Consumes the clause's values (top of the stack last in `carried`)
        and leaves one i32: their sum after conversion, recorded in the
        global and in memory, or a rethrow of the caught exception."""
        out = []
        has_ref = carried and carried[-1] == "exnref"
        values = carried[:-1] if has_ref else carried
        if has_ref:
            out.append("(local.set $e)")
        if values:
            out.append(self.to_i32(values[-1]))
            for t in reversed(values[:-1]):
                out.append("(local.set $s)")
                out.append(self.to_i32(t))
                out.append("(local.get $s) (i32.add)")
        else:
            out.append(self.const("i32"))
        out.append("(local.set $s)")
        out.append("(global.set $acc (i64.add (i64.mul (global.get $acc) (i64.const 31)) (i64.extend_i32_u (local.get $s))))")
        out.append("(i32.store (i32.and (i32.mul (local.get $s) (i32.const 4)) (i32.const 0xfffc)) (local.get $s))")
        if has_ref and self.r.random() < 0.8:
            bit = self.r.randint(0, 5)
            out.append(f"(if (i32.and (local.get 0) (i32.const {1 << bit})) (then (throw_ref (local.get $e))))")
        out.append(f"(i32.add (local.get $s) {self.const('i32')})" if self.r.random() < 0.5 else "(local.get $s)")
        return " ".join(x for x in out if x) + "\n"

    def module(self) -> str:
        parts = ["(module"]
        for i, params in enumerate(self.tags):
            parts.append(f"  (tag $t{i} (export \"t{i}\") (param {' '.join(params)}))" if params
                         else f"  (tag $t{i} (export \"t{i}\"))")
        parts.append('  (memory (export "mem") 1 1)')
        parts.append('  (global $acc (export "acc") (mut i64) (i64.const 0))')
        for f in range(self.nfuncs):
            body = self.i32(self.r.randint(3, 6), f)
            parts.append(f'  (func $f{f} (export "f{f}") (param i32) (result i32) (local $s i32) (local $e exnref)\n'
                         f"    {body})")
        parts.append(")")
        return "\n".join(parts) + "\n"


def module_text(seed: int) -> str:
    return Gen(seed).module()


if __name__ == "__main__":
    sys.stdout.write(module_text(int(sys.argv[1])))
