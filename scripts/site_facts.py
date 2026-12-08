#!/usr/bin/env python3
"""Write the page's headline facts (web/app/facts.json) from the report files.

  python scripts/site_facts.py           write web/app/facts.json
  python scripts/site_facts.py --check   exit 1 if the committed file is not
                                         what the reports say now

Every number on the page's "Verified" section comes from here, read from a
key the README's footnotes also cite; nothing is typed by hand. The browser
build's speed is not in any report (it has not been measured), so the page
states that as a limit instead of a number.
"""
import argparse
import hashlib
import json
import pathlib
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
OUT = REPO / "web" / "app" / "facts.json"


def load(name: str) -> dict:
    return json.loads((REPO / "reports" / name).read_text(encoding="utf-8"))


def n(v: float) -> str:
    return f"{v:,}"


def build() -> dict:
    used = []

    def report(name: str) -> dict:
        used.append(name)
        return load(name)

    facts = []
    conf = report("conformance.json")
    tiers = conf["engines"]["fast"]["tiers"]
    tot = {k: sum(t["totals"][k] for t in tiers.values()) for k in ("passed", "failed", "skipped", "total")}
    facts.append({
        "value": f"{n(tot['passed'])}", "unit": f"/ {n(tot['total'])}",
        "what": f"official spec-suite commands pass on the fast engine (WebAssembly 2.0 and 3.0 rules): "
                f"{n(tot['failed'])} fail, {n(tot['skipped'])} skipped by a committed list.",
        "source": 'reports/conformance.json engines.fast.tiers.*.totals', "tone": "zero" if tot["failed"] == 0 else "caveat",
    })

    rp = report("real_programs.fast.json")["summary"]
    facts.append({
        "value": f"{rp['identical_to_wasmtime']}", "unit": f"/ {rp['invocations']}",
        "what": "runs of real programs (CPython, SQLite, QuickJS, Lua, wabt) byte for byte identical to wasmtime 51.0.0 on the fast engine.",
        "source": "reports/real_programs.fast.json summary.identical_to_wasmtime", "tone": "",
    })

    tt = report("timetravel.json")
    det = tt["determinism"]["summary"]
    facts.append({
        "value": f"{det['replayed_identically']}", "unit": f"/ {det['recorded_runs']}",
        "what": "recordings of real programs replay to identical states at every sampled step.",
        "source": "reports/timetravel.json determinism.summary", "tone": "zero" if det["replayed_identically"] == det["recorded_runs"] else "caveat",
    })
    prop = tt["property"]
    facts.append({
        "value": n(prop["mismatches"]), "unit": f"in {n(prop['trials'])}",
        "what": "trials where going back k steps did not equal running forward to the same step (generated programs).",
        "source": "reports/timetravel.json property.trials, .mismatches", "tone": "zero" if prop["mismatches"] == 0 else "caveat",
    })

    fuzz = report("fuzz.json")["runs"]
    camps = {k: v for k, v in fuzz.items() if k.startswith("campaign-")}
    modules = sum(v["modules_executed_on_both_engines"] for v in camps.values())
    divs = sum(len(v["divergences"]) for v in camps.values())
    facts.append({
        "value": n(divs), "unit": f"in {n(modules)}",
        "what": f"divergences from wasmtime across {len(camps)} differential fuzzing campaigns of generated modules.",
        "source": 'reports/fuzz.json runs["campaign-*"]', "tone": "zero" if divs == 0 else "caveat",
    })

    bench = report("benchmarks.json")["summary"]["pendulum_fast_versus"]
    w3, wi = bench["wasm3"]["geometric_mean_speedup"], bench["wasmi"]["geometric_mean_speedup"]
    facts.append({
        "value": f"{w3:.2f}×", "unit": f"wasm3 · {wi:.2f}× wasmi",
        "what": "native speed of the fast engine against two other interpreters (geometric means; below 1 is slower). "
                "Pendulum is slower than both. The browser build's speed has not been measured.",
        "source": 'reports/benchmarks.json summary.pendulum_fast_versus', "tone": "caveat",
    })

    web = report("web.json")["checks"]["demo.wasm"]
    facts.append({
        "value": f"{web['checks'] - web['failed']}", "unit": f"/ {web['checks']}",
        "what": "checks of this browser build under Node against the native tool: state hashes reached backwards, the debugger's answers, a recording replayed natively.",
        "source": 'reports/web.json checks["demo.wasm"]', "tone": "zero" if web["failed"] == 0 else "caveat",
    })

    e2e_path = REPO / "reports" / "web-e2e.json"
    if e2e_path.exists():
        e2e = report("web-e2e.json")
        s = e2e["summary"]
        ok = s["checks"] - s["failed"]
        facts.append({
            "value": n(ok), "unit": f"/ {n(s['checks'])}",
            "what": f"checks of this page in headless Chromium against the native tool, over {s['guests']} programs: "
                    f"{n(s['hashes_compared'])} state-hash comparisons (forward, after moves in shuffled order, natively), "
                    "recordings exported by the page and replayed natively, who-wrote-this confirmed by a watchpoint, share links reopened.",
            "source": "reports/web-e2e.json summary", "tone": "zero" if s["failed"] == 0 else "caveat",
        })

    digest = hashlib.sha256()
    for name in sorted(set(used)):
        digest.update(name.encode() + b"\0" + (REPO / "reports" / name).read_bytes())
    return {"meta": {"generated_by": "scripts/site_facts.py", "reports": sorted(set(used)),
                     "reports_sha256": digest.hexdigest()}, "facts": facts}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    text = json.dumps(build(), indent=1, ensure_ascii=False) + "\n"
    if a.check:
        have = OUT.read_text(encoding="utf-8") if OUT.exists() else ""
        if have != text:
            print("web/app/facts.json is out of date with reports/: run python scripts/site_facts.py", file=sys.stderr)
            sys.exit(1)
        print("web/app/facts.json matches the reports")
        return
    OUT.write_bytes(text.encode("utf-8"))
    print(f"wrote {OUT.relative_to(REPO).as_posix()}: {len(build()['facts'])} facts")


if __name__ == "__main__":
    main()
