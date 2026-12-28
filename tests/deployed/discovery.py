"""Transfer a correction between unseen XML documents using real parser outcomes."""
import json
import re
import sys
import xml.etree.ElementTree as xml
from pathlib import Path

from check import Fixture


def valid(source):
    try:
        xml.fromstring(source)
        return True
    except xml.ParseError:
        return False


def main():
    with Fixture("discovery") as fx:
        witness = fx.witness("parser")
        fx.forget()
        policies = Path(__file__).resolve().parents[2] / "firmware"
        source = fx.scratch / "observation"
        verifier = fx.scratch / "measure.py"
        verifier.write_text("import sys, xml.etree.ElementTree as xml\n"
                            "xml.parse(sys.argv[1])\n", encoding="utf-8")
        command = f'"{Path(sys.executable).as_posix()}" -I -B "{verifier.as_posix()}" "{{file}}"'

        def publish(states):
            f = fx.scratch / "parser.statement"
            f.write_text("".join(f"{s}\tparsed by\tElementTree\t{int(valid(s))}\n" for s in states),
                         encoding="utf-8", newline="\n")
            output = fx.run("witness", "--as", witness, "--class", "DerivedCalculation", f).stdout
            match = re.search(r"^  its ID, the witness\s+([0-9a-f]{32})$", output, re.M)
            assert match, output
            return match[1]

        def run(scope, text, check=False, paths=False, ordinary=False):
            policy = "discovery-paths.firmware" if paths else "discovery.firmware"
            if ordinary:
                policy = "program.firmware"
            source.write_bytes(text.encode("utf-8"))
            args = ["turn", "--read", "--files", "--receipt-stdout", "--witness-ids",
                    ",".join(scope), "--firmware", policies / policy]
            if check:
                args.extend(["--verify-cmd", command])
            output = fx.run(*args, "--", source).stdout
            assert source.read_bytes() == text.encode("utf-8")
            events = [json.loads(line) for line in output.splitlines()]
            if check:
                return events[:-1], events[-1]
            assert events[-1]["event"] == "work" and not events[-1]["truncated"]
            return tuple(next(e for e in events if e["event"] == name)
                         for name in ("discovery", "realize"))

        states = [f"<cell>&{entity};</{end}>" for entity in ("bogus", "amp") for end in ("old", "cell")]
        assert list(map(valid, states)) == [False, False, False, True]
        losses = publish(states[:-1])
        gap, answer = run([losses], states[0])
        assert not answer["text"] and not gap["contrast"]["positive"]
        assert gap["plan"]["candidate"]["text"] == states[-1]
        win = publish(states[-1:])
        scope = [losses, win]
        solved, answer = run(scope, states[0])
        assert answer["text"] == states[-1] and solved["plan"]["candidate"]["status"] == "measured"
        assert solved["contrast"]["necessary_count"] == 2
        assert run(scope, states[0], ordinary=True)[1]["text"] == states[-1]
        assert run([losses], states[0])[0] == gap

        # A literal closing tag and an occurrence bound to the opening tag
        # fit the old observations equally well. Only testing can decide.
        new = "<ledger>&bogus;</old>"
        plan, answer = run(scope, new)
        assert plan["plan"]["tied"] and not answer["text"]
        assert run(scope[::-1], new)[0] == plan
        rounds, result = run(scope, new, check=True)
        assert [e["origin"] for e in rounds[:3]] == ["input", "transfer", "bind_occurrence"]
        assert [e["outcome"] for e in rounds[:3]] == ["negative", "negative", "positive"]
        assert all(e["origin"] == "control" for e in rounds[3:])
        assert rounds[-1]["contrast"]["necessary_count"] == 2
        assert result["verified"] and result["accepted_text"] == "<ledger>&amp;</ledger>"
        assert result["accepted_id"] == rounds[2]["id"]
        assert run(scope, new, check=True, ordinary=True)[1]["accepted_id"] == result["accepted_id"]
        assert run(scope, new)[0] == plan  # read-only measurements did not leak
        assert run(scope, "unrelated")[0]["plan"]["candidate"] is None

        paths = json.loads(fx.run("contrast", "--paths", "--witness-ids", ",".join(scope),
                                   "--relation", "parsed by", "--object", "ElementTree").stdout)
        observed = {s["id"]: s["children"] for s in paths["states"]}
        first = rounds[0]["contrast"]["states"]
        assert not any(s["id"] in observed for s in first)
        target = solved["plan"]["candidate"]["id"]
        for state in paths["states"]:
            selected, realized = run(scope, ",".join(state["children"]), paths=True)
            assert selected["observed_input"]
            assert realized["text"] == ",".join(observed[target])
        invalid, answer = run(scope, "invalid", paths=True)
        assert not answer["text"] and invalid["plan"]["gap"] == "unresolved_projection"
    print("Verified missing state, transfer, rebinding, controls, scope and ordered child trajectories.")


if __name__ == "__main__":
    main()
