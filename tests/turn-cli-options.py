"""Help and malformed turn options must never enter the forward program."""
import os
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

for option in ("--reaad", "--session", "-d", "--witness-ids"):
    result = run("turn", "--as", "test", option)
    if (result.returncode != 2 or result.stdout
            or f"unknown or incomplete option {option}" not in result.stderr):
        raise SystemExit(f"option entered turn execution: {result!r}")

if "--witness-ids" not in usage.stdout:
    raise SystemExit("turn help omitted the witness selector")

wid = "abcdef0123456789" * 2
for ids in ("", "a", "z"*32, wid+",", ","+wid, wid+";"+wid, wid+","+wid.upper()):
    result = run("turn", "--read", "--witness-ids", ids, "test")
    if result.returncode != 2 or "distinct 32-digit" not in result.stderr:
        raise SystemExit(f"malformed scope entered turn: {result!r}")

for options in ([], ["--read", "--write"], ["--read", "--code-file", "unused"]):
    result = run("turn", *options, "--witness-ids", wid, "test")
    if result.returncode != 2 or "--read turns only" not in result.stderr:
        raise SystemExit(f"scope applied to a non-reading operation: {result!r}")
