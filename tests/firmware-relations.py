#!/usr/bin/env python3
"""Check firmware selection and producer-defined relations through the real CLI."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

engine = str(Path(sys.argv[1]).resolve())
root = Path(__file__).resolve().parents[1]
env = dict(os.environ, LAPLACE_CONNINFO="host=127.0.0.1 port=1 connect_timeout=1")


def run(*args, expected=0):
    result = subprocess.run([engine, *args], env=env, text=True, encoding="utf-8", capture_output=True, timeout=30)
    assert result.returncode == expected, (args, result.returncode, result.stdout, result.stderr)
    return result.stdout


def entity(text):
    return json.loads(run("text", "--segments", text))["entity"]


with tempfile.TemporaryDirectory(prefix="firmware-relations-", dir=env.get("LAPLACE_WORK")) as scratch:
    recipes = Path(scratch) / "recipes"
    shutil.copytree(root / "recipes", recipes)
    env["LAPLACE_RECIPES"] = str(recipes)
    # A documentation trunk cannot prove treebank admission. The same
    # record selector is also used for prerequisites and withdrawal.
    source = recipes / "universal-dependencies" / "source"
    original = source.read_text(encoding="utf-8")
    catalogue = json.loads(run("sources", "--catalog"))["sources"]
    witnesses = {item["name"]: item["witness"] for item in catalogue}
    docs = witnesses["universal-dependencies-documentation"]
    trees = witnesses["universal-dependencies"]
    assert trees != docs
    source.write_text(original.replace("witness " + trees, "witness " + docs), encoding="utf-8")
    run("sources", "--catalog", expected=2)
    run("ingest", "--list-sources", expected=2)
    source.write_text(original, encoding="utf-8")
    fw = Path(scratch) / "query.firmware"
    for op in ("hop", "translate"):
        def fan(source):
            return json.loads(run("firmware", "--operation", op, "--firmware", str(source)))["fan"]

        assert fan(root / "firmware" / "program.firmware") is None
        fw.write_text(f"for {op}\n", encoding="utf-8")
        assert fan(fw) is None
        fw.write_text(f"for {op}\nfan 17\n", encoding="utf-8")
        assert fan(fw) == 17
    fw.write_text("for pull\nup @wn-lmf/Sense\ntake chain 1 @wn-lmf/Sense @wn-lmf/Definition | @conllu/LEMMA\n", encoding="utf-8")

    def policy():
        return json.loads(run("firmware", "--firmware", str(fw)))

    result = policy()
    assert result["up"][0]["entity"] == entity("lexical sense"), result
    assert result["chains"][0][1]["entity"] == entity("definition"), result
    assert result["chains"][1][0]["entity"] == entity("lemma"), result
    assert result["chains"][0][0] == result["up"][0], result

    producer = recipes / "wn-lmf.recipe"
    before = producer.read_text(encoding="utf-8")
    assert 'relation "lexical sense" Sense' in before
    producer.write_text(before.replace('relation "lexical sense" Sense', 'relation "lexical sense renamed by producer" Sense'), encoding="utf-8")
    result = policy()
    assert result["up"][0]["entity"] == entity("lexical sense renamed by producer"), result
    assert result["chains"][0][0] == result["up"][0], result

    fw.write_text("for pull\nup literal\ntake chain 1 literal\n", encoding="utf-8")
    assert policy()["up"][0]["entity"] == entity("literal")
    fw.write_text("for pull\ninternal bank deprel\ntake chain 1 nsubj literal\n", encoding="utf-8")
    assert policy()["internal_banks"] == ["deprel"]
    fw.write_text("for pull\ninternal bank deprel\ntake chain 1 nsubj\n", encoding="utf-8")
    run("firmware", "--firmware", str(fw), expected=2)
    fw.write_text("for pull\nelect lexical grounds\n", encoding="utf-8")
    assert policy()["elect"] == ["lexical", "grounds"]
    assert policy()["evidence_layers"] is False
    fw.write_text("for pull\nevidence_layers on\n", encoding="utf-8")
    assert policy()["evidence_layers"] is True
    fw.write_text("for pull\nevidence_layers invalid\n", encoding="utf-8")
    run("firmware", "--firmware", str(fw), expected=2)
    fw.write_text("for pull\ninternal bank unknown-bank\n", encoding="utf-8")
    run("firmware", "--firmware", str(fw), expected=2)
    for directive in ("polar_concepts i1 i1", "polar_terminals ??", "polar_evidence Degree Cmp",
                      "kinship_gender Gender X X", "genitive Case Gen", "chess_concepts i1 i2 i3 i4 i5 i6 i6"):
        fw.write_text(f"for pull\n{directive}\n", encoding="utf-8")
        run("firmware", "--firmware", str(fw), expected=2)
    for invalid in ("@wn-lmf/missing", "@missing/Sense", "@wn-lmf", "@/Sense", "@wn-lmf/"):
        fw.write_text(f"for pull\nup {invalid}\n", encoding="utf-8")
        run("firmware", "--firmware", str(fw), expected=2)
        run("turn", "--read", "--firmware", str(fw), "hello", expected=2)
        run("pull", "--firmware", str(fw), "hello", expected=2)

env["LAPLACE_RECIPES"] = str(root / "recipes")
profiles = root / "firmware"
default = json.loads(run("firmware", "--firmware", str(profiles / "program.firmware")))
assert default["up"][0]["name"] == "@wn-lmf/Sense", default
assert default["chains"] == [], default
assert default["elect"] == "grounds lexical confidence continuity bindings shared agree cooccur walks shape heads".split()
assert default["evidence_layers"] is True
assert default["internal_banks"] == ["deprel", "vnrole"], default
deductive = json.loads(run("firmware", "--firmware", str(profiles / "deductive.firmware")))
assert deductive["firmware_id"] != default["firmware_id"]
assert json.loads(run("firmware", "--firmware", str(profiles))) == default
for base in (str(profiles), str(profiles) + os.sep, str(profiles / "program.firmware")):
    env["LAPLACE_FIRMWARE"] = base
    assert json.loads(run("firmware")) == default, base
    for name in ("deductive", "deductive.firmware"):
        assert json.loads(run("firmware", "--firmware", name)) == deductive, (base, name)
run("firmware", "--firmware", "missing-profile", expected=1)
print("firmware selection, producer relations, literals and fail-before-connect checks passed")
