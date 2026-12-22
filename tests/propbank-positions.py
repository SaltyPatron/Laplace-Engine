"""Verify the live PropBank witness against publisher text, positions and roles.

Run with LAPLACE_CONNINFO and the local frames directory. Optional XML names
restrict the comparison. The database receives one set of claims per run.
"""
import argparse
import json
from pathlib import Path
import re
import xml.etree.ElementTree as ET

from deployed.check import literal, sql


def fields(value):
    return [v for v in value.split(" ") if v]


def annotations(files):
    config = Path(__file__).resolve().parents[1] / "recipes/propbank/source"
    corrections = {s.split()[1]: s.split(" ", 3)[3].split("|")
                   for s in config.read_text(encoding="utf-8").splitlines() if s.startswith("erratum ")}
    for path in files:
        raw = path.read_bytes()
        if path.name in corrections:
            before, after = corrections[path.name]
            if raw.count(before.encode()) != 1:
                raise ValueError(f"Unexpected input for {path.name}")
            raw = raw.replace(before.encode(), after.encode())
        for predicate in ET.fromstring(raw).iter("predicate"):
            for frame in predicate.findall("roleset"):
                slots = {role.get("n") for role in frame.findall("./roles/role")}
                for example in frame.findall("example"):
                    sentence = example.findtext("text") or ""
                    words = fields(sentence)
                    for block in example.findall("propbank"):
                        rel = block.find("rel")
                        if rel is None:
                            if block.findall("arg"):
                                raise ValueError(f"Arguments without a predicate in {path}")
                            continue
                        positions = fields(rel.get("relloc", ""))
                        form = rel.text or ""
                        valid = bool(positions) and all(p.isdecimal() and int(p) < len(words) for p in positions)
                        valid = valid and [words[int(p)] for p in positions] == fields(form)
                        args = []
                        for item in block.findall("arg"):
                            lo, hi = item.get("start", ""), item.get("end", "")
                            surface, role = item.text or "", item.get("type", "")
                            ok = lo.isdecimal() and hi.isdecimal() and int(lo) <= int(hi) < len(words)
                            ok = ok and words[int(lo):int(hi) + 1] == fields(surface)
                            slot = re.fullmatch(r"[RC-]*ARG([0-9]+)", role)
                            # Numbering is local even when the frame omits its definition.
                            # Test both the observed binding and the separate slot declaration.
                            number = slot[1] if slot else None
                            args.append(dict(lo=lo, hi=hi, role=role, number=number, surface=surface,
                                             declared=number in slots, ok=ok))
                        yield dict(sentence=sentence, positions=positions, sense=frame.get("id"),
                                   lemma=predicate.get("lemma"), form=form, valid=valid, args=args)


QUERY = """
WITH docs AS MATERIALIZED (
    SELECT * FROM jsonb_to_recordset($data::jsonb) AS d(
        sentence text, positions text[], sense text, lemma text, form text, valid boolean, args jsonb)
), observed AS MATERIALIZED (
    SELECT laplace_text_id(sentence) s, laplace_text_id(sense) f, laplace_text_id(lemma) l,
           laplace_text_id(form) word, valid, args,
           CASE WHEN cardinality(positions)=1 THEN laplace_text_id(positions[1])
                ELSE laplace_compose(array(SELECT laplace_text_id(t) FROM unnest(positions) t)) END idx
    FROM docs
), predicates AS MATERIALIZED (
    SELECT *, laplace_compose(ARRAY[s,laplace_text_id('token positions'),idx]) occurrence FROM observed
), bindings AS MATERIALIZED (
    SELECT occurrence,f,a.number,a.declared,valid AND a.ok grounded,a.ok,
           CASE WHEN a.number IS NULL THEN laplace_text_id(a.role)
                ELSE laplace_compose(ARRAY[f,laplace_text_id(a.number)]) END slot,
           laplace_compose(ARRAY[s,laplace_text_id('token span'),laplace_text_id(a.lo),laplace_text_id(a.hi)]) span,
           laplace_text_id(a.surface) surface
    FROM predicates CROSS JOIN LATERAL jsonb_to_recordset(args)
      AS a(lo text,hi text,role text,number text,surface text,declared boolean,ok boolean)
), expected AS MATERIALIZED (
    SELECT label,laplace_compose(parts) claim,bool_or(ok) required
    FROM (
        SELECT x.* FROM predicates CROSS JOIN LATERAL (VALUES
          ('occurrence',ARRAY[s,laplace_text_id('predicate occurrence'),occurrence],valid),
          ('sense',ARRAY[occurrence,laplace_text_id('sense'),f],valid),
          ('lemma',ARRAY[occurrence,laplace_text_id('lemma'),l],valid),
          ('predicate',ARRAY[occurrence,laplace_text_id('predicate'),word],valid)
        ) x(label,parts,ok)
        UNION ALL SELECT 'role',ARRAY[occurrence,slot,span],grounded FROM bindings
        UNION ALL SELECT 'slot',ARRAY[f,laplace_text_id('argument slot'),slot],declared
            FROM bindings WHERE number IS NOT NULL
        UNION ALL SELECT 'surface',ARRAY[span,laplace_text_id('surface form'),surface],ok FROM bindings
    ) q WHERE array_position(parts,NULL) IS NULL GROUP BY 1,2
), active AS MATERIALIZED (
    SELECT witness FROM laplace_witnesses_named() WHERE name='PropBank'
), support AS MATERIALIZED (
    SELECT DISTINCT claim FROM laplace_attested(ARRAY(SELECT DISTINCT claim FROM expected),false)
    WHERE trunk IN (SELECT witness FROM active)
), paths AS MATERIALIZED (
    SELECT entity,laplace_compose(laplace_parts(path)) recovered
    FROM laplace_paths(ARRAY(SELECT claim FROM expected WHERE required))
)
SELECT label,count(*) FILTER (WHERE required), count(*) FILTER (WHERE NOT required),
       count(*) FILTER (WHERE required AND (u.claim IS NULL OR recovered IS DISTINCT FROM e.claim)),
       count(*) FILTER (WHERE NOT required AND u.claim IS NOT NULL),
       (SELECT count(*) FROM active)
FROM expected e LEFT JOIN support u USING (claim) LEFT JOIN paths p ON p.entity=e.claim
GROUP BY label ORDER BY label;
"""


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frames", type=Path)
    parser.add_argument("names", nargs="*")
    cmd = parser.parse_args()
    files = [cmd.frames / name for name in cmd.names] or sorted(cmd.frames.glob("*.xml"))
    docs = list(annotations(files))
    if not docs:
        raise ValueError("No annotated examples found")
    print(f"{len(files)} inputs, {len(docs)} predicate annotations, "
          f"{sum(len(d['args']) for d in docs)} argument annotations")
    statement = QUERY.replace("$data", literal(json.dumps(docs, separators=(",", ":"))))
    results = sql("BEGIN READ ONLY;\n" + statement + "\nROLLBACK;")
    print("product|required|unsupported|missing or wrong path|false positive|witnesses")
    rows = [line.split("|") for line in results.splitlines() if "|" in line]
    for row in rows:
        print("|".join(row))
    if len(rows) != 7 or any(row[3:] != ["0", "0", "1"] for row in rows):
        raise SystemExit(1)
