"""Index source declarations and inherited recipes beside the native catalog.

Each line is attributed to its declaring file. A declared operation is a
review target. It does not establish what a particular record published.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import subprocess


def lines(path):
    for n, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
        text = line.strip()
        if text and not text.startswith("#"):
            yield [n, text]


def inventory(engine, root):
    catalog = json.loads(subprocess.check_output(
        [engine, "ingest", "-r", str(root), "--catalog"], timeout=60))
    files = {}
    counts = Counter()
    for path in sorted(root.rglob("*.recipe")):
        rows = list(lines(path))
        name, = [s.split()[1] for _, s in rows if s.startswith("name ")]
        if name in files:
            raise ValueError(f"Duplicate recipe {name}")
        files[name] = dict(path=path.relative_to(root).as_posix(), lines=rows,
                           parents=[s.split()[1] for _, s in rows if s.startswith("like ")])
        counts.update(s.split()[0] for _, s in rows)

    def lineage(name, active=()):
        if name in active:
            raise ValueError(f"Recipe inheritance cycle at {name}")
        for parent in files[name]["parents"]:
            yield from lineage(parent, (*active, name))
        yield name

    declared = [s.split()[0] for _, s in lines(root / "order")]
    native = [s["name"] for s in catalog["sources"]]
    if set(native) != {p.parent.name for p in root.glob("*/source")} or set(declared) - set(native):
        raise ValueError("Source declarations disagree with the native catalog")
    owners = {}
    for source in catalog["sources"]:
        names = [r["name"] for r in source["recipes"]]
        expanded = list(dict.fromkeys(n for child in names for n in lineage(child)))
        owners[source["name"]] = dict(category=source["category"], local=names,
                                      recipes=expanded, lines=list(lines(root / source["name"] / "source")))
    used = {name for src in owners.values() for name in src["recipes"]}
    return dict(sources=owners, recipes=files, directives=counts, order=declared,
                outside_order=sorted(set(native) - set(declared)), unassigned=sorted(set(files) - used))


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("engine")
    ap.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1] / "recipes")
    args = ap.parse_args()
    print(json.dumps(inventory(args.engine, args.root)))
