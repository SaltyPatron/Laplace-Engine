"""Convert an unfiltered GSM8K test JSONL or contiguous excerpt for forward-accuracy.py.

Source https://github.com/openai/grade-school-math/blob/master/grade_school_math/data/test.jsonl
Use exact final answers without thousands separators. Keep the question verbatim.
Do not send the worked solution or answer to the engine.
"""
import argparse
import json
from pathlib import Path
import re


def convert(source, target):
    cases = []
    with source.open(encoding="utf-8-sig") as stream:
        for i, raw in enumerate(stream, 1):
            record = json.loads(raw)
            question = record["question"]
            _, marker, label = record["answer"].rstrip().rpartition("\n#### ")
            if not marker or not question.strip() or not re.fullmatch(r"-?\d[\d,]*(?:\.\d+)?", label):
                raise ValueError(f"Invalid GSM8K question or numeric answer on line {i}")
            cases.append(dict(category="gsm8k", prompt=question, expected="exact",
                              answer=label.replace(",", ""), preset="deep"))
    if not cases:
        raise ValueError("Empty test file")
    with target.open("x", encoding="utf-8", newline="\n") as stream:
        for case in cases:
            print(json.dumps(case, ensure_ascii=False), file=stream)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("target", type=Path)
    args = parser.parse_args()
    convert(args.source, args.target)
