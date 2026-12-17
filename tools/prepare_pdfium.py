"""Extract the pinned Linux or Windows PDF reader and redistribution notices."""
import argparse
from hashlib import sha256
import io
import os
from pathlib import Path
from tempfile import NamedTemporaryFile
from urllib.request import urlopen
from zipfile import ZipFile

# Same PDFium 156.0.8076.0 release on Linux and Windows.
LINUX_URL = ("https://files.pythonhosted.org/packages/4f/a3/c9cc797fc8bdfb8f37b9b0f8b9d02a5fc196b2015f408d53624cab5b0519/"
             "pypdfium2-5.14.0-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl")
LINUX_ARCHIVE = "11f281613fa22313d9c7ab89947665e84eccf8ebe40e1198a84a88352305648d"
LINUX_LIBRARY = "fd4de9f91f183476d04b1bc3fd17dacd95aba349c55d2c376512d95e082b441e"

WIN_URL = ("https://files.pythonhosted.org/packages/00/dc/ca7874924c9cfd701ad53f89529968523790e70473e0b71e834668316148/"
           "pypdfium2-5.14.0-py3-none-win_amd64.whl")
WIN_ARCHIVE = "149fd5c6397b8df8bf7911a93506eff0be874f877afe7ac936cf5d37d21a6a06"
WIN_WHEEL_LIBRARY = "69f1e860f6742fbaafcc4db80e785eec9a4ee0da36ea6d1dc0867ea0f18baea6"
WIN_LOCAL_LIBRARY = "700876efa385c264df78aa9b510d6372eb8b10261d71f3b499e7823047f5faaf"
WIN_LOCAL_VERSION = "156.0.8076.0"

# Backwards-compatible aliases for Linux callers/tests.
URL = LINUX_URL
ARCHIVE = LINUX_ARCHIVE
LIBRARY = LINUX_LIBRARY


def install(path, content, mode):
    if path.is_symlink():
        raise ValueError(f"Refusing symlink {path}")
    if path.exists() and path.read_bytes() == content:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile(dir=path.parent, delete=False) as f:
        f.write(content)
    pending = Path(f.name)
    try:
        if os.name != "nt":
            pending.chmod(mode)
        pending.replace(path)
    finally:
        pending.unlink(missing_ok=True)
    return True


def _prepare_from_local_windows(output, local_dir, expected_sha=None):
    library = local_dir / "pdfium.dll"
    licenses_root = local_dir / "licenses"
    if not library.is_file():
        raise ValueError(f"Missing Windows PDFium binary: {library}")
    native = library.read_bytes()
    actual = sha256(native).hexdigest()
    allowed = {expected_sha.lower()} if expected_sha else {WIN_LOCAL_LIBRARY, WIN_WHEEL_LIBRARY}
    if actual not in allowed:
        raise ValueError(f"Unexpected Windows PDFium binary at {library}: {actual}")
    license_files = sorted(p for p in licenses_root.rglob("*") if p.is_file()) if licenses_root.is_dir() else []
    if not license_files:
        raise ValueError(f"PDFium redistribution notices are missing under {licenses_root}")
    notices = b"".join(
        b"--- " + p.relative_to(licenses_root).as_posix().encode() + b" ---\n" + p.read_bytes() + b"\n"
        for p in license_files
    )
    changed_n = install(output / "pdfium-LICENSES.txt", notices, 0o644)
    changed_b = install(output / "pdfium.dll", native, 0o755)
    state = "updated" if (changed_n or changed_b) else "reused"
    print(f"PDFium {actual} ({state}, {len(license_files)} notices)")


def prepare(output, cache, wheel=None, *, platform=None, local_dir=None, expected_sha=None):
    target_platform = platform or ("windows" if os.name == "nt" else "linux")
    if target_platform == "windows":
        if local_dir is None:
            env_dir = os.environ.get("LAPLACE_PDFIUM_DIR")
            if env_dir:
                local_dir = Path(env_dir)
            else:
                deps = os.environ.get("LAPLACE_DEPS")
                if deps:
                    cand = Path(deps) / "pdfium" / WIN_LOCAL_VERSION
                    if (cand / "pdfium.dll").is_file() and (cand / "licenses").is_dir():
                        local_dir = cand
        if wheel is None and local_dir is not None and (local_dir / "pdfium.dll").is_file():
            _prepare_from_local_windows(output, local_dir, expected_sha=expected_sha)
            return
        url, expected_archive, expected_lib = WIN_URL, WIN_ARCHIVE, (expected_sha.lower() if expected_sha else WIN_WHEEL_LIBRARY)
        member_name, out_name = "pypdfium2_raw/pdfium.dll", "pdfium.dll"
    elif target_platform == "linux":
        url, expected_archive, expected_lib = LINUX_URL, LINUX_ARCHIVE, (expected_sha.lower() if expected_sha else LINUX_LIBRARY)
        member_name, out_name = "pypdfium2_raw/libpdfium.so", "pdfium.so"
    else:
        raise ValueError(f"Unsupported platform: {target_platform}")

    target = cache / url.rsplit("/", 1)[1]
    if wheel or target.exists():
        data = (wheel or target).read_bytes()
    else:
        with urlopen(url, timeout=90) as response:
            data = response.read(16 * 1024 * 1024)
    if sha256(data).hexdigest() != expected_archive:
        raise ValueError(f"{target_platform} PDFium distribution failed SHA256 verification")
    with ZipFile(io.BytesIO(data)) as package:
        native = package.read(member_name)
        actual = sha256(native).hexdigest()
        if actual != expected_lib:
            raise ValueError(f"Unexpected PDFium binary: {actual}")
        licenses = sorted(f for f in package.namelist() if ".dist-info/licenses/" in f and not f.endswith("/"))
        if not licenses:
            raise ValueError("PDFium redistribution notices are missing")
        notices = b"".join(b"--- " + f.encode() + b" ---\n" + package.read(f) + b"\n" for f in licenses)
    if not wheel:
        install(target, data, 0o644)
    changed_n = install(output / "pdfium-LICENSES.txt", notices, 0o644)
    changed_b = install(output / out_name, native, 0o755)
    state = "updated" if (changed_n or changed_b) else "reused"
    print(f"PDFium {actual} ({state}, {len(licenses)} notices)")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("output", type=Path)
    cli.add_argument("cache", type=Path)
    cli.add_argument("--wheel", type=Path, default=os.environ.get("LAPLACE_PDFIUM_WHEEL") or None)
    cli.add_argument("--local-dir", type=Path, default=None)
    cli.add_argument("--sha256", default=None)
    cli.add_argument("--platform", choices=("linux", "windows"), default=None)
    args = cli.parse_args()
    prepare(args.output, args.cache, args.wheel, platform=args.platform,
            local_dir=args.local_dir, expected_sha=args.sha256)
