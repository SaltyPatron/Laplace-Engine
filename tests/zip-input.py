"""Exercise actual pair selection, keyed reference resolution and stream integrity, without publishing."""
import argparse
from collections import Counter
import os
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import zipfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engine", type=Path)
    parser.add_argument("--recipes", type=Path, default=Path(__file__).resolve().parents[1] / "recipes")
    args = parser.parse_args()
    with TemporaryDirectory(prefix="laplace-zip-") as scratch:
        base = Path(scratch)
        folder = base / "OpenSubtitles"
        folder.mkdir()
        work = base / "work"
        work.mkdir()
        progress = work / "events.jsonl"
        env = dict(os.environ, LAPLACE_INGEST_PROGRESS_PATH=str(progress),
                   LAPLACE_RECIPES=str(args.recipes.resolve()), LAPLACE_DATA=str(base),
                   LAPLACE_WORK=str(work), LAPLACE_INGEST_ONE="1")

        def run(*, plan=False, error=None, workers=2):
            result = subprocess.run([str(args.engine.resolve()), "ingest", "--plan" if plan else "--claims-tsv",
                                     "-j", str(workers), "opensubtitles"], env=env,
                                    capture_output=True, encoding="utf-8", timeout=60)
            output = result.stdout + result.stderr
            if error:
                assert result.returncode != 0 and error in output, (error, result.returncode, output[-1800:])
            else:
                assert result.returncode == 0, (result.returncode, output[-2200:])
            return output

        def package(pair, inputs, compression=zipfile.ZIP_DEFLATED):
            path = folder / (pair + ".txt.zip")
            with zipfile.ZipFile(path, "w", compression=compression) as archive:
                for name, data in reversed(list(inputs.items())):
                    archive.writestr(name, data)
                archive.writestr("README", b"packaging")
            return path

        def inputs(pair, lead, partner):
            return {"OpenSubtitles." + pair + "." + code: text.encode()
                    for code, text in zip(pair.split("-"), (lead, partner))}

        ja = inputs("en-ja", "Red tree.\nBlue sky.\n", "赤い木。\n青い空。\n")
        path = package("en-ja", ja)
        plan = run(plan=True)
        assert plan.count("member\t") == 2, plan

        def claims(output):
            return Counter(tuple(line.split("\t")[3:]) for line in output.splitlines() if line.startswith("claim\t"))

        expected = Counter([("Red tree.", "language", "eng"), ("Blue sky.", "language", "eng"),
                            ("赤い木。", "language", "jpn"), ("青い空。", "language", "jpn"),
                            ("赤い木。", "translation", "Red tree."), ("青い空。", "translation", "Blue sky.")])
        assert claims(run(workers=1)) == expected
        events = [json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()]
        assert events[0]["event"] == "inventory" and events[-1]["event"] == "complete", events
        assert events[-1]["files_done"] == events[0]["files_total"] == 2, events
        assert events[-1]["bytes_done"] == events[0]["bytes_total"] == sum(map(len, ja.values())), events
        assert {Path(e["file"]).name for e in events if e["event"] == "file-start"} == ja.keys(), events
        loose = folder / "extracted"
        loose.mkdir()
        for name, buf in ja.items():
            (loose / name).write_bytes(buf)
        assert claims(run(workers=4)) == expected
        assert run(plan=True).count("omitted\t") == 2
        path.unlink()
        assert claims(run()) == expected
        changed = dict(ja, **{"OpenSubtitles.en-ja.en": b"Bad tree.\nBlue sky.\n"})
        package("en-ja", changed)
        run(error="loose and archived alignment sides differ")
        package("en-ja", ja)
        for tag, text, translation in (("zh_CN", "新书", "New book"), ("zh_TW", "舊書", "Old book")):
            pair = "en-" + tag
            package(pair, inputs(pair, translation + "\n", text + "\n"), zipfile.ZIP_STORED)
            expected.update([(text, "language", "zho"), (translation, "language", "eng"),
                             (text, "translation", translation)])
        for workers in (1, 4):
            have = claims(run(workers=workers))
            assert have == expected, (have - expected, expected - have)
        path = package("de-en", {"OpenSubtitles.de-en.de": b"Buch\n"})
        run(plan=True, error="incomplete alignment pair")
        package("de-en", inputs("de-en", "Eins\nZwei\n", "One\n"))
        run(error="unequal or empty alignment")
        package("de-en", {"../OpenSubtitles.de-en.de": b"Buch\n"})
        run(plan=True, error="invalid ZIP entry")
        package("de-en", inputs("de-en", "Buch\n", "Book\n"), zipfile.ZIP_STORED)
        raw = path.read_bytes()
        assert raw.count(b"Buch") == 1
        path.write_bytes(raw.replace(b"Buch", b"Baum"))
        run(error="input did not close cleanly")
        path.write_bytes(raw[:-14])
        run(plan=True, error="ZIP directory")
        print("ZIP member claims, pair isolation, duplicate suppression, conflicts and corrupt inputs passed")


if __name__ == "__main__":
    main()
