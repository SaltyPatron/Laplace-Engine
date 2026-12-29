#!/usr/bin/env python3
"""Check the actual CLI inventory against every declared source and filename match."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

engine = Path(sys.argv[1]).resolve()
root = Path(__file__).resolve().parents[1] / "recipes"
env = dict(os.environ, LAPLACE_CONNINFO="host=invalid", LAPLACE_TIER0="/no-cache",
           LAPLACE_GRAMMARS="/no-grammars")
result = subprocess.run([str(engine), "ingest", "-r", str(root), "--catalog"],
                        env=env, capture_output=True, text=True, check=True)
catalog = json.loads(result.stdout)
sources = {s["name"]: s for s in catalog["sources"]}
assert set(sources) == {p.parent.name for p in root.glob("*/source")}
assert len(sources) == len(catalog["sources"])
accepted = set()
for path in root.glob("*/source"):
    source = sources[path.parent.name]
    aliases = []
    category = ""
    foundation = False
    opt_in = False
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = re.split(r"(?:^|\s)#", line, maxsplit=1)[0].split()
        if not fields:
            continue
        if fields[0] == "aliases":
            aliases.extend(fields[1:])
        elif fields[0] == "category":
            category = fields[1]
        elif fields[0] == "foundation":
            foundation = True
        elif fields[0] == "opt-in":
            opt_in = True
    assert category, f"missing category in {path}"
    assert not (foundation and opt_in), f"source cannot be both foundation and opt-in: {path}"
    assert source["aliases"] == aliases, path
    assert source["category"] == category, path
    assert source["foundation"] is foundation, path
    assert source["opt_in"] is opt_in, path
    for name in [source["name"], *aliases]:
        assert name not in accepted, name
        accepted.add(name)
    earlier = [s["name"] for s in catalog["sources"][:list(sources).index(source["name"])]]
    assert set(source["after"]) <= set(earlier), path
    recipes = {r["name"]: r for r in source["recipes"]}
    for recipe in path.parent.glob("*.recipe"):
        lines = [line.split() for line in recipe.read_text(encoding="utf-8").splitlines()]
        name = next(fields[1] for fields in lines if fields and fields[0] == "name")
        matches = [word for fields in lines if fields and fields[0] == "match" for word in fields[1:]]
        assert recipes[name]["match"] == matches, recipe
assert len(catalog["formats"]) == len(list(root.glob("*.recipe")))
assert sources["agent-transcripts"]["opt_in"] is True
assert sources["agent-transcripts"]["foundation"] is False
assert sources["natural-earth"]["category"] == "geography"
assert sources["geonames"]["category"] == "geography" and sources["geonames"]["opt_in"] is True
assert sources["universal-dependencies-documentation"]["foundation"] is False
assert sources["universal-dependencies-documentation"]["opt_in"] is True
assert sources["universal-dependencies"]["foundation"] is True
assert sources["wikidata-catalog"]["category"] == "reference"
assert sources["wikidata-cili-world"]["category"] == "reference"
assert sources["wikidata-world-core"]["category"] == "reference"
assert sources["lumbras-otb-elite"]["category"] == "chess" and sources["lumbras-otb-elite"]["opt_in"] is False
for bulk in ("wiktionary-kaikki", "wiktionary", "opensubtitles", "tatoeba", "geonames",
             "civil-comments", "chess-com", "lumbras-otb", "lumbras-online", "lumbras-gigabase", "coco"):
    assert sources[bulk]["opt_in"] is True, bulk
assert sources["hatecheck"]["category"] == "social" and sources["hatecheck"]["foundation"] is False
assert all(not s["foundation"] for s in catalog["sources"] if s["category"] == "social")
order_names = [s["name"] for s in catalog["sources"]]
assert (order_names.index("universal-dependencies")
        < order_names.index("wikidata-cili-world")
        < order_names.index("conceptnet")
        < order_names.index("openmath")
        < order_names.index("lumbras-otb-elite")
        < order_names.index("hatecheck")
        < order_names.index("wiktionary-kaikki")
        < order_names.index("opensubtitles")
        < order_names.index("wiktionary"))
# All core (non-opt-in) sources must precede optional/bulk/local opt-in sources in recipes/order
last_core = max(i for i, s in enumerate(catalog["sources"]) if not s["opt_in"])
first_opt = min(i for i, s in enumerate(catalog["sources"]) if s["opt_in"])
assert last_core < first_opt, (last_core, first_opt)

cat_res = subprocess.run([str(engine), "ingest", "-r", str(root), "--list-categories"],
                         env=env, capture_output=True, text=True, check=True)
categories = [line.strip() for line in cat_res.stdout.splitlines() if line.strip()]
for required in ("lexical", "social", "geography", "mathematics", "chess", "reference", "media", "models", "opt-in"):
    assert required in categories, (required, categories)

# opt-in category must refuse bulk ingest unless --allow-opt-in is supplied
opt_fail = subprocess.run([str(engine), "ingest", "-r", str(root), "--category", "opt-in", "--plan"],
                          env=env, capture_output=True, text=True)
assert opt_fail.returncode == 2, (opt_fail.returncode, opt_fail.stdout, opt_fail.stderr)
assert "opt-in" in opt_fail.stderr, opt_fail.stderr

# unknown category must fail loudly
bad_cat = subprocess.run([str(engine), "ingest", "-r", str(root), "--category", "does-not-exist", "--plan"],
                         env=env, capture_output=True, text=True)
assert bad_cat.returncode == 2, (bad_cat.returncode, bad_cat.stdout, bad_cat.stderr)

print(f"CLI catalog: {len(sources)} sources, {len(categories)} categories, {len(accepted) - len(sources)} aliases, "
      f"{len(catalog['formats'])} file formats; complete matches; no database, cache or grammars required")
