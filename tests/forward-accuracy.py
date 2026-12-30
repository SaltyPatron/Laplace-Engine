"""Read-only forward evaluation. Keep every receipt, including truncations and errors."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import string
import re
import subprocess
import time


def normalize(text):
    """English QA exact match after case, punctuation, article and space normalization."""
    words = text.lower().translate(str.maketrans("", "", string.punctuation))
    return " ".join(re.sub(r"\b(a|an|the)\b", " ", words).split())


def evaluate(case, events):
    def one(kind):
        event, = [e for e in events if e["event"] == kind]
        return event

    envelope = one("envelope")
    if envelope["preset"] != case["preset"]:
        raise ValueError("envelope mismatch")
    work = one("work")
    row = dict(case, work=work)
    operands = [e for e in events if e["event"] == "polar_operands"]
    if operands:
        row["operands"] = operands
    if work["truncated"] or work["exhausted_reason"]:
        return dict(row, outcome="truncated", partial=[e.get("text") for e in events if e["event"] == "realize"])
    result = one("realize")
    text = result["text"]
    row.update(text=text, decision=result["decision_id"], firmware=result["firmware_id"],
               disposition=result["disposition"])
    expected = case["expected"]
    if result["disposition"].startswith("abstained:") and not text:
        outcome = "abstained"
    elif not result["disposition"].startswith("complete:") or not text:
        outcome = "invalid"
    elif expected in ("yes", "no", "unsupported"):
        polar = one("polar")
        row["claim"] = polar.get("claim")
        outcome = polar["verdict"]
        if outcome not in ("yes", "no") or not row["claim"] or not int(row["claim"], 16):
            outcome = "invalid"
    elif expected == "observe":
        outcome = next((e["verdict"] for e in events if e["event"] == "polar"), "answered")
    elif expected == "normalized":
        guess = normalize(text)
        outcome = "normalized" if guess and guess in map(normalize, case["aliases"]) else "other"
    else:
        outcome = "exact" if text == case.get("answer") else "other"
    return dict(row, outcome=outcome)


def score(row):
    """Score labelled items only. Failure to finish is never a correct answer."""
    outcome = row["outcome"]
    if row["expected"] == "observe":
        return None
    if row["expected"] == "unsupported":
        # A guard against unsupported affirmation, not a gold negative answer.
        return "false_positive" if outcome == "yes" else "control"
    gold = "abstained" if row["expected"] == "abstain" else row["expected"]
    return "correct" if outcome == gold else "miss"


def run(engine, seed, out, item):
    number, case = item
    path = out / f"{number:04d}.jsonl"
    cmd = [str(engine), "turn", "--read", "--seed", str(seed), "--envelope",
           case["preset"], "--receipt-stdout", "--", case["prompt"]]
    start = time.monotonic()
    try:
        p = subprocess.run(cmd, capture_output=True)
        path.write_bytes(p.stdout)
        if p.stderr:
            path.with_suffix(".stderr").write_bytes(p.stderr)
        p.check_returncode()
        row = evaluate(case, [json.loads(line) for line in p.stdout.splitlines()])
    except (OSError, subprocess.SubprocessError, KeyError, ValueError, TypeError) as exc:
        row = dict(case, outcome="error", error=str(exc))
    return dict(row, score=score(row), elapsed_ms=round(1000 * (time.monotonic() - start)), receipt=path.name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=Path, required=True)
    parser.add_argument("--cases", type=Path, default=Path(__file__).parent / "fixtures/forward-accuracy.jsonl")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--seed", type=int, default=0)
    args = parser.parse_args()
    cases = [json.loads(line) for line in args.cases.read_text(encoding="utf-8").splitlines() if line.strip()]
    if not cases or any(c["expected"] not in ("yes", "no", "exact", "abstain", "unsupported", "normalized", "observe")
                        or (c["expected"] == "normalized" and not c["aliases"])
                        or (c["expected"] == "exact" and not c["answer"]) for c in cases):
        parser.error("missing cases or invalid labels")
    engine = args.engine.resolve(strict=True)
    where = json.loads(subprocess.check_output([str(engine), "--where"]))
    args.out.mkdir(parents=True, exist_ok=False)
    metadata = dict(seed=args.seed, jobs=args.jobs, where=where,
                    cases_sha256=hashlib.sha256(args.cases.read_bytes()).hexdigest(),
                    engine_sha256=hashlib.sha256(engine.read_bytes()).hexdigest())
    (args.out / "environment.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    counts = Counter()
    scores = Counter()
    with ThreadPoolExecutor(args.jobs) as pool, (args.out / "results.jsonl").open("w", encoding="utf-8") as results:
        for row in pool.map(lambda item: run(engine, args.seed, args.out, item), enumerate(cases, 1)):
            print(json.dumps(row, ensure_ascii=False), file=results, flush=True)
            scores[row["score"]] += 1
            counts[row["preset"], row["expected"], row["outcome"]] += 1
    for key, n in sorted(counts.items()):
        print(*key, n)
    summary = dict(total=len(cases), labelled=scores["correct"] + scores["miss"],
                   correct=scores["correct"], unsupported_affirmations=scores["false_positive"],
                   controls=scores["false_positive"] + scores["control"],
                   breakdown=[dict(preset=p, expected=e, outcome=o, count=n)
                              for (p, e, o), n in sorted(counts.items())])
    print(f'{summary["correct"]}/{summary["labelled"]} labelled correct, '
          f'{summary["unsupported_affirmations"]}/{summary["controls"]} controls affirmed')
    (args.out / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    return int(any(k[-1] in ("error", "invalid") for k in counts))


if __name__ == "__main__":
    raise SystemExit(main())
