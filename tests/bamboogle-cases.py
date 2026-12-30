"""Convert the authors' Bamboogle CSV export to read-only forward cases.

Source https://github.com/ofirpress/self-ask/blob/main/datasets/bamboogle.md
No answers or aliases are sent to the engine.
"""
import csv
import json
from pathlib import Path
import sys


def convert(source, target):
    with source.open(encoding="utf-8-sig", newline="") as file:
        reader = csv.DictReader(file)
        cases = []
        for row in reader:
            answers = [row[k] for k in ("Answer", "Answer 2") if row[k].strip()]
            if not answers or not row["Question"].strip():
                raise ValueError(f"Incomplete row {reader.line_num}")
            cases.append(dict(prompt=row["Question"], expected="normalized", aliases=answers, preset="deep"))
    if len(cases) != 125:
        raise ValueError(f"Expected 125 questions, found {len(cases)}")
    with target.open("x", encoding="utf-8", newline="\n") as file:
        for case in cases:
            print(json.dumps(case), file=file)


if __name__ == "__main__":
    convert(Path(sys.argv[1]), Path(sys.argv[2]))
