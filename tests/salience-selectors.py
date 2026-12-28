#!/usr/bin/env python3
"""Compare salience evidence policies using one installed substrate and real read-only turns."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time


def read_turn(engine, image, prompt, seed):
    start = time.monotonic()
    result = subprocess.run(
        [engine, "turn", "--read", "--receipt-stdout", "--firmware", image,
         "--seed", str(seed), "--", prompt],
        env=dict(os.environ, LAPLACE_TIMES="1"), text=True, encoding="utf-8", capture_output=True)
    duration = time.monotonic() - start
    events = [json.loads(line) for line in result.stdout.splitlines() if line.startswith("{")]
    by_name = {item["event"]: item for item in events}
    if not {"resolve", "realize", "work"} <= by_name.keys():
        raise RuntimeError(f"missing turn events (exit {result.returncode}) {result.stderr[-500:]}")
    resolve, realize, work = (by_name[key] for key in ("resolve", "realize", "work"))
    timing = re.findall(r"contract=SALIENCE(?:_WITH_VARIANTS)? rows=(\d+) elapsed=([\d.]+)ms",
                        result.stderr + "\n" + result.stdout)
    if not timing:
        raise RuntimeError("missing salience probe timers")
    return dict(firmware_id=resolve["firmware_id"], prompt_id=resolve["prompt"],
                exit_code=result.returncode, elapsed_s=duration, work=work,
                answer=realize["text"], disposition=realize["disposition"],
                probes=[dict(rows=int(n), ms=float(ms)) for n, ms in timing],
                roles=[{k: r.get(k) for k in ("id", "offset", "tier", "exact_df", "info_bits",
                        "span_lift", "loss_contrast", "salience", "weight")} for r in resolve["roles"]],
                grounding=[e for e in events if e["event"] == "grounding"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engine", type=Path)
    parser.add_argument("firmware", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--seed", type=int, required=True)
    parser.add_argument("--prompt", action="append", required=True)
    args = parser.parse_args()
    engine = str(args.engine.resolve(strict=True))
    policies = (("all", "off", "off"), ("refusals", "on", "off"), ("structural", "on", "on"))
    with tempfile.TemporaryDirectory() as directory, args.output.open("x", encoding="utf-8") as log:
        root = Path(directory)
        for src in args.firmware.parent.glob("*.firmware"):
            shutil.copyfile(src, root / src.name)
        base = args.firmware.read_text(encoding="utf-8")
        base = re.sub(r"(?m)^[ \t]*loss_exclude_(refused|internal)[ \t]+.*\n", "", base)
        for name, refused, internal in policies:
            block = f"for pull\n  loss_exclude_refused {refused}\n  loss_exclude_internal {internal}\n"
            text, n = re.subn(r"(?m)^for pull[ \t]*\n", block, base)
            if n != 1:
                raise ValueError("expected one pull section")
            (root / f"{name}.firmware").write_text(text, encoding="utf-8")
        # Rotate first policy to avoid always charging first-use reads to the same one.
        for i, prompt in enumerate(args.prompt):
            start = i % len(policies)
            for name, _, _ in policies[start:] + policies[:start]:
                result = read_turn(engine, str(root / f"{name}.firmware"), prompt, args.seed)
                row = dict(policy=name, prompt=prompt, seed=args.seed, **result)
                print(json.dumps(row, ensure_ascii=False), file=log, flush=True)
                print(i + 1, name, result["probes"][0]["ms"], result["disposition"].split(":")[0], flush=True)


if __name__ == "__main__":
    main()
