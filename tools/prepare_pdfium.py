"""Extract the pinned Linux PDF reader and redistribution notices from its wheel."""
import argparse
from hashlib import sha256
import io
import os
from pathlib import Path
from tempfile import NamedTemporaryFile
from urllib.request import urlopen
from zipfile import ZipFile

# Same PDFium 156.0.8076.0 release as the Windows client.
URL = ("https://files.pythonhosted.org/packages/4f/a3/c9cc797fc8bdfb8f37b9b0f8b9d02a5fc196b2015f408d53624cab5b0519/"
       "pypdfium2-5.14.0-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl")
ARCHIVE = "11f281613fa22313d9c7ab89947665e84eccf8ebe40e1198a84a88352305648d"
LIBRARY = "fd4de9f91f183476d04b1bc3fd17dacd95aba349c55d2c376512d95e082b441e"


def install(path, content, mode):
    if path.is_symlink():
        raise ValueError(f"Refusing symlink {path}")
    if path.exists() and path.read_bytes() == content:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile(dir=path.parent, delete=False) as f:
        f.write(content)
    pending = Path(f.name)
    try:
        pending.chmod(mode)
        pending.replace(path)
    finally:
        pending.unlink(missing_ok=True)


def prepare(output, cache, wheel=None):
    target = cache / URL.rsplit("/", 1)[1]
    if wheel or target.exists():
        data = (wheel or target).read_bytes()
    else:
        with urlopen(URL, timeout=90) as response:
            data = response.read(16 * 1024 * 1024)
    if sha256(data).hexdigest() != ARCHIVE:
        raise ValueError("Linux PDFium distribution failed SHA256 verification")
    with ZipFile(io.BytesIO(data)) as package:
        native = package.read("pypdfium2_raw/libpdfium.so")
        if sha256(native).hexdigest() != LIBRARY:
            raise ValueError("Unexpected PDFium binary")
        licenses = sorted(f for f in package.namelist() if ".dist-info/licenses/" in f and not f.endswith("/"))
        if not licenses:
            raise ValueError("PDFium redistribution notices are missing")
        notices = b"".join(b"--- " + f.encode() + b" ---\n" + package.read(f) + b"\n" for f in licenses)
    if not wheel:
        install(target, data, 0o644)
    install(output / "pdfium-LICENSES.txt", notices, 0o644)
    install(output / "pdfium.so", native, 0o755)
    print(f"PDFium {LIBRARY} with {len(licenses)} notices")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("output", type=Path)
    cli.add_argument("cache", type=Path)
    cli.add_argument("--wheel", type=Path, default=os.environ.get("LAPLACE_PDFIUM_WHEEL") or None)
    args = cli.parse_args()
    prepare(args.output, args.cache, args.wheel)
