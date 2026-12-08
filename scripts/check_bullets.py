#!/usr/bin/env python3
"""Check that every number RESUME_BULLETS.md claims is the number a report holds.

A footnote cites a report key as `reports/<file>.json:<path>`. <path> is keys
joined by dots; a key that contains dots or spaces goes in brackets and quotes,
["wg-2.0"]; [n] is a list index; [*] is every element of a list or every value
of an object; a quoted key with a * in it, ["sqlite3.wasm :memory:*"], is every
key it matches. A citation followed by "= <value>" asserts that value: a number
(commas allowed; the report's value is rounded to as many decimals as the cited
number has; for a list or an object, its length) or true/false. With [*],
every element must match. A citation
without "=" asserts only that the key exists. The check fails when:

  - a cited report or key does not exist, or a cited value does not match;
  - a bullet has no footnote, or its footnote cites no report key;
  - a number in a bullet's text does not appear, as written, in its footnote (so a
    figure cannot be changed in a bullet without touching the footnote that sources it).

    python scripts/check_bullets.py              check RESUME_BULLETS.md
    python scripts/check_bullets.py --self-test  show the check fails on planted errors

`ctest` runs both (tests "resume-bullets" and "resume-bullets-self-test"). The
self-test is the checker's negative control: it plants a wrong value, a missing
key, an unsourced number and a bullet without a citation into a copy of the file
and requires each to be reported with the error it should produce.
"""
import fnmatch
import json
import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parent.parent
CITE = re.compile(r"`reports/([\w.-]+\.json):([^`]+)`(?:\s*=\s*(true|false|-?[\d,]*\d(?:\.\d+)?))?")
NUMBER = re.compile(r"(?<![\w.])\d[\d,]*(?:\.\d+)?")
BULLET = re.compile(r"^- (.*?)\[\^([\w-]+)\]\s*$", re.M)
BULLETS_EXPECTED = 8


class Missing(Exception):
    pass


def resolve(node, path):
    """All values at a path (see the module doc)."""
    nodes = [node]
    for part in re.findall(r"\[[^\]]*\]|[^.\[\]]+", path.strip()):
        out = []
        for n in nodes:
            if part.startswith("["):
                inner = part[1:-1]
                if inner == "*":
                    if isinstance(n, list):
                        out.extend(n)
                    elif isinstance(n, dict):
                        out.extend(n.values())
                    else:
                        raise Missing(f"{part} on a value that is neither a list nor an object")
                elif inner.isdigit():
                    if not isinstance(n, list) or int(inner) >= len(n):
                        raise Missing(f"no element {part}")
                    out.append(n[int(inner)])
                elif len(inner) >= 2 and inner[0] == inner[-1] == '"':
                    key = inner[1:-1]
                    if not isinstance(n, dict):
                        raise Missing(f"{part} on a non-object")
                    if "*" in key:
                        hits = [v for k, v in n.items() if fnmatch.fnmatchcase(k, key)]
                        if not hits:
                            raise Missing(f"no key matches {part}")
                        out.extend(hits)
                    elif key in n:
                        out.append(n[key])
                    else:
                        raise Missing(f"no key {key!r}")
                else:
                    raise Missing(f"cannot read {part}: quote keys, e.g. [\"key\"]")
            else:
                if not isinstance(n, dict) or part not in n:
                    raise Missing(f"no key {part!r}")
                out.append(n[part])
        nodes = out
    if not nodes:
        raise Missing("the path selects nothing")
    return nodes


def matches(value, cited):
    if cited in ("true", "false"):
        return isinstance(value, bool) and value == (cited == "true")
    if isinstance(value, (list, dict)):
        value = len(value)  # a number cited for a list or an object is its length
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    text = cited.replace(",", "")
    decimals = len(text.split(".")[1]) if "." in text else 0
    return round(float(value), decimals) == float(text)


def bullets_and_notes(text):
    notes = {m.group(1): m.group(2) for m in re.finditer(r"^\[\^([\w-]+)\]: (.*)$", text, re.M)}
    body = text.split("\n## Footnotes", 1)[0]
    items = [(i + 1, " ".join(m.group(1).split()), m.group(2)) for i, m in enumerate(BULLET.finditer(body))]
    return items, notes


def check(text, reports):
    errors, cited = [], 0
    items, notes = bullets_and_notes(text)
    if len(items) != BULLETS_EXPECTED:
        errors.append(f"expected {BULLETS_EXPECTED} bullets, each ending in a footnote, found {len(items)}")
    for number, bullet, ref in items:
        note = notes.get(ref)
        if note is None:
            errors.append(f"bullet {number}: footnote [^{ref}] is missing")
            continue
        if not CITE.search(note):
            errors.append(f"bullet {number}: footnote [^{ref}] cites no report key")
        for n in NUMBER.findall(bullet.replace("**", "")):
            if not re.search(r"(?<![\w.])" + re.escape(n) + r"(?![\d])", note):
                errors.append(f"bullet {number}: {n} is not in its footnote [^{ref}]")
    for ref, note in notes.items():
        for m in CITE.finditer(note):
            cited += 1
            name, path, value = m.group(1), m.group(2), m.group(3)
            where = f"[^{ref}] reports/{name}:{path}"
            if name not in reports:
                errors.append(f"{where}: no such report")
                continue
            try:
                found = resolve(reports[name], path)
            except Missing as e:
                errors.append(f"{where}: {e}")
                continue
            if value is not None:
                bad = [v for v in found if not matches(v, value)]
                if bad:
                    errors.append(f"{where}: cited {value}, the report has {bad[0]!r}")
    if cited == 0:
        errors.append("no report key cited anywhere: the check would pass vacuously")
    return errors, cited


def load_reports():
    return {p.name: json.loads(p.read_text(encoding="utf-8")) for p in (root / "reports").glob("*.json")}


def self_test(text, reports):
    """Each planted error must be reported; a checker that never fails proves nothing."""
    offset = text.index("\n[^")
    first = next(CITE.finditer(text, offset))
    value_cite = next(m for m in CITE.finditer(text, offset) if m.group(3) and m.group(3) not in ("true", "false"))
    wrong = str(int(value_cite.group(3).replace(",", "").split(".")[0]) + 7)
    bullet = BULLET.search(text)
    plants = {
        "a cited value changed": (
            text[:value_cite.start(3)] + wrong + text[value_cite.end(3):], "the report has"),
        "a cited key renamed": (
            text[:first.end(2)] + "_renamed" + text[first.end(2):], "no key"),
        "a number in a bullet with no source": (
            text[:bullet.start(1)] + "Measured 31,337 things; " + text[bullet.start(1):], "31,337 is not in its footnote"),
        "a bullet without a citation": (
            text[:bullet.start(2) - 2] + text[bullet.end(2) + 1:], "expected 8 bullets"),
    }
    failures = 0
    for what, (planted, expected) in plants.items():
        errors, _ = check(planted, reports)
        hit = [e for e in errors if expected in e]
        failures += not hit
        print(f"self-test: {what}: " + (f"caught ({hit[0]})" if hit else f"MISSED (errors: {errors})"))
    return failures


def main():
    text = (root / "RESUME_BULLETS.md").read_text(encoding="utf-8").replace("\r\n", "\n")
    reports = load_reports()
    if "--self-test" in sys.argv:
        sys.exit(1 if self_test(text, reports) else 0)
    errors, cited = check(text, reports)
    for e in errors:
        print("RESUME_BULLETS.md:", e)
    if errors:
        sys.exit(1)
    print(f"RESUME_BULLETS.md: {cited} report keys cited, every value matches, every bullet number sourced")


if __name__ == "__main__":
    main()
