#!/usr/bin/env python3
"""`pendulum run --fuel N` stops at step N with or without a session.

It used to be ignored with --record, --replay and --hashes (a session ran to
the end of the program, or of its recording, and then live), which the
browser page had to work around. Each of the runs below stops at the same
step in the same state, reports it the same way (exit code 134, a fuel
trap on standard error, "stopped_by_fuel" in --stats), and a replay
stopped by fuel never goes past its recording into live host calls.

  python tests/cli/fuel.py <pendulum executable> <program.wasm>
"""
import json
import pathlib
import subprocess
import sys
import tempfile

failures = 0


def check(what: str, ok: bool, detail: str = "") -> None:
    global failures
    if not ok:
        failures += 1
        print(f"FAIL {what}" + (f": {detail}" if detail else ""))


def run(exe: str, args: list, tmp: pathlib.Path, name: str) -> dict:
    stats = tmp / f"{name}.json"
    r = subprocess.run([exe, "run", "--stats", str(stats), *args], capture_output=True, text=True,
                       stdin=subprocess.DEVNULL)
    s = json.loads(stats.read_text()) if stats.exists() else {}
    return {"exit": r.returncode, "stderr": r.stderr, "stdout": r.stdout, "steps": s.get("steps"),
            "hash": s.get("state_hash"), "fuel": s.get("stopped_by_fuel")}


def main() -> int:
    exe, wasm = sys.argv[1], sys.argv[2]
    with tempfile.TemporaryDirectory() as d:
        tmp = pathlib.Path(d)
        full = run(exe, ["--deterministic", "--record", str(tmp / "full.plog"), wasm], tmp, "full")
        check("an unlimited recording runs to the end", full["exit"] == 0 and full["fuel"] is False, str(full))
        end = full["steps"] or 0
        n = end // 2
        check("the program is long enough to stop half way", n > 100, str(end))

        plain = run(exe, ["--deterministic", "--fuel", str(n), wasm], tmp, "plain")
        rec = run(exe, ["--deterministic", "--record", str(tmp / "part.plog"), "--fuel", str(n), wasm], tmp, "rec")
        rep = run(exe, ["--replay", str(tmp / "full.plog"), "--fuel", str(n), wasm], tmp, "rep")
        hashes_file = tmp / "hashes.txt"
        hsh = run(exe, ["--deterministic", "--hashes", str(hashes_file), "--hash-every", str(n // 3), "--fuel", str(n),
                        wasm], tmp, "hashes")
        for name, r in (("plain", plain), ("--record", rec), ("--replay", rep), ("--hashes", hsh)):
            check(f"{name} --fuel {n}: stops at step {n}", r["steps"] == n, str(r))
            check(f"{name} --fuel {n}: exit code 134", r["exit"] == 134, str(r["exit"]))
            check(f"{name} --fuel {n}: says it ran out of fuel", "fuel" in r["stderr"], r["stderr"])
            check(f"{name} --fuel {n}: stopped_by_fuel in --stats", r["fuel"] is True, str(r["fuel"]))
            check(f"{name} --fuel {n}: the same state as the plain run", r["hash"] == plain["hash"],
                  f"{r['hash']} against {plain['hash']}")
        lines = hashes_file.read_text().split()
        check("--hashes: the last line is the fuel step and its hash", lines[-2:] == [str(n), plain["hash"]], str(lines[-2:]))

        # The partial recording replays to where it stopped, and with fuel
        # beyond its end it stops at the end of the log instead of going live.
        rep_part = run(exe, ["--replay", str(tmp / "part.plog"), "--fuel", str(n), wasm], tmp, "rep_part")
        check("a recording stopped by fuel replays to the same step and state",
              [rep_part["steps"], rep_part["hash"]] == [n, plain["hash"]], str(rep_part))
        rep_full = run(exe, ["--replay", str(tmp / "full.plog"), wasm], tmp, "rep_full")
        check("without --fuel a replay runs to the end", [rep_full["exit"], rep_full["steps"], rep_full["hash"]] ==
              [0, end, full["hash"]], str(rep_full))
        rep_over = run(exe, ["--replay", str(tmp / "full.plog"), "--fuel", str(end + 1000), wasm], tmp, "rep_over")
        check("fuel beyond the end changes nothing", [rep_over["exit"], rep_over["steps"]] == [0, end], str(rep_over))

        dbg = subprocess.run([exe, "debug", "--fuel", "10", wasm], capture_output=True, text=True, input="")
        check("the debugger refuses --fuel with a message", dbg.returncode == 2 and "--fuel" in dbg.stderr,
              f"{dbg.returncode} {dbg.stderr}")
    print(f"cli fuel: {'ok' if not failures else f'{failures} failed'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
