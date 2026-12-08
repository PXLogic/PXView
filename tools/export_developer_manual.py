"""Build and package the complete PXView documentation site for localhost HTTP."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile, ZIP_DEFLATED

BASE_PATH = "/manual"

def write_archive(site: Path, destination: Path, build: bool = True):
    if build:
        env = dict(os.environ, NEXT_PUBLIC_BASE_PATH=BASE_PATH)
        # Use the installed Next.js CLI; no network install or browser required.
        subprocess.run(["node", "node_modules/next/dist/bin/next", "build"],
                       cwd=site, env=env, check=True)
    root = site / "out"
    index = root / "index.html"
    if not index.is_file() or f'{BASE_PATH}/_next/' not in index.read_text("utf-8"):
        raise RuntimeError("Expected a complete Next.js export built with NEXT_PUBLIC_BASE_PATH=/manual")
    for required in ("docs/index.html", "api/search", "_next/static", "docs/hardware/interactive/index.html"):
        if not (root / required).exists():
            raise RuntimeError(f"Missing export resource: {required}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(suffix=".zip", dir=destination.parent)
    os.close(fd)
    try:
        files = sorted(p for p in root.rglob("*") if p.is_file())
        with ZipFile(temporary, "w", ZIP_DEFLATED, compresslevel=6) as archive:
            for path in files:
                archive.write(path, path.relative_to(root).as_posix())
        os.replace(temporary, destination)
    finally:
        Path(temporary).unlink(missing_ok=True)
    print(f"Packaged {len(files)} complete static files: {destination}")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("site", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--no-build", action="store_true",
                        help="Package an existing /manual export")
    options = parser.parse_args()
    write_archive(options.site.resolve(), options.destination.resolve(), not options.no_build)
