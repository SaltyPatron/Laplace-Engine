"""Check conversational chess through separate CLI processes on a populated substrate.

--write-session witnesses one opening turn. Further probes are read-only.
"""
import argparse
import json
import subprocess
import uuid


def turn(cli, session, prompt, write=False):
    args = [cli, "turn", "--session", session, "--receipt-stdout"]
    if not write:
        args.append("--read")
    result = subprocess.run([*args, prompt], capture_output=True, encoding="utf-8", timeout=180)
    if result.returncode:
        raise RuntimeError(result.stderr or result.stdout)
    events = {e["event"]: e for e in map(json.loads, result.stdout.splitlines())}
    if events["work"]["truncated"] or bool(events["witness"]["witnessed"]) != write:
        raise AssertionError(events)
    print(prompt, events["realize"]["disposition"], events.get("chess"))
    return events


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli")
    parser.add_argument("--write-session", action="store_true")
    args = parser.parse_args()
    session = "chess-dialogue-" + uuid.uuid4().hex
    print("Session", session, flush=True)
    opening = turn(args.cli, session, "Pawn to E4", args.write_session)
    first = opening["chess"]
    assert first["user_uci"] == "e2e4" and first["reply_uci"] and not first["recovered"]
    assert opening["resolve"]["turns_before"] == 0
    assert opening["realize"]["disposition"] == "answered: chess_ooda"
    if args.write_session:
        follow = turn(args.cli, session, "Caballo a f3")
        second = follow["chess"]
        assert second["recovered"] and second["before"] == first["position"]
        assert second["user_uci"] == "g1f3" and second["reply_uci"]
        assert follow["resolve"]["turns_before"] == 1 and follow["history"]["rebuilt"] == 2
        assert follow["realize"]["disposition"] == "answered: chess_ooda"
    other = turn(args.cli, "stateless", "Peón a E4")["chess"]
    assert not other["recovered"] and other["before"] == first["before"]
    assert other["user_uci"] == first["user_uci"]
    unsupported = turn(args.cli, session, "dog e4")
    assert "chess" not in unsupported and "chess" not in unsupported["realize"]["disposition"]


if __name__ == "__main__":
    main()
