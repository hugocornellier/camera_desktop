#!/usr/bin/env python3
"""Download the native archives that media_kit's build scripts fetch, with
retries and checksum checks, before the Flutter build runs.

Why: media_kit_libs_windows_video (libmpv, ANGLE) and media_kit_libs_linux
(mimalloc) download archives from GitHub releases with a single CMake
file(DOWNLOAD) at configure time, and media_kit_libs_macos_video does the same
with one curl in a Makefile that its podspec runs. None of them retries, so one
truncated download fails the whole job ("Integrity check failed, please try to
re-build project again.").

Windows and Linux: the URL, MD5 and file name of every download_and_verify()
call are read from the package's CMakeLists.txt in the pub cache (so a
media_kit update needs no change here), each archive is fetched with retries
into a cache folder, its MD5 is checked, and it is copied into the CMake build
folder. media_kit's CMake then finds an archive with the right MD5 and skips
its own download.

macOS: the package's own Makefile (download, SHA-256 check, extract) is run
with retries before the build. Its download rule deletes any partial file
first, so a retry starts clean, and once it succeeds the podspec's own `make`
has nothing left to do.

Usage, from the Flutter app folder after `flutter pub get`:
  prefetch_media_kit.py windows --cache DIR --dest build/windows/x64
  prefetch_media_kit.py linux --cache DIR --dest build/linux/x64/release
  prefetch_media_kit.py macos
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import shutil
import subprocess
import sys
import time
import urllib.parse
import urllib.request

ATTEMPTS = 5
TIMEOUT_SECONDS = 120

SET_RE = re.compile(r'^\s*set\(\s*(\w+)\s+"([^"]*)"\s*\)', re.MULTILINE)
CALL_RE = re.compile(
    r"download_and_verify\(\s*\$\{(\w+)\}\s+\$\{(\w+)\}\s+\$\{(\w+)\}\s*\)"
)
VAR_RE = re.compile(r"\$\{(\w+)\}")


def log(msg: str) -> None:
    print(msg, flush=True)


def fail(msg: str) -> None:
    print(f"::error::{msg}", flush=True)
    sys.exit(1)


def packages(app: pathlib.Path) -> dict[str, pathlib.Path]:
    config = app / ".dart_tool" / "package_config.json"
    if not config.is_file():
        fail(f"{config} not found, run `flutter pub get` in {app} first")
    result = {}
    for pkg in json.loads(config.read_text(encoding="utf-8"))["packages"]:
        uri = pkg["rootUri"]
        if uri.startswith("file:"):
            path = urllib.request.url2pathname(urllib.parse.urlparse(uri).path)
            root = pathlib.Path(path)
        else:
            root = (config.parent / uri).resolve()
        result[pkg["name"]] = root
    return result


def digest(path: pathlib.Path, algo: str) -> str:
    h = hashlib.new(algo)
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def resolve(value: str, sets: dict[str, str], binary_dir: str) -> str:
    def sub(m: re.Match) -> str:
        name = m.group(1)
        if name == "CMAKE_BINARY_DIR":
            return binary_dir
        if name not in sets:
            fail(f"cannot resolve ${{{name}}} in {value!r}")
        return resolve(sets[name], sets, binary_dir)

    return VAR_RE.sub(sub, value)


def cmake_downloads(cmake: pathlib.Path) -> list[tuple[str, str, str]]:
    """Returns (url, md5, file name in CMAKE_BINARY_DIR) per download."""
    text = cmake.read_text(encoding="utf-8")
    sets = dict(SET_RE.findall(text))
    found = []
    for url_var, md5_var, archive_var in CALL_RE.findall(text):
        if url_var not in sets:  # the function definition itself
            continue
        url = resolve(sets[url_var], sets, "")
        md5 = resolve(sets[md5_var], sets, "").lower()
        archive = resolve(sets[archive_var], sets, "<bin>")
        if not archive.startswith("<bin>/"):
            fail(f"{cmake}: {archive_var} is not in CMAKE_BINARY_DIR: {archive}")
        found.append((url, md5, archive[len("<bin>/"):]))
    return found


def fetch(url: str, md5: str, target: pathlib.Path) -> None:
    if target.is_file() and digest(target, "md5") == md5:
        log(f"  cached: {target.name} (md5 {md5})")
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    tmp = target.with_name(target.name + ".part")
    for attempt in range(1, ATTEMPTS + 1):
        tmp.unlink(missing_ok=True)
        try:
            log(f"  attempt {attempt}/{ATTEMPTS}: {url}")
            req = urllib.request.Request(url, headers={"User-Agent": "ci-prefetch"})
            with urllib.request.urlopen(req, timeout=TIMEOUT_SECONDS) as r, \
                    tmp.open("wb") as out:
                shutil.copyfileobj(r, out, 1 << 20)
            got = digest(tmp, "md5")
            if got == md5:
                tmp.replace(target)
                log(f"  ok: {target.name} (md5 {md5}, {target.stat().st_size} bytes)")
                return
            log(f"  md5 mismatch: got {got}, want {md5} ({tmp.stat().st_size} bytes)")
        except Exception as e:  # network errors: retry
            log(f"  download error: {e!r}")
        if attempt < ATTEMPTS:
            time.sleep(5 * attempt)
    tmp.unlink(missing_ok=True)
    fail(f"could not download {url} with md5 {md5} after {ATTEMPTS} attempts")


def prefetch_cmake(platform: str, app: pathlib.Path, cache: pathlib.Path,
                   dests: list[pathlib.Path]) -> None:
    covered = 0
    for name, root in sorted(packages(app).items()):
        cmake = root / platform / "CMakeLists.txt"
        if not cmake.is_file():
            continue
        text = cmake.read_text(encoding="utf-8")
        if "download_and_verify" not in text:
            continue
        downloads = cmake_downloads(cmake)
        if not downloads:
            fail(f"{cmake} calls download_and_verify but no download was "
                 "recognised; update ci/prefetch_media_kit.py")
        log(f"{name}: {len(downloads)} archive(s)")
        for url, md5, file_name in downloads:
            cached = cache / file_name
            fetch(url, md5, cached)
            for dest in dests:
                placed = dest / file_name
                placed.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(cached, placed)
                log(f"  placed: {placed}")
            covered += 1
    log(f"{covered} archive(s) ready for {platform}")


def prefetch_macos(app: pathlib.Path) -> None:
    covered = 0
    for name, root in sorted(packages(app).items()):
        makefile = root / "macos" / "Makefile"
        if not name.startswith("media_kit_libs_") or not makefile.is_file():
            continue
        log(f"{name}: running its Makefile")
        for attempt in range(1, ATTEMPTS + 1):
            log(f"  attempt {attempt}/{ATTEMPTS}: make -C {makefile.parent}")
            if subprocess.run(["make", "-C", str(makefile.parent)]).returncode == 0:
                break
            if attempt == ATTEMPTS:
                fail(f"make for {name} failed {ATTEMPTS} times")
            time.sleep(5 * attempt)
        covered += 1
    log(f"{covered} package(s) ready for macos")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("platform", choices=["windows", "linux", "macos"])
    parser.add_argument("--app", default=".", help="Flutter app folder")
    parser.add_argument("--cache", help="folder that keeps verified archives")
    parser.add_argument("--dest", action="append", default=[],
                        help="CMake build folder (repeatable)")
    args = parser.parse_args()
    app = pathlib.Path(args.app).resolve()
    if args.platform == "macos":
        prefetch_macos(app)
        return
    if not args.cache or not args.dest:
        parser.error("windows and linux need --cache and --dest")
    prefetch_cmake(args.platform, app, pathlib.Path(args.cache),
                   [app / d for d in args.dest])


if __name__ == "__main__":
    main()
