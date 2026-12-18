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

            # Runtime check: ConceptNet concept_uri parses both standard [nvasr] POS
            # and non-WordNet 4th segments (e.g. ConceptNet 5.7 `/c/el/αναδασωτεοσ/q`),
            # and parallel streaming (f->emit with -j 4 across >1024 events) matches -j 1 bit-for-bit.
            cn_dir = root / "conceptnet"
            cn_dir.mkdir(parents=True, exist_ok=True)
            cn_lines = [
                '/a/[/r/RelatedTo/,/c/el/αναδασώνω/v/,/c/el/αναδασωτεοσ/q/]\t/r/RelatedTo\t'
                '/c/el/αναδασώνω/v\t/c/el/αναδασωτεοσ/q\t{"dataset":"/d/wiktionary/en","weight":1.0}\n',
                '/a/[/r/IsA/,/c/en/dog/n/,/c/en/animal/n/wn/animal/]\t/r/IsA\t'
                '/c/en/dog/n\t/c/en/animal/n/wn/animal\t{"dataset":"/d/wordnet/3.1","weight":2.0}\n',
            ]
            for i in range(1500):
                cn_lines.append(
                    f'/a/[/r/RelatedTo/,/c/en/term_{i}/n/,/c/en/target_{i % 37}/n/]\t/r/RelatedTo\t'
                    f'/c/en/term_{i}/n\t/c/en/target_{i % 37}/n\t{{"dataset":"/d/wiktionary/en","weight":1.0}}\n'
                )
            (cn_dir / "assertions.csv").write_text("".join(cn_lines), encoding="utf-8")
            cn_res = subprocess.run(
                [str(engine), "ingest", "--no-load", "--claims-tsv", "-j", "1", "-s", "conceptnet", str(cn_dir)],
                env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
            )
            cn_par = subprocess.run(
                [str(engine), "ingest", "--no-load", "--claims-tsv", "-j", "4", "-s", "conceptnet", str(cn_dir)],
                env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
            )
            if cn_res.returncode != 0:
                errors.append(f"ConceptNet non-WordNet POS check failed (exit {cn_res.returncode}): {cn_res.stdout}\n{cn_res.stderr}")
            elif cn_par.returncode != 0:
                errors.append(f"ConceptNet parallel streaming check failed (exit {cn_par.returncode}): {cn_par.stdout}\n{cn_par.stderr}")
            else:
                cn_tsv1 = [line for line in cn_res.stdout.splitlines() if line.startswith(("claim\t", "record\t"))]
                cn_tsv4 = [line for line in cn_par.stdout.splitlines() if line.startswith(("claim\t", "record\t"))]
                if cn_tsv1 != cn_tsv4:
                    errors.append(f"ConceptNet parallel streaming (-j 4) diverged from -j 1 ({len(cn_tsv1)} vs {len(cn_tsv4)} rows)")
                cn_claims = [line for line in cn_tsv1 if line.startswith("claim\t")]
                if not any("[αναδασωτεοσ, language:ell, q]" in c for c in cn_claims):
                    errors.append(f"ConceptNet outlier qualifier claim missing: {cn_claims[:10]}")
                if not any("[animal, language:eng, NOUN, wn/animal]" in c for c in cn_claims):
                    errors.append(f"ConceptNet WordNet POS+qualifier claim missing: {cn_claims[:10]}")

            # Runtime check: ConceptNet Relations.md table rows emit [Subject, relation, Object] with 0 obligations.
            cn_doc = cn_dir / "Relations.md"
            cn_doc.write_text(
                "| Relation URI | Description | Examples\n"
                "| ------------ | ----------- | --------\n"
                "| /r/IsA | A is a subtype of B. | car → vehicle\n"
                "| /r/CausesDesire| A makes someone want B. | having no food → go to a store\n",
                encoding="utf-8",
            )
            cn_rel = subprocess.run(
                [str(engine), "ingest", "--no-load", "--claims-tsv", "-j", "1", "-s", "conceptnet", str(cn_doc)],
                env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
            )
            if cn_rel.returncode != 0:
                errors.append(f"ConceptNet Relations.md check failed (exit {cn_rel.returncode}): {cn_rel.stdout}\n{cn_rel.stderr}")
            else:
                rel_claims = [line for line in cn_rel.stdout.splitlines() if line.startswith("claim\t")]
                if not any("\tIsA\tdefinition\tA is a subtype of B." in c for c in rel_claims):
                    errors.append(f"ConceptNet Relations.md definition missing: {rel_claims}")
                if not any("\tCausesDesire\texample\thaving no food → go to a store" in c for c in rel_claims):
                    errors.append(f"ConceptNet Relations.md example missing: {rel_claims}")

            # Runtime check: WSD data.recipe streams multi-root <corpus> documents at
            # <sentence> granularity, preserving per-sentence claims, corpus headers, and gold keys.
            wsd_recipe = (recipes_root / "wsd-evaluation-framework" / "data.recipe").read_text(encoding="utf-8")
            if not any(strip_comment(l) == "split sentence" for l in wsd_recipe.splitlines()):
                errors.append("wsd-evaluation-framework/data.recipe must declare `split sentence` to stream multi-GB <corpus> roots")
            wsd_dir = root / "wsd"
            wsd_dir.mkdir(parents=True, exist_ok=True)
            (wsd_dir / "sample.data.xml").write_text(
                '<?xml version="1.0" encoding="UTF-8" ?>\n'
                '<corpus lang="en" source="semcor">\n'
                '<text id="d000" source="br-e30">\n'
                '<sentence id="d000.s000">\n'
                '<wf lemma="the" pos="DET">The</wf>\n'
                '<instance id="d000.s000.t000" lemma="dog" pos="NOUN">dog</instance>\n'
                '</sentence>\n'
                '<sentence id="d000.s001">\n'
                '<wf lemma="the" pos="DET">The</wf>\n'
                '<instance id="d000.s001.t000" lemma="cat" pos="NOUN">cat</instance>\n'
                '</sentence>\n'
                '</text>\n</corpus>\n'
                '<corpus lang="en" source="mun">\n'
                '<text id="d001" source="mun-1">\n'
                '<sentence id="d001.s000">\n'
                '<wf lemma="the" pos="DET">The</wf>\n'
                '<instance id="d001.s000.t000" lemma="bird" pos="NOUN">bird</instance>\n'
                '</sentence>\n'
                '</text>\n</corpus>\n',
                encoding="utf-8",
            )
            (wsd_dir / "sample.gold.key.txt").write_text(
                "d000.s000.t000 dog%1:05:00::\n"
                "d000.s001.t000 cat%1:05:00::\n"
                "d001.s000.t000 bird%1:05:00::\n",
                encoding="utf-8",
            )
            wsd_res = subprocess.run(
                [str(engine), "ingest", "--no-load", "--claims-tsv", "-j", "1", "-s", "wsd-evaluation-framework", str(wsd_dir)],
                env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
            )
            if wsd_res.returncode != 0:
                errors.append(f"WSD multi-root split check failed (exit {wsd_res.returncode}): {wsd_res.stdout}\n{wsd_res.stderr}")
            else:
                wsd_claims = [line for line in wsd_res.stdout.splitlines() if line.startswith("claim\t")]
                if sum("The\tDET" in c for c in wsd_claims) != 3:
                    errors.append(f"WSD split sentence expected 3 per-sentence `The\\tDET` claims, got: {wsd_claims}")
                if not any("semcor\tlanguage:eng" in c for c in wsd_claims) or not any("mun\tlanguage:eng" in c for c in wsd_claims):
                    errors.append(f"WSD split sentence missing corpus language claims: {wsd_claims}")
                if sum("ili:" in c for c in wsd_claims) != 3:
                    errors.append(f"WSD split sentence expected 3 resolved gold ILI claims, got: {wsd_claims}")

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
