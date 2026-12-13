"""Exercise the real CLI and independently inspect its evidence in a populated DB.

Usage: python tests/live-forward-evidence.py ENGINE CONNINFO OUTPUT_DIR PROMPT ...
Use libpq authentication outside CONNINFO. Requires auto_explain preloaded and
permission to set its session parameters. Traces contain the supplied prompts.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def run(args, options="", sql=None):
    env = dict(os.environ, PGCLIENTENCODING="UTF8",
               PGOPTIONS="-c default_transaction_read_only=on " + options)
    result = subprocess.run(args, env=env, input=sql, capture_output=True,
                            encoding="utf-8", timeout=90)
    if result.returncode:
        raise RuntimeError(result.stderr or result.stdout)
    return result


def inspect(conn, entity):
    if not re.fullmatch("[0-9a-f]{32}", entity):
        raise ValueError(entity)
    sql = f"""
    SELECT json_build_object(
        'id',p.entity::text,'mask',p.mask,'tier',p.tier,
        'parts',laplace_parts(p.path)::text[],
        'labels',ARRAY(SELECT left(content,120)
                       FROM laplace_labels(laplace_parts(p.path)) ORDER BY i),
        'recomposes',laplace_compose(laplace_parts(p.path))=p.entity,
        'witnesses',(SELECT json_agg(json_build_object(
          'id',a.witness::text,'games',a.games,'score',a.score))
          FROM attestation a WHERE a.claim=p.entity AND a.witness<>a.claim),
        'matches',(SELECT matches FROM consensus WHERE claim=p.entity))
    FROM physicality p WHERE p.entity='{entity}'::blake3;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    return [json.loads(line) for line in result.stdout.splitlines()]


def audit(engine, conn, folder, prompt):
    folder.mkdir(parents=True, exist_ok=False)
    receipt = folder / "receipt.jsonl"
    start = time.perf_counter()
    result = run([engine, "turn", "-d", conn, "--read", "--session", folder.name,
                  "--receipt", str(receipt), "--", prompt],
                 "-c auto_explain.log_min_duration=0 -c auto_explain.log_level=warning "
                 "-c auto_explain.log_buffers=on -c auto_explain.log_analyze=on "
                 "-c auto_explain.log_timing=off -c auto_explain.log_parameter_max_length=0")
    elapsed = time.perf_counter() - start
    (folder / "plan.txt").write_text(result.stderr, encoding="utf-8")
    (folder / "trace.txt").write_text(result.stdout, encoding="utf-8")
    scans = re.findall(r"Function Scan on (laplace_\w+)", result.stderr)
    events = [json.loads(s) for s in receipt.read_text(encoding="utf-8").splitlines()]
    if not scans or not any(e.get("witnessed") is False for e in events):
        raise RuntimeError("Missing PostgreSQL execution plans or read-only receipt")
    rows = {}
    errors = []
    for step in (e for e in events if e["event"] == "step"):
        if "claim_id" not in step:
            raise RuntimeError("Engine does not report claim provenance")
        if step.get("trajectory_votes", 0) >= 2:
            if not step.get("trajectory_first") or not step.get("trajectory_second") or (
                    step["trajectory_first"] == step["trajectory_second"]):
                errors.append("missing or duplicate trajectory evidence")
        for key in ("claim_id", "navigation_claim", "trajectory_first", "trajectory_second"):
            entity = step.get(key)
            if not entity:
                continue
            if entity not in rows:
                rows[entity] = inspect(conn, entity)
            paths = rows[entity]
            if not paths or not all(p["recomposes"] for p in paths):
                errors.append(f"{key} {entity} missing or failed ordered composition")
            if key == "claim_id" and not any(p["witnesses"] and p["matches"] for p in paths):
                errors.append(f"no testimony or standing for {entity}")
            if key != "navigation_claim" and not any(step["id"] in p["parts"] for p in paths):
                errors.append(f"{key} {entity} does not contain selected ID")
    answer = next(e for e in events if e["event"] == "realize")
    report = dict(prompt=prompt, answer=answer["text"], disposition=answer["disposition"],
                  elapsed_seconds=elapsed, scans=scans, evidence=rows, errors=errors)
    (folder / "evidence.json").write_text(json.dumps(report, indent=2, ensure_ascii=False),
                                          encoding="utf-8")
    print(prompt, repr(answer["text"]), round(elapsed, 3), len(scans), errors, flush=True)
    return len(errors)


if __name__ == "__main__":
    if len(sys.argv) < 5:
        raise SystemExit(__doc__)
    executable, database, root, *prompts = sys.argv[1:]
    failures = sum(audit(executable, database, Path(root) / f"forward-{i}", prompt)
                   for i, prompt in enumerate(prompts))
    sys.exit(bool(failures))
