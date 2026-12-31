"""Run and audit matched, read-only premise reasoning checks. Keep public tests separate."""
import argparse
from collections import Counter
import csv
from hashlib import sha256
import json
from math import ceil
from pathlib import Path
import runpy
import subprocess
import sys

HERE = Path(__file__).resolve().parent
RUNNER = HERE / "forward-accuracy.py"
QA = runpy.run_path(str(RUNNER))
SUITES = ("workplace-transfer", "workplace-development")


def read_rows(path):
    return [json.loads(line) for line in path.read_bytes().splitlines() if line.strip()]


def load_run(folder, source, cases):
    meta = json.loads((folder / "environment.json").read_bytes())
    if meta["cases_sha256"] != sha256(source.read_bytes()).hexdigest():
        raise ValueError(f"{folder} input digest changed")
    results = read_rows(folder / "results.jsonl")
    if len(results) != len(cases):
        raise ValueError(f"{folder} expected {len(cases)} receipts, got {len(results)}")
    for i, (case, row) in enumerate(zip(cases, results), 1):
        path = folder / f"{i:04d}.jsonl"
        if row["receipt"] != path.name or any(row[k] != v for k, v in case.items()):
            raise ValueError(f"{path} case mismatch")
        # Transport failures remain in the denominator even with no parseable receipt.
        row["receipt"] = f"{folder.name}/{path.name}"
        if row["outcome"] == "error":
            if row["score"] != "miss":
                raise ValueError(f"{path} error credited")
            continue
        events = read_rows(path)
        audited = QA["evaluate"](case, events)
        if QA["score"](audited) != row["score"] or any(row[k] != v for k, v in audited.items()):
            raise ValueError(f"{path} result disagrees with receipt")
        resolved = [e for e in events if e["event"] == "resolve"]
        if resolved:
            observation, = resolved
            if observation["turns_before"] or observation["stored_messages"]:
                raise ValueError(f"{path} unexpected session context")
            row["prompt_id"] = observation["prompt"]
        elif row["outcome"] != "truncated":
            raise ValueError(f"{path} missing prompt identity")
        witnesses = [e["witnessed"] for e in events if e["event"] == "witness"]
        if any(witnesses) or (row["outcome"] != "truncated" and witnesses != [False]):
            raise ValueError(f"{path} missing or invalid read-only witness record")
        paths = [e for e in events if e["event"] == "location_path"]
        if paths:
            binding, = [e for e in events if e["event"] == "binding"]
            for event in paths:
                clauses = event["clauses"]
                if (not clauses or len(clauses) != len(set(clauses)) or min(clauses) < 0 or
                        max(clauses) >= binding["clauses"] - 1 or len(clauses) > row["work"]["hops"]):
                    raise ValueError(f"{path} invalid premise path")
            row["paths"] = [p["clauses"] for p in paths]
    return meta, results


def metrics(rows):
    exact = [r for r in rows if r["expected"] == "exact"]
    controls = [r for r in rows if r["expected"] == "abstain"]
    durations = sorted(r["elapsed_ms"] for r in rows)
    work = [r["work"] for r in rows if "work" in r]
    return dict(total=len(rows), correct=sum(r["score"] == "correct" for r in rows),
                supported=len(exact), exact=sum(r["outcome"] == "exact" for r in exact),
                controls=len(controls), rejected=sum(r["outcome"] == "abstained" for r in controls),
                misses=dict(Counter(r.get("disposition", r["outcome"]) for r in rows if r["score"] == "miss")),
                p95_elapsed_ms=durations[ceil(.95 * len(durations)) - 1] if durations else None,
                probes=sum(w["db_probes"] for w in work), rows_scanned=sum(w["rows_scanned"] for w in work),
                outcomes=dict(Counter(r["outcome"] for r in rows)))


def compare(out, sources):
    metadata = {}
    reports, records = {}, []
    signatures, firmware, seen = set(), set(), set()
    engines = {}
    for suite, source in sources.items():
        cases = read_rows(source)
        if not cases or any(c["expected"] not in ("exact", "abstain") for c in cases):
            raise ValueError(f"{source} requires exact or abstain labels")
        for case in cases:
            if case["prompt"] in seen:
                raise ValueError(f"Duplicate prompt in {source}")
            seen.add(case["prompt"])
        runs = {}
        for version in ("before", "after"):
            name = f"{suite}-{version}"
            meta, rows = load_run(out / name, source, cases)
            db = meta["where"]
            signatures.add((db["database_host"], db["database"], db["database_role"],
                            meta["jobs"], meta["seed"], db["resolved"]["firmware"]))
            if engines.setdefault(version, meta["engine_sha256"]) != meta["engine_sha256"]:
                raise ValueError(f"Engine changed during {version} run")
            firmware.update(r["firmware"] for r in rows if "firmware" in r)
            metadata[name] = meta["cases_sha256"]
            runs[version] = rows
        report = {v: metrics(rows) for v, rows in runs.items()}
        categories = sorted({c["category"] for c in cases})
        report["categories"] = {
            cat: {v: metrics([r for r in rows if r["category"] == cat]) for v, rows in runs.items()}
            for cat in categories
        }
        if suite == "gsm8k":
            regression = (HERE / "forward/test_live_regressions.c").read_text(encoding="utf-8")
            overlap = {i for i, case in enumerate(cases) if case["prompt"] in regression}
            report["in_native_regressions"] = sorted(i + 1 for i in overlap)
            report["excluding_literal_matches"] = {
                v: metrics([row for i, row in enumerate(rows) if i not in overlap])
                for v, rows in runs.items()
            }
        changes = Counter()
        for index, case in enumerate(cases):
            ids = {rows[index]["prompt_id"] for rows in runs.values() if "prompt_id" in rows[index]}
            if len(ids) > 1:
                raise ValueError(f"{suite} item {index + 1} resolved to different prompt identities")
            record = dict(suite=suite, number=index + 1, category=case["category"], prompt=case["prompt"],
                          prompt_id=next(iter(ids), ""), expected=case["expected"], answer=case.get("answer", ""))
            for version, rows in runs.items():
                result = rows[index]
                for key in ("text", "outcome", "score", "receipt", "elapsed_ms", "disposition", "error"):
                    record[f"{version}_{key}"] = result.get(key, "")
                for field in ("hops", "db_probes", "rows_scanned", "pg_heap_visited", "pg_exact_pages"):
                    record[f"{version}_{field}"] = result.get("work", {}).get(field, "")
            record["after_paths"] = json.dumps(runs["after"][index].get("paths", []))
            was = record["before_score"] == "correct"
            now = record["after_score"] == "correct"
            change = "kept" if was and now else "regressed" if was else "fixed" if now else "missed"
            changes[change] += 1
            record["change"] = change
            records.append(record)
        report["changes"] = dict(changes)
        reports[suite] = report
        print(suite, *(f"{v} {report[v]['correct']}/{len(cases)}" for v in runs), dict(changes))
    if len(signatures) != 1 or len(firmware) != 1:
        raise ValueError("Runs differ in database, seed, concurrency or firmware")
    host, database, _, jobs, seed, _ = signatures.pop()
    summary = dict(host=host, database=database, jobs=jobs, seed=seed, firmware=firmware.pop(),
                   engines=engines, inputs=metadata, suites=reports)
    (out / "metrics.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    with (out / "comparison.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(records[0]))
        writer.writeheader()
        writer.writerows(records)
    # A completed comparison with regressions is distinct from an invalid audit.
    for record in records:
        if record["change"] == "regressed" or any(
            record[v + "_outcome"] in ("invalid", "error", "truncated") for v in ("before", "after")
        ):
            return 3
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", type=Path)
    parser.add_argument("--after", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--gsm8k", type=Path, help="Converted GSM8K cases to compare separately")
    parser.add_argument("--report-only", action="store_true", help="Re-score existing runs from raw receipts")
    args = parser.parse_args()
    sources = {s: HERE / "fixtures" / (s + ".jsonl") for s in SUITES}
    if args.gsm8k:
        sources["gsm8k"] = args.gsm8k
    if not args.report_only:
        if not args.before or not args.after or args.jobs < 1:
            parser.error("Provide --before and --after executables and a positive job count")
        args.out.mkdir(parents=True, exist_ok=False)
        for suite, source in sources.items():
            for version, engine in (("before", args.before), ("after", args.after)):
                folder = args.out / f"{suite}-{version}"
                run = subprocess.run([sys.executable, str(RUNNER), "--engine", str(engine),
                                      "--cases", str(source), "--out", str(folder),
                                      "--jobs", str(args.jobs), "--seed", "0"])
                if run.returncode and not (folder / "summary.json").exists():
                    run.check_returncode()
    return compare(args.out, sources)


if __name__ == "__main__":
    raise SystemExit(main())
