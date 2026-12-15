"""Exercise the real CLI and independently inspect its evidence in a populated DB.

Usage: python tests/live-forward-evidence.py ENGINE CONNINFO OUTPUT_DIR PROMPT ...
       python tests/live-forward-evidence.py --salience ENGINE CONNINFO PROMPT ...
Use libpq authentication outside CONNINFO. Requires auto_explain preloaded and
permission to set its session parameters except in --salience mode.
Traces contain the supplied prompts.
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


def check_salience(conn, prompt, events):
    """Derive positions from the original UTF-8, independently of the CLI's keys."""
    resolution, = (e for e in events if e["event"] == "resolve")
    if resolution["scoped"]:
        raise ValueError("An unscoped reference cannot validate a scoped receipt")
    raw = prompt.encode("utf-8")
    sql = f"""
    WITH segments AS (
      SELECT row_number() OVER (ORDER BY i) AS pos, segment, id
      FROM laplace_segments(convert_from(decode('{raw.hex()}','hex'),'UTF8'))
    )
    SELECT json_build_object('id',s.id::text,'segment',p.segment,'df',s.df,
        'info_bits',s.info_bits,'span_lift',s.span_lift,
        'loss_contrast',s.loss_contrast,'salience',s.salience)
    FROM laplace_salience(ARRAY(SELECT id FROM segments ORDER BY pos), '{{}}'::blake3[]) s
    JOIN segments p ON p.pos=s.ord AND p.id=s.id ORDER BY s.ord;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn],
                 "-c extra_float_digits=3", sql)
    expected = [json.loads(line) for line in result.stdout.splitlines()]
    if not expected or "".join(row["segment"] for row in expected) != prompt:
        raise ValueError("Server segment readback did not reconstruct the prompt")
    roles = resolution["roles"]
    if len(roles) != len(expected):
        raise ValueError(f"Expected {len(expected)} occurrences, received {len(roles)}")
    offset = 0
    errors = []
    for i, (role, row) in enumerate(zip(roles, expected)):
        length = len(row["segment"].encode("utf-8"))
        target = dict(index=i, offset=offset, length=length, id=row["id"],
                      span_lift=row["span_lift"], loss_contrast=row["loss_contrast"])
        # Missing entities retain their unknown obligation. Separators have
        # zero weight and no role, even when their index posting is large.
        if row["df"] or role.get("alternative_id") or row["salience"] == 0:
            target["salience"] = row["salience"]
        if row["salience"] > 0:
            target["info_bits"] = row["info_bits"]
        for key, value in target.items():
            if role.get(key) != value:
                errors.append(f"occurrence {i} {key}: expected {value}, received {role.get(key)}")
        offset += length
    return errors


def salience_turn(engine, conn, prompt):
    result = run([engine, "turn", "-d", conn, "--read", "--as", "transfer-check",
                  "--session", "stateless", "--seed", "1", "--receipt-stdout", "--", prompt])
    events = [json.loads(line) for line in result.stdout.splitlines()]
    witness, = (e for e in events if e["event"] == "witness")
    work, = (e for e in events if e["event"] == "work")
    if witness["witnessed"] or work["truncated"]:
        raise RuntimeError("Expected a read-only turn without truncation")
    errors = check_salience(conn, prompt, events)
    resolution, = (e for e in events if e["event"] == "resolve")
    answer, = (e for e in events if e["event"] == "realize")
    print(json.dumps(dict(prompt=resolution["prompt"], positions=len(resolution["roles"]),
                          decision=answer["decision_id"], disposition=answer["disposition"],
                          probes=work["db_probes"], errors=errors)), flush=True)
    return len(errors)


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
    errors = check_salience(conn, prompt, events)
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
    import argparse, shutil, tempfile

    def discover_engine():
        return shutil.which("laplace") or "laplace"

    def discover_conn(exe, config_file=None, db_override=None):
        cmd = [exe]
        if config_file:
            cmd += ["--config", config_file]
        if db_override:
            cmd += ["-d", db_override]
        cmd += ["--where"]
        info = json.loads(subprocess.check_output(cmd, text=True, timeout=15))
        host = info.get("database_host") or "127.0.0.1"
        db = db_override or info.get("database") or "laplace"
        role = info.get("database_role") or "laplace"
        return f"host={host} dbname={db} user={role}", info.get("work") or tempfile.gettempdir()

    # Keep legacy positional modes (4+ args with executable + conninfo) 100% compatible.
    if len(sys.argv) >= 5 and not sys.argv[1].startswith("-") and ("=" in sys.argv[2] or "://" in sys.argv[2]):
        executable, database, root, *prompts = sys.argv[1:]
        failures = sum(audit(executable, database, Path(root) / f"forward-{i}", prompt)
                       for i, prompt in enumerate(prompts))
        sys.exit(bool(failures))
    if len(sys.argv) >= 5 and sys.argv[1] == "--salience" and not sys.argv[2].startswith("-") and ("=" in sys.argv[3] or "://" in sys.argv[3]):
        executable, database, *prompts = sys.argv[2:]
        sys.exit(bool(sum(salience_turn(executable, database, p) for p in prompts)))

    parser = argparse.ArgumentParser(description="Exercise the real CLI and independently inspect its evidence in a populated DB.")
    parser.add_argument("--engine", default=None, help="Path to laplace executable (default: discover from PATH)")
    parser.add_argument("--config", "-C", default=None, help="Explicit configuration file")
    parser.add_argument("-d", "--database", default=None, help="Database name or libpq conninfo (default: active config)")
    parser.add_argument("--out", default=None, help="Output directory for evidence reports")
    parser.add_argument("--salience", action="store_true", help="Run salience-only verification")
    parser.add_argument("prompts", nargs="+", help="One or more prompts to verify")
    args = parser.parse_args()

    executable = args.engine or discover_engine()
    if args.database and ("=" in args.database or "://" in args.database):
        database, work = args.database, tempfile.gettempdir()
    else:
        database, work = discover_conn(executable, args.config, args.database)
    if args.salience:
        sys.exit(bool(sum(salience_turn(executable, database, p) for p in args.prompts)))
    out_root = Path(args.out) if args.out else Path(work) / f"logs/live-forward-{int(time.time())}"
    failures = sum(audit(executable, database, out_root / f"forward-{i}", prompt)
                   for i, prompt in enumerate(args.prompts))
    sys.exit(bool(failures))
