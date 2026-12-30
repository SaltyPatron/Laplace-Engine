"""Help and malformed turn options must never enter the forward program."""
import os
from pathlib import Path
import subprocess
import sys


def run(*args):
    return subprocess.run(
        [sys.argv[1], *args], capture_output=True, text=True, timeout=10,
        env={**os.environ, "LAPLACE_CONNINFO": "invalid_connection_option=1"},
    )


usage = run("help", "turn")
alias = run("turn", "--help")
if (usage.returncode or alias.returncode or not usage.stdout.startswith("laplace turn ")
        or alias.stdout != usage.stdout or alias.stderr):
    raise SystemExit(f"turn help mismatch: {usage!r}, {alias!r}")

for option in ("--reaad", "--session", "-d", "--witness-ids", "--watch-ids", "--envelope"):
    result = run("turn", "--as", "test", option)
    if (result.returncode != 2 or result.stdout
            or f"unknown or incomplete option {option}" not in result.stderr):
        raise SystemExit(f"option entered turn execution: {result!r}")

if "--witness-ids" not in usage.stdout or "--watch-ids" not in usage.stdout or "--envelope" not in usage.stdout:
    raise SystemExit("turn help omitted a read-only selector")

for options in (["--envelope", "invalid"], ["--envelope", "deep", "--unbounded"]):
    result = run("turn", "--read", *options, "test")
    if result.returncode != 2 or result.stdout or "--envelope" not in result.stderr:
        raise SystemExit(f"invalid envelope entered turn: {result!r}")

wid = "abcdef0123456789" * 2
for options in ([], ["--read"], ["--receipt-stdout"], ["--read", "--receipt-stdout", "--write"]):
    result = run("turn", *options, "--watch-ids", wid, "test")
    if result.returncode != 2 or "read-only turn with a receipt" not in result.stderr:
        raise SystemExit(f"invalid watch entered turn: {result!r}")
wide = ",".join(f"{i:032x}" for i in range(257))
# Watch entries never index a prompt bitset. A valid long list reaches the
# connection check, but a duplicate or malformed suffix still fails parsing.
valid = run("turn", "--read", "--receipt-stdout", "--watch-ids", wide, "test")
if valid.returncode != 1 or "invalid_connection_option" not in valid.stderr:
    raise SystemExit(f"valid watch list did not reach the connection check: {valid.stderr}")
for ids in ("", "z"*32, wid+","+wid.upper(), wide+","+("0"*32), wide+","+"z"*32):
    result = run("turn", "--read", "--receipt-stdout", "--watch-ids", ids, "test")
    if result.returncode != 2 or "distinct 32-digit" not in result.stderr:
        raise SystemExit(f"malformed watch entered turn: {result!r}")

for ids in ("", "a", "z"*32, wid+",", ","+wid, wid+";"+wid, wid+","+wid.upper()):
    result = run("turn", "--read", "--witness-ids", ids, "test")
    if result.returncode != 2 or "distinct 32-digit" not in result.stderr:
        raise SystemExit(f"malformed scope entered turn: {result!r}")

source = Path(__file__).with_name("turn-probe-budget.c")
for options in ([], ["--read", "--write"], ["--code-file", str(source)],
                ["--read", "--write", "--code-file", str(source)]):
    result = run("turn", *options, "--witness-ids", wid, "test")
    if result.returncode != 2 or "--read turns only" not in result.stderr:
        raise SystemExit(f"scope applied to a non-reading operation: {result!r}")

# A read-only repair may select witnesses. The unavailable database must
# stop it before verification, without silently substituting global evidence.
before = source.read_bytes()
result = run("turn", "--read", "--code-file", str(source), "--lang", "c",
             "--verify-cmd", "icx -fsyntax-only {file}", "--witness-ids", wid, "test")
if (result.returncode != 2 or "cannot open OODA evidence database" not in result.stdout + result.stderr
        or source.read_bytes() != before):
    raise SystemExit(f"scoped repair failed to reject unavailable evidence: {result!r}")
