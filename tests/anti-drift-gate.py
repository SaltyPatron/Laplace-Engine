#!/usr/bin/env python3
"""Mechanical anti-drift contract gate (P0):
Fails loud if silent fallback defaults, hardcoded cost caps/clamps, invented
non-zero fallback confidences, or C string relation filter tables re-enter
Laplace-Engine or Laplace-postgres."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
PG_ROOT = ROOT.parent / "Laplace-postgres"

FORBIDDEN_ENGINE_PATTERNS = [
    (
        re.compile(r"\b(?:conf|final_conf|best_peer_conf|mc|c1|c2|confidence)\s*>\s*0(?:\.0)?\s*\?[^:;\n]+:\s*0\.[1-9]\d*"),
        "invented non-zero fallback confidence on zero-evidence candidate",
    ),
    (
        re.compile(r"\bif\s*\(\s*(?:fan|win|max_gap)\s*[<>]=?\s*[1-9]\d*\s*\)\s*(?:fan|win|max_gap)\s*=\s*[1-9]\d*"),
        "hardcoded C clamp overriding firmware fan/window parameter",
    ),
    (
        re.compile(r"\bif\s*\(\s*(?:max_pivot_degree|max_per_anchor|limit)\s*<=\s*0\s*\)\s*(?:max_pivot_degree|max_per_anchor|limit)\s*=\s*\d+"),
        "hardcoded C deduce work-bound default outside internal.firmware",
    ),
    (
        re.compile(r"fw->(?:lambda|enough|fan)\s*>\s*0(?:\.0)?\s*\?[^:;\n]+:\s*[0-9]"),
        "silent C fallback overriding valid zero firmware parameter",
    ),
    (
        re.compile(r"fw_heap->(?:hops|emit|walks|steps|rounds|breadth|window)\s*=\s*\d+"),
        "hardcoded operational cost literal in firmware_parse (must come from internal.firmware)",
    ),
]

FORBIDDEN_PG_PATTERNS = [
    (
        re.compile(r"\b(?:is_grammar_meta_rel|Q_META_RELS|lp_pg_q_is_meta_rel)\b"),
        "hardcoded C relation-label string filter table (use role/highway mask bits)",
    ),
    (
        re.compile(r'strncmp\s*\([^,]+,\s*"I hold \\""'),
        "hardcoded English surface prefix filter in PostgreSQL C operator",
    ),
]

REQUIRED_ENVELOPE_KEYS = {
    "fan", "hops", "emit", "rounds", "breadth", "walks", "steps",
    "restart", "window", "ooda", "hop_tax", "deduce_pivot",
    "deduce_anchor", "deduce_limit", "planner",
}


def strip_comments(text: str) -> str:
    out = []
    i, n = 0, len(text)
    in_str = False
    in_chr = False
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_str:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(nxt)
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if in_chr:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(nxt)
                i += 2
                continue
            if ch == "'":
                in_chr = False
            i += 1
            continue
        if ch == "/" and nxt == "/":
            end = text.find("\n", i + 2)
            if end < 0:
                break
            out.append("\n")
            i = end + 1
            continue
        if ch == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            if end < 0:
                break
            out.append("\n" * text[i : end + 2].count("\n"))
            i = end + 2
            continue
        if ch == '"':
            in_str = True
        elif ch == "'":
            in_chr = True
        out.append(ch)
        i += 1
    return "".join(out)


def main() -> int:
    violations: list[str] = []

    internal_fw = ROOT / "firmware" / "internal.firmware"
    if not internal_fw.is_file():
        print(f"anti-drift-gate: missing {internal_fw}", file=sys.stderr)
        return 2
    seen_env = set()
    for raw in internal_fw.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        parts = line.split()
        if len(parts) >= 3 and parts[0] == "envelope":
            seen_env.add(parts[1])
    missing_env = sorted(REQUIRED_ENVELOPE_KEYS - seen_env)
    if missing_env:
        violations.append(f"{internal_fw}: missing required operational envelope keys: {missing_env}")

    for sub in ("forward", "model"):
        base = ROOT / "src" / sub
        for path in sorted(base.rglob("*.c")):
            code = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
            for pat, reason in FORBIDDEN_ENGINE_PATTERNS:
                for m in pat.finditer(code):
                    ln = code.count("\n", 0, m.start()) + 1
                    snippet = m.group(0).replace("\n", " ").strip()
                    violations.append(f"{path}:{ln}: {reason}: {snippet}")

    pg_src = PG_ROOT / "src"
    if pg_src.is_dir():
        for path in sorted(pg_src.rglob("*.[ch]")):
            code = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
            for pat, reason in FORBIDDEN_PG_PATTERNS:
                for m in pat.finditer(code):
                    ln = code.count("\n", 0, m.start()) + 1
                    snippet = m.group(0).replace("\n", " ").strip()
                    violations.append(f"{path}:{ln}: {reason}: {snippet}")

    if violations:
        for v in violations:
            print("ANTI-DRIFT-GATE FAIL:", v, file=sys.stderr)
        print(f"anti-drift-gate: {len(violations)} violation(s)", file=sys.stderr)
        return 1

    print("anti-drift-gate: OK (operational envelope in internal.firmware; 0 forbidden C overrides/string filters)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
