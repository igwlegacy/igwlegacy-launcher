#!/usr/bin/env python3
"""End-to-end test of a launcher binary against a local HTTP server.

    ./tools/e2e-test.py dist/igwlegacy-launcher
    ./tools/e2e-test.py dist/igwlegacy-launcher ~/retail  # with retail's files
    # that a launcher updates itself to a newer one, and nothing else
    ./tools/e2e-test.py dist/igwlegacy-launcher.exe --update-to <newer.exe> [--window]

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

The launcher's update of itself is tested with a script in place of the newer
launcher, which prints the right line for --version and otherwise records its
arguments: what counts as newer, that a wrong or broken update leaves the
launcher as it is and the game is synced nevertheless, and the errors that a
newer launcher would solve. For a build without IGWL_SELF_UPDATE, it is tested
that nothing of this happens.

A script can't stand in for an .exe, so --update-to has a real launcher update
itself to another one, built with -DIGWL_VERSION=999.0.0. This also runs on
Windows, and with wine for an .exe on Linux. With --window, the launcher does it
in its window instead of with --headless; run that with xvfb-run.
"""

import argparse
import functools
import hashlib
import http.server
import importlib.util
import json
import os
import re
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


def corrupted(content):
    """`content` with its first byte changed, whatever that is: the test files are
    random, so a fixed byte in its place would be the same one now and then."""
    return bytes([content[0] ^ 1]) + content[1:]


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    # Every path requested, to tell downloaded content from copied one.
    requests = []
    # The same with the launcher that requested it, as its HTTP user agent.
    agents = []
    # A path of which only the first bytes are sent until `resume` is set.
    stalled = None
    resume = threading.Event()

    def do_GET(self):
        QuietHandler.requests.append(self.path)
        QuietHandler.agents.append((self.path, self.headers.get("User-Agent")))
        if self.path == QuietHandler.stalled:
            content = Path(self.translate_path(self.path)).read_bytes()
            self.send_response(200)
            self.send_header("Content-Length", str(len(content)))
            self.end_headers()
            self.wfile.write(content[:10])
            QuietHandler.resume.wait(60)
            try:
                self.wfile.write(content[10:])
            except OSError:
                pass    # the launcher was killed meanwhile
            return
        super().do_GET()

    def log_message(self, *args):
        pass


def manifest_tool(*args):
    return subprocess.run([sys.executable, "-I", str(TOOLS / "manifest.py"), *args],
                          check=True, capture_output=True, text=True).stdout


def load_manifest_tool():
    """tools/manifest.py as a module, for its signing."""
    spec = importlib.util.spec_from_file_location("manifest_tool", TOOLS / "manifest.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Publisher:
    """A small published game on a local server, for the tests of the launcher's
    update, which put launchers next to it."""

    def __init__(self, root):
        self.publish, self.game = root / "publish", root / "source"
        self.game.mkdir(parents=True)
        (self.game / "readme.txt").write_text("hello\n")
        key = root / "signing.key"
        self.public_key = manifest_tool("keygen", str(key)).strip().splitlines()[-1]
        self.secret = bytes.fromhex(key.read_text().strip())
        self.sign = load_manifest_tool().ed25519_sign
        manifest_tool("build", str(self.game), str(self.publish), "--key", str(key))
        self.server = http.server.ThreadingHTTPServer(
            ("127.0.0.1", 0), functools.partial(QuietHandler, directory=str(self.publish)))
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.base_url = f"http://127.0.0.1:{self.server.server_address[1]}/"

    def write_signed(self, name, data):
        (self.publish / name).write_bytes(data)
        (self.publish / f"{name}.sig").write_text(self.sign(self.secret, data).hex() + "\n")

    def offer(self, version, platform, content, changes=None):
        """Publishes `content` as the launcher of that version. `changes` has
        other values for keys of launcher.json. Returns the path of its chunk on the server."""
        digest = hashlib.sha256(content).hexdigest()
        (self.publish / "chunks" / digest).write_bytes(content)
        document = {"launcher_format": 1, "version": version,
                    "files": {platform: {"sha256": digest, "size": len(content)}}, **(changes or {})}
        self.write_signed("launcher.json", json.dumps(document).encode())
        return f"/chunks/{digest}"


def launcher_version(command):
    """The version and platform that a launcher prints."""
    output = subprocess.run([*command, "--version"], check=True, capture_output=True, text=True,
                            timeout=60).stdout
    return re.fullmatch(r"igwlegacy-launcher (\S+) \((\S+)\)", output.strip()).groups()


def test_self_update(launcher, work, check):
    """The launcher's update of itself, with a script as the newer launcher."""
    root = work / "self update"
    server = Publisher(root)
    own, platform = launcher_version([str(launcher)])
    major, minor, patch = (int(number) for number in own.split("."))
    # The higher one is lower when compared as text: 0.10.0 after 0.4.0.
    higher = f"{major}.{10 ** len(str(minor))}.0"
    lower = f"{major}.{minor}.{patch - 1}" if patch else (
        f"{major}.{minor - 1}.99" if minor else f"{major - 1}.99.99")
    updates = "does not update" not in subprocess.run(
        [str(launcher), "--help"], check=True, capture_output=True, text=True).stdout

    # Its own directory, so that it is clear what is left in there. Renamed by
    # the browser, as a second download is.
    home = root / "launcher"
    home.mkdir()
    installed = home / "igwlegacy-launcher (1)"
    game = root / "game"
    record = root / "record"
    original = launcher.read_bytes()

    def script(version=higher, says=None, then="exit 0"):
        return (f"#!/bin/sh\nif [ \"$1\" = --version ]; then\n"
                f"echo 'igwlegacy-launcher {says or version} ({platform})'\n{then}\nfi\n"
                f"printf '%s\\n' \"$@\" > '{record}'\nexit 7\n").encode()

    def run(*extra):
        """Runs a fresh copy of the launcher without a game. Returns its exit
        code and output; the script exits with 7."""
        installed.unlink(missing_ok=True)
        installed.write_bytes(original)
        installed.chmod(0o750)
        shutil.rmtree(game, ignore_errors=True)
        game.mkdir()
        record.unlink(missing_ok=True)
        return run_again(*extra)

    arguments = ["--headless", "--no-launch", "--dir", str(game), "--base-url", server.base_url,
                 "--public-key", server.public_key]

    def run_again(*extra):
        QuietHandler.requests.clear()
        result = subprocess.run([str(installed), *arguments, *extra], capture_output=True,
                                text=True, timeout=120)
        return result.returncode, result.stdout + result.stderr

    def only_synced():
        """Whether the launcher is as it was, with nothing next to it, and the
        game was synced."""
        return (installed.read_bytes() == original and list(home.iterdir()) == [installed]
                and (game / "readme.txt").is_file() and not record.exists())

    def not_updated(code, output, reason):
        return (code == 0 and only_synced()
                and re.search(f"Could not update the launcher: .*{reason}", output) is not None)

    if not updates:
        chunk = server.offer(higher, platform, script())
        old = home / f"{installed.name}.old"
        leftover = home / f"{installed.name}.123.new"
        for file in (old, leftover):
            file.write_text("not the launcher's\n")
            os.utime(file, (0, 0))
        for extra in ([], ["--no-self-update"], ["--after-update", lower]):
            code, _ = run(*extra)
            check(code == 0 and installed.read_bytes() == original and old.exists()
                  and leftover.exists() and (game / "readme.txt").is_file()
                  and not {"/launcher.json", chunk} & set(QuietHandler.requests),
                  f"a build that doesn't update itself only syncs{' with ' if extra else ''}"
                  f"{' '.join(extra[:1])}")
        (server.publish / "manifest.json").unlink()
        code, output = run()
        check(code == 1 and "the way it was installed" in output and "github.com" not in output,
              "a build that doesn't update itself has no download link in its errors")
        server.server.shutdown()
        return

    code, output = run()
    check(code == 0 and only_synced() and "Could not" not in output,
          "without launcher.json on the server, only the game is synced")

    chunk = server.offer(higher, platform, script(), {"unknown_key": {"a": 1}})
    code, _ = run()
    check(code == 7 and record.read_text().splitlines() == [*arguments, "--after-update", own]
          and not (game / "readme.txt").exists(),
          "a newer launcher is started with the same arguments and --after-update")
    check(installed.read_bytes() == script() and installed.stat().st_mode & 0o7777 == 0o750
          and list(home.iterdir()) == [installed],
          "it replaces the old one under its name and with its permissions")

    for version, what in ((own, "the same"), (lower, "a lower")):
        chunk = server.offer(version, platform, script(version))
        code, output = run()
        check(code == 0 and only_synced() and chunk not in QuietHandler.requests
              and "Could not" not in output, f"{what} version is no update")

    chunk = server.offer(higher, platform, script())
    code, output = run("--no-self-update")
    check(code == 0 and only_synced() and "/launcher.json" not in QuietHandler.requests,
          "--no-self-update only syncs")
    for version in (own, higher, "nonsense"):
        code, output = run("--after-update", version)
        check(code == 0 and only_synced() and "/launcher.json" not in QuietHandler.requests
              and "had no effect" in output, f"--after-update {version} doesn't update again")
    code, output = run("--after-update", higher, "--after-update", lower)
    check(code == 7 and f"Launcher updated from {lower} to {own}" in output
          and record.read_text().splitlines()[-6:] == ["--after-update", higher, "--after-update",
                                                       lower, "--after-update", own],
          "a launcher that was just updated can update again, and the last --after-update counts")

    signed = (server.publish / "launcher.json").read_bytes()
    (server.publish / "launcher.json").write_bytes(signed + b"\n")
    check(not_updated(*run(), "signature"), "a wrong signature is refused, and the game synced")
    for name in ("", ".sig"):
        shutil.copy(server.publish / f"manifest.json{name}", server.publish / f"launcher.json{name}")
    check(not_updated(*run(), "not a list of launchers"),
          "a manifest passed off as launcher.json is refused, and the game synced")

    chunk = server.offer(higher, platform, script())
    file = server.publish / chunk[1:]
    file.write_bytes(corrupted(script()))
    check(not_updated(*run(), "does not match"), "a wrong checksum is refused, and the game synced")
    file.write_bytes(script() + b"x")
    check(not_updated(*run(), "more data"), "a larger file is refused, and the game synced")
    file.unlink()
    check(not_updated(*run(), "HTTP status 404"),
          "a missing binary is only logged, and the game synced")

    for changes, reason, what in (
            ({"files": {}}, f"no launcher for {platform}", "no launcher for the platform"),
            ({"files": {platform: {"size": 0}}}, "malformed", "a malformed entry"),
            ({"version": "1.0"}, "no valid version", "a malformed version"),
            ({"launcher_format": 2}, "not a list", "another format")):
        server.offer(higher, platform, script(), changes)
        check(not_updated(*run(), reason), f"{what} is only logged, and the game synced")

    for content, reason, what in (
            (script(then="exit 3"), "exited with code 3", "fails at --version"),
            (script(says=lower), "says that it is", "has another version"),
            (script(then="exec sleep 60"), "didn't exit in time", "never exits"),
            (b"\x7fELF nonsense", "doesn't run here", "isn't a program")):
        server.offer(higher, platform, content)
        check(not_updated(*run(), reason), f"an update that {what} is refused, and the game synced")

    server.offer(higher, platform, script())
    if os.geteuid() == 0:
        print("skip  a directory that isn't writable: root can write to all of them")
    else:
        run("--no-self-update")
        home.chmod(0o555)
        result = run_again()
        home.chmod(0o755)
        check(not_updated(*result, "could not create"),
              "a directory that isn't writable is only logged, and the game synced")

    # Killed in the middle of the download.
    run("--no-self-update")
    chunk = server.offer(higher, platform, script())
    QuietHandler.stalled = chunk
    process = subprocess.Popen([str(installed), *arguments], stdout=subprocess.DEVNULL)
    leftover = home / f"{installed.name}.{process.pid}.new"
    for _ in range(100):
        if leftover.exists():
            break
        time.sleep(0.1)
    existed = leftover.exists()
    process.kill()
    process.wait()
    QuietHandler.stalled = None
    QuietHandler.resume.set()
    check(existed and installed.read_bytes() == original and run_again()[0] == 7,
          "a launcher killed during the download still starts and updates")
    others = home / f"{installed.name}.backup.new"
    others.write_text("not the launcher's\n")
    for file in (leftover, others):
        os.utime(file, (0, 0))
    run("--no-self-update")
    kept = leftover.exists()
    run_again()
    check(kept and not leftover.exists() and others.exists(),
          "old downloads of killed launchers are deleted, and nothing else")
    others.unlink()

    # A second launcher that was open replaces the file while this one, which
    # is still the old version, asks for launcher.json.
    run("--no-self-update")
    QuietHandler.requests.clear()
    QuietHandler.resume.clear()
    QuietHandler.stalled = "/launcher.json"
    process = subprocess.Popen([str(installed), *arguments], stdout=subprocess.DEVNULL)
    for _ in range(100):
        if QuietHandler.requests:
            break
        time.sleep(0.1)
    other = home / "other"
    other.write_bytes(script())
    other.chmod(0o750)
    other.replace(installed)
    QuietHandler.stalled = None
    QuietHandler.resume.set()
    check(process.wait(60) == 7 and chunk not in QuietHandler.requests,
          "a launcher that another one updated meanwhile is only restarted")

    # Runs with --version, but not after that.
    server.offer(higher, platform, script(then='chmod -x "$0"; exit 0'))
    code, output = run()
    check(code == 0 and "Could not restart the launcher" in output
          and (game / "readme.txt").is_file() and installed.read_bytes() != original,
          "if the new launcher can't be started, the old one syncs the game")

    # The game's manifest is one that this launcher can't use.
    manifest = (server.publish / "manifest.json").read_bytes()
    link = "https://github.com/igwlegacy/igwlegacy-launcher/releases/latest"
    for prepare, reason, what in (
            (lambda: server.write_signed("manifest.json", b'{"format": 3}'),
             "has a format that this launcher doesn't know", "an unknown manifest format"),
            (lambda: (server.publish / "manifest.json").unlink(),
             "HTTP status 404", "no manifest")):
        prepare()
        server.offer(higher, platform, script())
        check(run()[0] == 7, f"the launcher updates with {what} on the server")
        server.offer(higher, platform, script(then="exit 3"))
        code, output = run()
        check(code == 1 and reason in output and link in output
              and re.search("could not update itself: .*exited with code 3", output),
              f"the error for {what} says where to get a launcher and why it didn't update")
    server.write_signed("manifest.json", manifest)
    for name in ("", ".sig"):
        (server.publish / f"launcher.json{name}").replace(server.publish / f"manifest.json{name}")
    code, output = run()
    check(code == 1 and "unsupported manifest format" in output,
          "a launcher.json passed off as the manifest is refused")
    server.server.shutdown()


def test_update_to(launcher, newer, window, work, check):
    """A real launcher that updates itself to a real newer one, by the user agent
    of who fetches the game's manifest."""
    windows = launcher.suffix == ".exe"
    wine = ["wine"] if windows and os.name != "nt" else []
    server = Publisher(work / "update")
    old_version, platform = launcher_version([*wine, str(launcher)])
    new_version, new_platform = launcher_version([*wine, str(newer)])
    check(new_platform == platform, f"{old_version} and {new_version} are both for {platform}")
    server.offer(new_version, platform, newer.read_bytes())

    # With characters that no ANSI code page has together.
    home = work / "Spiel \u6f22\u5b57 \u00e4"
    home.mkdir()
    installed = home / f"igwl test (1){launcher.suffix}"
    shutil.copy2(launcher, installed)
    replaced = home / f"{installed.name}.old"
    # --after-update makes the window start without a click, as if an even older
    # launcher had been replaced by this one.
    options = ["--no-launch", "--base-url", server.base_url, "--public-key", server.public_key,
               *(["--after-update", "0.0.1"] if window else ["--headless"])]
    command = [*wine, str(installed), *options]
    QuietHandler.agents.clear()

    def synced_by():
        return [agent for path, agent in QuietHandler.agents if path == "/manifest.json"]

    def finished():
        return (home / "readme.txt").is_file() and bool(synced_by())

    if window:
        process = subprocess.Popen(command)
        try:
            for _ in range(600):
                if finished():
                    break
                time.sleep(0.1)
            # On Windows the new launcher is another process, and the old one ends.
            check(process.wait(30) == 0 if windows else process.poll() is None,
                  "the old process ended" if windows else "the process stayed the same")
        finally:
            process.kill()
            process.wait()
            if windows:
                subprocess.run([*wine, "taskkill", "/F", "/IM", installed.name],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    else:
        result = subprocess.run(command, capture_output=True, text=True, timeout=120)
        output = result.stdout + result.stderr
        check(result.returncode == 0, "the launcher exits with 0")
        check(f"Launcher updated from {old_version} to {new_version}" in output,
              "the output of the new launcher is passed on")
        if result.returncode != 0:
            print(output)
    check(finished() and synced_by() == [f"igwlegacy-launcher/{new_version}"],
          "the new launcher synced the game")
    check(installed.read_bytes() == newer.read_bytes(), "the new launcher replaced the old one")

    if window:
        # Its window was killed, which leaves nothing to test after it.
        server.server.shutdown()
        return
    # The replaced binary can't be deleted while the old process waits.
    result = subprocess.run(command, capture_output=True, text=True, timeout=120)
    check(result.returncode == 0 and not replaced.exists()
          and not list(home.glob("*.new")), "the next start leaves nothing of the update behind")

    # If the new launcher can't do its work, the caller has to notice.
    shutil.copy2(launcher, installed)
    (server.publish / "manifest.json").unlink()
    result = subprocess.run(command, capture_output=True, text=True, timeout=120)
    check(result.returncode == 1 and installed.read_bytes() == newer.read_bytes(),
          "the exit code of the new launcher is passed on")
    server.server.shutdown()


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
    chunk.write_bytes(corrupted(content))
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
    """Runs the checks and returns what failed."""
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("launcher", type=Path, help="the binary to test")
    parser.add_argument("retail", type=Path, nargs="?", help="a retail installation")
    parser.add_argument("--update-to", type=Path, metavar="LAUNCHER",
                        help="only test that the launcher updates itself to this newer one")
    parser.add_argument("--window", action="store_true",
                        help="with --update-to: in the window instead of with --headless")
    args = parser.parse_args()
    launcher = args.launcher.resolve()
    retail = args.retail.resolve() if args.retail else None
    work = Path(tempfile.mkdtemp(prefix="igwl-e2e-"))
    failures = []

    def check(condition, what):
        print(("ok    " if condition else "FAIL  ") + what)
        if not condition:
            failures.append(what)

    try:
        if args.update_to:
            test_update_to(launcher, args.update_to.resolve(), args.window, work, check)
            return failures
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
        chunk_path.write_bytes(corrupted(chunk_path.read_bytes()))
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

        test_self_update(launcher, work, check)
        test_sign_launcher(work, check)
        test_check_retail(launcher, work, retail, check)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return failures


if __name__ == "__main__":
    failed = main()
    if failed:
        sys.exit(f"{len(failed)} check(s) failed")
    print("all checks passed")
