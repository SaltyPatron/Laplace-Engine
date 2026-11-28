#!/usr/bin/env python3
"""Recipe quality contract gate: guards canonical cross-corpus relation hygiene,
prevents prose-question / ellipsis / MTurk-survey relation regressions, prevents
flat N-ary `itself row` row-dumps, and verifies clean plain-text XML stripping."""
import os
import re
import subprocess
import sys
import tempfile
from collections import defaultdict
from pathlib import Path


def strip_comment(line: str) -> str:
    in_q = False
    for i, ch in enumerate(line):
        if ch == '"':
            in_q = not in_q
        elif ch == '#' and not in_q and (i == 0 or line[i - 1] in ' \t'):
            return line[:i].strip()
    return line.strip()


def main():
    engine = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None
    recipes_root = Path(__file__).resolve().parents[1] / "recipes"
    order = [
        line.strip()
        for line in (recipes_root / "order").read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.strip().startswith("#")
    ]

    prose_re = re.compile(r'[?!]|(\.\.\.)|\$|selected:|whether or not|how does|does the|is this|who is', re.I)
    bad_relations = []
    flat_dumps = []
    rel_sources = defaultdict(set)

    for src in order:
        sdir = recipes_root / src
        if not sdir.is_dir():
            continue
        for rp in sorted(sdir.glob("*.recipe")):
            lines = rp.read_text(encoding="utf-8", errors="replace").splitlines()
            has_thing_of_star = False
            has_itself_row = False
            for idx, raw in enumerate(lines, 1):
                line = strip_comment(raw)
                if not line:
                    continue
                m = re.match(r'^relation\s+"([^"]+)"\s+(.*)$', line)
                if m:
                    rel = m.group(1)
                    rel_sources[rel].add(src)
                    if not rel.startswith("http://") and not rel.startswith("https://"):
                        if prose_re.search(rel) or len(rel) > 40:
                            bad_relations.append(f"{src}/{rp.name}:{idx}: {rel!r}")
                if re.match(r'^thing\s+row\s+of\s+\*\b', line):
                    has_thing_of_star = True
                if re.match(r'^itself\s+row\b', line):
                    has_itself_row = True
            if has_thing_of_star and has_itself_row:
                flat_dumps.append(f"{src}/{rp.name}: flat `thing row of *` + `itself row` dump")

    shared = {k: len(v) for k, v in rel_sources.items() if len(v) >= 2}
    errors = []
    if bad_relations:
        errors.append(f"Found {len(bad_relations)} prose/overlong relation names:\n  " + "\n  ".join(bad_relations[:20]))
    if flat_dumps:
        errors.append("Found flat N-ary row dumps:\n  " + "\n  ".join(flat_dumps))
    if len(shared) < 25:
        errors.append(f"Expected >= 25 cross-corpus shared relations, found only {len(shared)}: {sorted(shared)}")

    # Runtime check: FrameNet `plain definition` strips inline escaped XML markup (<def-root>/<fen>/<fex>/<t>).
    if engine and engine.is_file():
        with tempfile.TemporaryDirectory(prefix="laplace-recipe-gate-") as td:
            root = Path(td)
            sample = root / "Sample.xml"
            sample.write_text(
                '<frame name="Sample" ID="1">'
                '<definition>&lt;def-root&gt;An &lt;fen&gt;Agent&lt;/fen&gt; moves a &lt;fen&gt;Theme&lt;/fen&gt;.'
                '&lt;ex&gt;&lt;fex name="Agent"&gt;She&lt;/fex&gt; &lt;t&gt;moved&lt;/t&gt; it.&lt;/ex&gt;&lt;/def-root&gt;</definition>'
                '</frame>',
                encoding="utf-8",
            )
            env = dict(os.environ, LAPLACE_RECIPES=str(recipes_root), LAPLACE_WORK=str(root / "work"))
            res = subprocess.run(
                [str(engine), "ingest", "--claims-tsv", "-j", "1", "-s", "framenet", str(sample)],
                env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
            )
            if res.returncode != 0:
                errors.append(f"FrameNet plain-text check failed (exit {res.returncode}): {res.stdout}\n{res.stderr}")
            else:
                defs = [
                    line.split("\t")[5]
                    for line in res.stdout.splitlines()
                    if line.startswith("claim\t") and len(line.split("\t")) >= 6 and line.split("\t")[4] == "definition"
                ]
                if not defs:
                    errors.append("FrameNet plain-text check emitted no definition claim")
                elif any("<def-root>" in d or "<fen>" in d or "<fex" in d or "<t>" in d for d in defs):
                    errors.append(f"Raw XML markup leaked into FrameNet definition: {defs}")

    if errors:
        for e in errors:
            print("RECIPE-QUALITY-GATE FAIL:", e, file=sys.stderr)
        sys.exit(1)

    print(
        f"recipe-quality-gate: {len(order)} sources, {len(rel_sources)} unique relations, "
        f"{len(shared)} shared across >=2 sources, 0 prose/overlong relations, 0 flat row dumps, plain XML clean"
    )


if __name__ == "__main__":
    main()
