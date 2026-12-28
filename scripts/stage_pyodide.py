"""Stage the web builder's Python runtime so visitors only need access to GitHub Pages."""
import argparse
import hashlib
import io
import json
import tarfile
import tomllib
import urllib.request
from pathlib import Path

VERSION = "314.0.8"
NPM_SHA256 = "9a52704e0ae5b07aaacb8e4fed9f1658e8024694a078695ea45ac79dee4cefcb"
CORE = ("pyodide.mjs", "pyodide.asm.mjs", "pyodide.asm.wasm", "python_stdlib.zip", "pyodide-lock.json")
ROOT = Path(__file__).resolve().parents[1]


def download(url, sha256):
    print(f"Downloading {url}")
    with urllib.request.urlopen(url, timeout=60) as response:
        data = response.read()
    if hashlib.sha256(data).hexdigest() != sha256:
        raise ValueError(f"SHA-256 mismatch for {url}")
    return data


def stage(out):
    out.mkdir(parents=True, exist_ok=True)
    runtime = download(f"https://registry.npmjs.org/pyodide/-/pyodide-{VERSION}.tgz", NPM_SHA256)
    with tarfile.open(fileobj=io.BytesIO(runtime), mode="r:gz") as archive:
        for name in CORE:
            (out / name).write_bytes(archive.extractfile(f"package/{name}").read())

    # Both wheels are self-contained in this release. Use the hashes from the pinned runtime.
    packages = json.loads((out / "pyodide-lock.json").read_bytes())["packages"]
    for key in ("lz4", "pillow"):
        wheel = packages[key]
        if wheel["depends"]:
            raise ValueError(f"Stage the new dependencies of {key} before deploying: {wheel['depends']}")
        name = wheel["file_name"]
        url = f"https://cdn.jsdelivr.net/pyodide/v{VERSION}/full/{name}"
        (out / name).write_bytes(download(url, wheel["sha256"]))

    # pyelftools is pure Python. The worker can unpack the wheel directly, without micropip or PyPI.
    with (ROOT / "uv.lock").open("rb") as f:
        package = next(p for p in tomllib.load(f)["package"] if p["name"] == "pyelftools")
    wheel, = package["wheels"]
    (out / "pyelftools.zip").write_bytes(download(wheel["url"], wheel["hash"].removeprefix("sha256:")))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    stage(parser.parse_args().out)
