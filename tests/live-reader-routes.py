"""Compare the compiled reader image with exact IDs from populated PostgreSQL.

Use --installed after activation to check the backend mapping as well.
"""
import argparse
import json
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile


def declarations(path):
    expected = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip().startswith(("band ", "read_selector ")):
            continue
        op, *fields = shlex.split(line, comments=True)
        if op == "band":
            number, name, *words = fields
            key = f"g/{number}/{name}"
        else:
            name, *words = fields
            key = f"s/{name}"
        if key in expected or not words:
            raise ValueError(f"Invalid selector {key}")
        expected[key] = words
    if not any(k.startswith("g/") for k in expected) or not any(k.startswith("s/") for k in expected):
        raise ValueError("The shared substrate firmware must specify bands and language bindings")
    return expected


def image(data, firmware_id):
    magic, module, count, records, pairs, size = struct.unpack_from("<8s16sI4xQQQ", data)
    if (magic != b"LPPC0001" or module.rstrip(b"\0") != b"pull-routes-v2" or records
            or size != len(data) or size != 128 + 48 * (pairs + count)):
        raise ValueError("Invalid compiled route image")
    observed = {}
    for i in range(count):
        raw, kind, first, length, reserved = struct.unpack_from("<32s4I", data, 128 + i * 48)
        key = raw.rstrip(b"\0").decode()
        if not key.startswith(("g/", "s/")):
            continue
        if key in observed or kind != 3 or reserved or not length or first + length > pairs:
            raise ValueError(f"Invalid section {key}")
        ids = []
        for j in range(first, first + length):
            a, b, c = struct.unpack_from("<16s16s16s", data, 128 + 48 * (count + j))
            if a != c or b.hex() != firmware_id:
                raise ValueError(f"{key} has a stale binding")
            ids.append(a.hex())
        observed[key] = ids
    return observed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", required=True)
    parser.add_argument("--firmware", type=Path, required=True)
    parser.add_argument("-d", "--database", required=True)
    parser.add_argument("--installed", action="store_true")
    args = parser.parse_args()
    expected = declarations(args.firmware.with_name("substrate.firmware"))
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp) / "tier0.routes"
        run = subprocess.run([args.engine, "firmware", "--operation", "pull", "--firmware",
                              args.firmware, "--routes", target], check=True, stdout=subprocess.PIPE)
        firmware = json.loads(run.stdout)["firmware_id"]
        data = target.read_bytes()
    observed = image(data, firmware)
    names = sorted({name for words in expected.values() for name in words})
    # Hex transport preserves every source byte independent of the psql console codepage.
    payload = json.dumps(names, ensure_ascii=False).encode().hex()
    sql = ("BEGIN READ ONLY; SET LOCAL statement_timeout='8s'; "
           "SELECT current_database(),current_setting('server_version'),extversion "
           "FROM pg_extension WHERE extname='laplace'; "
           "SELECT laplace_text_id(value)::text FROM json_array_elements_text("
           f"convert_from(decode('{payload}','hex'),'UTF8')::json) WITH ORDINALITY ORDER BY ordinality; ")
    if args.installed:
        sql += "SELECT laplace_routes_fingerprint(); "
    result = subprocess.run(["psql", "-XqAtw", "-d", args.database, "-v", "ON_ERROR_STOP=1"],
                            input=(sql + "ROLLBACK;\n").encode(), stdout=subprocess.PIPE, check=True,
                            env=dict(os.environ, PGCLIENTENCODING="UTF8"))
    host, *rows = result.stdout.decode().splitlines()
    if args.installed and rows.pop() != data[96:128].hex():
        raise ValueError("PostgreSQL mapped a different release image")
    ids = dict(zip(names, rows, strict=True))
    if observed.keys() != expected.keys():
        raise ValueError(f"Missing or extra sections {observed.keys() ^ expected.keys()}")
    for key, words in expected.items():
        if observed[key] != sorted({ids[w] for w in words}):
            raise ValueError(f"Content or sort mismatch for {key}")
    print(json.dumps(dict(database=host, firmware=firmware, fingerprint=data[96:128].hex(),
                          backend_checked=args.installed, unique=len(names),
                          sections={k: len(v) for k, v in observed.items()})))


if __name__ == "__main__":
    main()
