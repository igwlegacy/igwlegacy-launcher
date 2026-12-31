#!/usr/bin/env python3
"""End-to-end test of a launcher binary against a local HTTP server.

    ./tools/e2e-test.py dist/igwlegacy-launcher
    ./tools/e2e-test.py dist/igwlegacy-launcher ~/retail  # with retail's files

Publishes a small game with tools/manifest.py, using a small chunk size so
that some files are published as a single chunk and others split into
several, serves it on 127.0.0.1 and runs the launcher headless against it:
initial download and reassembly with modification times and executable bit,
an up-to-date rerun, repair of a locally modified file and of a changed
modification time, identical content downloaded once and copied locally
(also from a file moved in a new release, with a fallback to downloading
if that copy turns out corrupt), a file growing beyond the chunk size
between releases, removal of a file the manifest dropped, the launch step, the server URL
saved in igwlegacy-launcher-config.json next to the binary, and refusal of a
tampered manifest, a wrong key, and a chunk on the server that does not
match its hash.

manifest.py's sign-launcher is tested with made-up binaries: a signed launcher
stays in the publish directory across builds, and wrong binaries are refused.

--check-retail is tested with files of the right names and wrong contents.
That it accepts retail's own files and notices a single changed byte among
them is only tested when the directory of a retail installation is given, as
these files can't be part of this repository. It is only read. Use a release
build for that: a debug build takes half a minute to hash them once.
"""

import functools
import hashlib
import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

TOOLS = Path(__file__).resolve().parent

# Small enough that the test game needs splitting without being large.
CHUNK_SIZE = 1000 * 1000


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    # Every path requested, to tell downloaded content from copied one.
    requests = []

    def do_GET(self):
        QuietHandler.requests.append(self.path)
        super().do_GET()

    def log_message(self, *args):
        pass


def manifest_tool(*args):
    return subprocess.run([sys.executable, "-I", str(TOOLS / "manifest.py"), *args],
                          check=True, capture_output=True, text=True).stdout


def test_sign_launcher(work, check):
    """manifest.py's side of publishing the launcher, with made-up binaries that
    only hold the strings that sign-launcher looks for."""
    names = {"linux-x86": "igwlegacy-launcher-32bit", "linux-x86_64": "igwlegacy-launcher",
             "windows-x86": "igwlegacy-launcher-32bit.exe",
             "windows-x86_64": "igwlegacy-launcher.exe"}
    root = work / "sign launcher"
    publish, game, binaries = root / "publish", root / "game", root / "binaries"
    for directory in (game, binaries):
        directory.mkdir(parents=True)
    (game / "readme.txt").write_text("hello\n")
    key = root / "signing.key"
    public_key = manifest_tool("keygen", str(key)).strip().splitlines()[-1]

    def write(platform, content_platform, version="0.10.0"):
        (binaries / names[platform]).write_bytes(
            os.urandom(1000) + f"\0igwlegacy-launcher/{version}\0{content_platform}\0".encode())

    def tool(*args):
        """Whether manifest.py succeeds, and what it prints."""
        result = subprocess.run([sys.executable, "-I", str(TOOLS / "manifest.py"), *args],
                                capture_output=True, text=True)
        return result.returncode == 0, result.stdout + result.stderr

    def sign(version="0.10.0"):
        return tool("sign-launcher", str(publish), "--binaries", str(binaries),
                    "--version", version, "--key", str(key))

    def verify():
        return tool("verify", str(publish), "--public-key", public_key)

    def build():
        return tool("build", str(game), str(publish), "--key", str(key))

    for platform in names:
        write(platform, platform)
    check(build()[0] and verify()[0], "a publish directory needs no launcher")

    refused = [sign("0.1.0"), sign("0.10"), sign("0.10.00")]
    write("windows-x86", "windows-x86_64")
    refused.append(sign())
    (binaries / names["windows-x86"]).unlink()
    refused.append(sign())
    check(not any(ok for ok, _ in refused) and not (publish / "launcher.json").exists(),
          "sign-launcher refuses a wrong or malformed version, a swapped platform and a "
          "missing binary, and writes nothing")

    write("windows-x86", "windows-x86")
    ok, _ = sign()
    document = json.loads((publish / "launcher.json").read_text()) if ok else {}
    check(ok and document["version"] == "0.10.0" and document["launcher_format"] == 1
          and "format" not in document and all(
              (publish / "chunks" / document["files"][platform]["sha256"]).read_bytes()
              == (binaries / name).read_bytes() for platform, name in names.items()),
          "sign-launcher publishes the four binaries as chunks")

    # The game changes, so that build has a chunk of its own to remove.
    (game / "readme.txt").write_text("changed\n")
    check(build()[0] and len(list((publish / "chunks").iterdir())) == 5
          and "with launcher 0.10.0" in verify()[1],
          "build keeps the launcher's chunks and only removes its own")

    signed = (publish / "launcher.json").read_bytes()
    (publish / "launcher.json").write_bytes(signed.replace(b"0.10.0", b"0.11.0"))
    tampered = verify()[0]
    (publish / "launcher.json").write_bytes(signed)
    chunk = publish / "chunks" / document["files"]["linux-x86"]["sha256"]
    content = chunk.read_bytes()
    chunk.write_bytes(b"x" + content[1:])
    corrupt = verify()[0]
    chunk.unlink()
    missing = verify()[0]
    chunk.write_bytes(content)
    # Validly signed, but the other kind of file.
    for name in ("", ".sig"):
        shutil.copy(publish / f"manifest.json{name}", publish / f"launcher.json{name}")
    swapped = verify()[0]
    check(not (tampered or corrupt or missing or swapped),
          "verify notices a tampered launcher.json, a changed or missing binary and a "
          "manifest passed off as launcher.json")


def test_check_retail(launcher, work, retail, check):
    listed = [line[66:] for line in
              (TOOLS.parent / "assets" / "igw-steam-31700-11348.sha256").read_text().splitlines()
              if line.endswith(".pk3") and line[66:].startswith("base/")]

    def run(directory):
        result = subprocess.run([str(launcher), "--check-retail", str(directory)],
                                capture_output=True, text=True, timeout=240)
        return result.returncode, result.stdout + result.stderr

    fake = work / "fake retail"
    fake.mkdir()
    code, output = run(fake)
    check(code == 1 and "no directory base" in output,
          "--check-retail refuses a directory that is no installation")
    code, output = run(work / "nowhere")
    check(code == 1 and "no directory base" in output,
          "--check-retail refuses a directory that doesn't exist")

    for name in listed:
        (fake / name).parent.mkdir(parents=True, exist_ok=True)
        (fake / name).write_bytes(b"not retail's")
    (fake / "base" / "mod.pk3").write_bytes(b"a mod's")
    # Retail's server and what an older igwlegacy left of its own: igwlegacy
    # uses neither
    for server in ("dedicated server", "server"):
        (fake / server / "base").mkdir(parents=True)
        (fake / server / "base" / "maps.pk3").write_bytes(b"not retail's")
    (fake / listed[0]).unlink()
    (fake / listed[1]).write_bytes(b"")
    code, output = run(fake)
    check(code == 1 and f"Missing: {listed[0]}\n" in output
          and all(f"Different from the Steam version: {name}\n" in output for name in listed[1:])
          and "retail's 20 .pk3 files: 1 missing, 19 different" in output,
          "--check-retail names every missing and different file")
    check("mod.pk3" not in output, "--check-retail ignores other .pk3 files")

    check("server/" not in output, "--check-retail ignores a dedicated server's .pk3 files")

    if retail is None:
        print("skip  --check-retail on retail's own files: no installation given")
        return
    links = work / "retail"
    for name in listed:
        (links / name).parent.mkdir(parents=True, exist_ok=True)
        (links / name).symlink_to((retail / name).resolve())
    code, output = run(links)
    check(code == 0 and "All 20 retail .pk3 files are those of the Steam version" in output,
          "--check-retail accepts retail's own files")
    changed = links / "base" / "zpatch114.pk3"
    data = bytearray(changed.read_bytes())
    data[len(data) // 2] ^= 1
    changed.unlink()    # the link, not retail's file
    changed.write_bytes(data)
    code, output = run(links)
    check(code == 1 and "0 missing, 1 different" in output
          and "Different from the Steam version: base/zpatch114.pk3\n" in output,
          "--check-retail notices a single changed byte")


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    launcher = Path(sys.argv[1]).resolve()
    retail = Path(sys.argv[2]).resolve() if len(sys.argv) == 3 else None
    work = Path(tempfile.mkdtemp(prefix="igwl-e2e-"))
    failures = []

    def check(condition, what):
        print(("ok    " if condition else "FAIL  ") + what)
        if not condition:
            failures.append(what)

    try:
        publish = work / "publish"
        # The game as published, and the directory the launcher installs it to.
        files = work / "source"
        game = work / "game"
        key = work / "signing.key"
        public_key = manifest_tool("keygen", str(key)).strip().splitlines()[-1]

        # A small game: nested directories, a non-ASCII name with spaces, an
        # empty file, a file of exactly the chunk size (published whole),
        # files split into several chunks with and without a short last one,
        # an identical copy of a split file, and a start script.
        (files / "data" / "sub").mkdir(parents=True)
        (files / "readme.txt").write_text("hello\n")
        (files / "empty").write_bytes(b"")
        (files / "data" / "exact.bin").write_bytes(os.urandom(CHUNK_SIZE))
        (files / "data" / "big.bin").write_bytes(os.urandom(3 * 1024 * 1024))
        (files / "data" / "even.bin").write_bytes(os.urandom(2 * CHUNK_SIZE))
        shutil.copy(files / "data" / "big.bin", files / "data" / "big copy.bin")
        (files / "data" / "sub" / "näme with space.txt").write_text("ä\n")
        start = files / "start.sh"
        start.write_text('#!/bin/sh\necho started > "$(dirname "$0")/started.txt"\n')
        start.chmod(0o755)
        # A distinct, known modification time to look for after the sync.
        os.utime(files / "readme.txt", (1500000000, 1500000000))

        def publish_manifest():
            manifest_tool("build", str(files), str(publish), "--key", str(key),
                          "--chunk-size", str(CHUNK_SIZE), "--launch-linux", "start.sh")

        def published_manifest():
            return json.loads((publish / "manifest.json").read_text())

        def entry(relative):
            return next(e for e in published_manifest()["files"] if e["path"] == relative)

        def chunk_relative(digest):
            return "chunks/" + digest

        def chunk_file(digest):
            return publish / chunk_relative(digest)

        publish_manifest()
        manifest_tool("verify", str(publish), "--public-key", public_key,
                      "--max-size", str(CHUNK_SIZE))
        published = sorted(path.relative_to(publish).as_posix()
                           for path in publish.rglob("*"))
        check(all(path.stat().st_size <= CHUNK_SIZE
                  for path in publish.rglob("*") if path.is_file()),
              "no published file exceeds the chunk size")
        check(all(name in ("chunks", "manifest.json", "manifest.json.sig")
                  or (name.startswith("chunks/") and len(name) == len("chunks/") + 64)
                  for name in published),
              "only chunks named after their hash are published, no file names")
        check(published_manifest()["format"] == 2
              and all("chunks" not in entry(name) for name in ["readme.txt", "data/exact.bin"])
              and chunk_file(entry("readme.txt")["sha256"]).read_bytes() == b"hello\n"
              and entry("readme.txt")["mtime"] == 1500000000,
              "files up to the chunk size are published as a single chunk, with mtime")
        check("chunks" not in entry("empty") and chunk_file(entry("empty")["sha256"]) not in
              [publish / name for name in published],
              "an empty file needs no chunk")
        check([len(entry(name)["chunks"]) for name in ["data/big.bin", "data/even.bin"]] == [4, 2]
              and not chunk_file(entry("data/big.bin")["sha256"]).exists(),
              "larger files are split into chunks and not published whole")
        # Chunks: readme, exact, start.sh, 4 of big (shared with its copy),
        # 2 of even, plus the one of the non-ASCII file.
        check(entry("data/big.bin")["chunks"] == entry("data/big copy.bin")["chunks"]
              and len(list((publish / "chunks").iterdir())) == 10,
              "identical chunks are stored once")

        server = http.server.ThreadingHTTPServer(
            ("127.0.0.1", 0), functools.partial(QuietHandler, directory=str(publish)))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        base_url = f"http://127.0.0.1:{server.server_address[1]}/"

        def run(*extra, key_hex=public_key):
            QuietHandler.requests.clear()
            result = subprocess.run(
                [str(launcher), "--headless", "--dir", str(game), "--base-url", base_url,
                 "--public-key", key_hex, *extra],
                capture_output=True, text=True, timeout=120)
            return result.returncode, result.stdout + result.stderr

        def fetched(relative):
            """How often each chunk of `relative` was requested by the last run."""
            e = entry(relative)
            return [QuietHandler.requests.count("/" + chunk_relative(c["sha256"]))
                    for c in e.get("chunks", [e])]

        def same(relative):
            local = game / relative
            return (local.is_file() and hashlib.sha256(local.read_bytes()).digest()
                    == hashlib.sha256((files / relative).read_bytes()).digest())

        code, output = run("--no-launch")
        check(code == 0, "initial sync succeeds")
        check(all(same(name) for name in
                  ["readme.txt", "empty", "data/exact.bin", "data/big.bin", "data/big copy.bin",
                   "data/even.bin", "data/sub/näme with space.txt", "start.sh"]),
              "all files downloaded intact, split ones reassembled")
        check(fetched("data/big.bin") == [1, 1, 1, 1] and "(copied from data/big" in output,
              "content of identical files is downloaded once and copied")
        check(os.access(game / "start.sh", os.X_OK), "executable bit set")
        check(all(int((game / e["path"]).stat().st_mtime) == e["mtime"]
                  for e in published_manifest()["files"])
              and int((game / "readme.txt").stat().st_mtime) == 1500000000,
              "modification times are taken from the manifest")

        code, output = run("--no-launch")
        check(code == 0 and "All files are up to date" in output, "rerun finds nothing to do")

        (game / "readme.txt").write_text("modified\n")
        code, output = run("--no-launch")
        check(code == 0 and same("readme.txt") and "1 file needs" in output,
              "locally modified file is repaired")

        os.utime(game / "data" / "even.bin", (1600000000, 1600000000))
        code, output = run("--no-launch")
        check(code == 0 and "All files are up to date" in output
              and int((game / "data" / "even.bin").stat().st_mtime) == entry("data/even.bin")["mtime"],
              "a changed modification time is restored without downloading")

        (game / "data" / "big.bin").write_bytes(b"x" * (3 * 1024 * 1024))
        code, output = run("--no-launch")
        check(code == 0 and same("data/big.bin") and "1 file needs" in output
              and "(copied from data/big copy.bin)" in output
              and fetched("data/big.bin") == [0, 0, 0, 0],
              "locally modified split file is repaired from an identical local file")

        # A release moving a file: its content is taken from the old path,
        # which is removed afterwards.
        (files / "data" / "even.bin").rename(files / "data" / "moved.bin")
        publish_manifest()
        code, output = run("--no-launch")
        check(code == 0 and same("data/moved.bin") and not (game / "data" / "even.bin").exists()
              and fetched("data/moved.bin") == [0, 0],
              "moved file is copied from its old path instead of downloaded")
        (files / "data" / "moved.bin").rename(files / "data" / "even.bin")
        publish_manifest()
        run("--no-launch")

        # A source corrupted without changing size or modification time looks
        # intact to the state file; copying from it must notice and download.
        copy = game / "data" / "big copy.bin"
        stat = copy.stat()
        copy.write_bytes(b"y" * stat.st_size)
        os.utime(copy, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        (game / "data" / "big.bin").unlink()
        code, output = run("--no-launch")
        check(code == 0 and same("data/big.bin") and fetched("data/big.bin") == [1, 1, 1, 1]
              and "Not copying data/big.bin from data/big copy.bin" in output,
              "corrupt local source is detected and the file downloaded instead")
        code, output = run("--no-launch")
        check(code == 0 and same("data/big copy.bin") and fetched("data/big copy.bin") == [0, 0, 0, 0],
              "corrupt local source is repaired by the next sync")

        # A release in which a whole file grows beyond the chunk size.
        (files / "data" / "exact.bin").write_bytes(os.urandom(CHUNK_SIZE + 1))
        publish_manifest()
        code, output = run("--no-launch")
        check(code == 0 and same("data/exact.bin") and len(entry("data/exact.bin")["chunks"]) == 2
              and not chunk_file(entry("data/exact.bin")["sha256"]).exists(),
              "file growing beyond the chunk size is split and updated")

        shutil.rmtree(files / "data" / "sub")
        publish_manifest()
        (game / "own-file.txt").write_text("not from the manifest\n")
        code, output = run("--no-launch")
        check(code == 0 and not (game / "data" / "sub").exists()
              and not chunk_file(hashlib.sha256("ä\n".encode()).hexdigest()).exists(),
              "file dropped from the manifest is removed, with its empty directory")
        check((game / "own-file.txt").is_file(), "files never installed by the launcher stay")

        code, output = run()
        # The game is started asynchronously.
        for _ in range(50):
            if (game / "started.txt").is_file():
                break
            time.sleep(0.1)
        check(code == 0 and (game / "started.txt").is_file(), "game is launched after the sync")

        # Installed like a user would: the launcher inside the game directory,
        # no --dir and no --base-url, the server coming from its config file.
        # The manifest also tries to replace that config file, which the
        # launcher must refuse.
        installed = work / "installed"
        installed.mkdir()
        installed_launcher = installed / launcher.name
        shutil.copy2(launcher, installed_launcher)
        config = installed / "igwlegacy-launcher-config.json"
        config_text = json.dumps({"base_url": base_url, "unrelated": True})
        config.write_text(config_text)
        (files / "igwlegacy-launcher-config.json").write_text('{"base_url": "https://evil.invalid/"}')
        publish_manifest()
        result = subprocess.run(
            [str(installed_launcher), "--headless", "--no-launch", "--public-key", public_key],
            capture_output=True, text=True, timeout=120)
        check(result.returncode == 0 and (installed / "readme.txt").is_file(),
              "server URL is taken from igwlegacy-launcher-config.json")
        check(config.read_text() == config_text and "launcher's own file" in result.stdout,
              "manifest cannot overwrite the config file")
        (files / "igwlegacy-launcher-config.json").unlink()
        publish_manifest()

        manifest = publish / "manifest.json"
        original = manifest.read_bytes()
        manifest.write_bytes(original.replace(b'"size": 6', b'"size": 7'))
        code, output = run("--no-launch")
        check(code != 0 and "signature" in output, "tampered manifest is refused")
        manifest.write_bytes(original)

        code, output = run("--no-launch", key_hex="ab" * 32)
        check(code != 0 and "signature" in output, "manifest signed with another key is refused")

        # Tampering below the publish directory, after the manifest is built.
        chunk_file(entry("readme.txt")["sha256"]).write_text("HELLO\n")
        (game / "readme.txt").unlink()
        code, output = run("--no-launch")
        check(code != 0 and not (game / "readme.txt").exists(),
              "server file not matching its hash is refused and not installed")

        chunk = entry("data/even.bin")["chunks"][1]["sha256"]
        chunk_path = chunk_file(chunk)
        chunk_path.write_bytes(b"\0" + chunk_path.read_bytes()[1:])
        (game / "data" / "even.bin").unlink()
        code, output = run("--no-launch")
        check(code != 0 and "chunk 2/2 of data/even.bin" in output
              and not (game / "data" / "even.bin").exists(),
              "chunk not matching its hash is refused and the file not installed")
        check(subprocess.run([sys.executable, "-I", str(TOOLS / "manifest.py"), "verify",
                              str(publish), "--public-key", public_key],
                             capture_output=True).returncode != 0,
              "manifest.py verify notices the corrupt files")

        server.shutdown()

        test_sign_launcher(work, check)
        test_check_retail(launcher, work, retail, check)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        sys.exit(f"{len(failures)} check(s) failed")
    print("all checks passed")


if __name__ == "__main__":
    main()
