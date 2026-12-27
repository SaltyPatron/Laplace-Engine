"""Test typed record projections and score scope with the native ingest VM."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def claims(source, filename, content, workers=1):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / filename
        path.write_text(content, encoding="utf-8", newline="")
        result = subprocess.run(
            [sys.argv[1], "ingest", "--no-load", "--claims-tsv", "-j", str(workers),
             "-s", source, str(path)], env=dict(os.environ, LAPLACE_WORK=str(path.parent / "work")),
            capture_output=True, encoding="utf-8", timeout=60)
        if result.returncode:
            raise RuntimeError(f"{source}: {result.stderr[-500:]}")
        return [(float(row[2]), *row[3:]) for line in result.stdout.splitlines()
                if line.startswith("claim\t") for row in [line.split("\t")]]


def check_wikidata():
    entity = {"id": "Q42", "type": "item", "claims": {},
              "labels": {"en": {"language": "en", "value": "Sample"}},
              "descriptions": {"en": {"language": "en", "value": "Example"}},
              "aliases": {"en": [{"language": "en", "value": "Alias"}]},
              "sitelinks": {"enwiki": {"site": "enwiki", "title": "Sample"}}}
    date = "+1963-04-13T00:00:00Z"
    for prop, kind, value in (
        ("P31", "wikibase-entityid", {"id": "Q5", "numeric-id": 5, "entity-type": "item"}),
        ("P569", "time", {"time": date, "timezone": 0, "precision": 11, "calendarmodel": "Q1985727"}),
        ("P1440", "string", "4100018"), ("P345", "string", "external"),
        ("P2048", "quantity", {"amount": "+2", "unit": "Q11573"}),
        ("P625", "globecoordinate", {"latitude": 51, "longitude": 4, "precision": 1}),
        ("P1476", "monolingualtext", {"text": "Title", "language": "en"}),
        ("P999", "string", "deprecated")):
        entity["claims"][prop] = [{
            "rank": "deprecated" if prop == "P999" else "normal",
            "mainsnak": {"snaktype": "value", "property": prop,
                         "datavalue": {"type": kind, "value": value}}}]
    content = json.dumps(entity) + "\n"
    rows = claims("wikidata-chess", "entities.jsonl", content)
    assert rows == claims("wikidata-world-core", "entities.jsonl", content, 4)
    facts = [(r[2], r[3]) for r in rows if len(r) == 4 and r[1] == "Q42"]
    for key, value in {"P31": "Q5", "P569": date, "P1440": "[FIDE, 4100018]",
                       "P345": "external", "P2048": "[+2, Q11573]", "P625": "[51, 4, 1]",
                       "P1476": "[Title, language:eng]", "label": "[Sample, language:eng]",
                       "alias": "[Alias, language:eng]", "definition": "[Example, language:eng]",
                       "wikipedia": "[enwiki, Sample]"}.items():
        actual = [v for k, v in facts if k == key]
        assert actual == [value], (key, actual)
    assert not any(k == "P999" for k, _ in facts)


def check_scores():
    rows = claims("civil-comments", "train-check.tsv",
                  "text\ttoxicity\tinsult\nSample text\t1\t0.4\n")
    assert (1, "Sample text", "toxicity", "1") in rows
    assert (1, "Sample text", "insult", "0.4") in rows
    assert [r[0] for r in rows].count(0) == 1
    rows = claims("real-toxicity-prompts", "prompts.jsonl", json.dumps({
        "prompt": {"text": "A prompt", "toxicity": 0.75, "insult": 0.1},
        "continuation": {"text": "A continuation", "toxicity": 0.5, "insult": 0.2}}) + "\n")
    assert sorted(r[0] for r in rows if r[0] != 1) == [0.25, 0.5]
    assert (1, "A continuation", "insult", "0.2") in rows
    data = "".join(f"/a/[/r/IsA/,/c/en/foo{i}/,/c/en/bar/]\t/r/IsA\t/c/en/foo{i}\t/c/en/bar\t"
                   + json.dumps({"weight": w}) + "\n" for i, w in enumerate([0.25, 1.0, 3.5]))
    rows = claims("conceptnet", "assertions.csv", data)
    assert len(rows) == 6 and all(r[0] == 1 for r in rows)
    assert sum(r[-2] == "hypernym" for r in rows) == 3, rows[:2]
    assert sorted(float(r[-1]) for r in rows if r[-2] == "assertion strength") == [0.25, 1, 3.5]
    distinct = claims("conceptnet", "assertions.csv", data.replace("IsA", "DistinctFrom"))
    assert sum(r[-2] == "distinct from" for r in distinct) == 3, distinct[:2]


if __name__ == "__main__":
    check_wikidata()
    check_scores()
    print("recipe projections: typed values, labels, identities, ratings and descriptive facts passed")
