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

for option in ("--reaad", "--session", "-d"):
    result = run("turn", "--as", "test", option)
    if (result.returncode != 2 or result.stdout
            or f"unknown or incomplete option {option}" not in result.stderr):
        raise SystemExit(f"option entered turn execution: {result!r}")
