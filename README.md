# igwlegacy-launcher

A game launcher: a small FLTK window that brings a local game directory in
sync with the copy published on a web server (like rsync, but over plain
HTTPS and with a GUI) and then starts the game.

It is written in C++11 and cross-compiles from Linux to Linux and Windows,
using **zig** as the cross toolchain and **CMake** as the build system.
Release builds are **bit-for-bit reproducible**: the same sources give the
same bytes on any machine, from any checkout path, at any time.

Nothing beyond [pixi](https://pixi.sh) has to be installed: it provides the
exact cmake, ninja, python and zig versions recorded in `pixi.lock`. All
libraries are git submodules below `vendor/`, so after cloning run:

```sh
git submodule update --init
```

## How syncing works

The server holds three things below a base URL:

```
<base>/manifest.json       every file of the game: path, size, SHA-256,
                           modification time, executable bit, and for
                           split files the list of their chunks
<base>/manifest.json.sig   Ed25519 signature of manifest.json (hex)
<base>/chunks/<sha256>     the content, named after its SHA-256
```

The server holds no file names: every file's content is stored in
`chunks/`, named after its SHA-256, and only the manifest says which path,
modification time and executable bit it gets when installed. A file of up
to 20 MB is a single chunk. The hosting provider refuses files larger than
that, so `tools/manifest.py` splits larger ones into consecutive chunks of
at most 20 MB, listed in order in the file's manifest entry. Chunks are
plain byte ranges of the file, not compressed, since the game's large files
are compressed already. The launcher downloads the chunks one after the
other and appends them, which gives back the original file. Being named
after their content, chunks never change once uploaded: identical data is
stored once, and a new release only adds the chunks that are new.

When Start is pressed (or with `--headless`), the launcher:

1. downloads `manifest.json` and its signature and verifies the signature
   against the public key compiled into it, before even parsing the JSON;
2. checks the local files: size first, then the SHA-256, which is cached in
   `<game>/.igwl-launcher/state.json` together with size and modification
   time so unchanged files are not hashed again on every start;
3. downloads what is missing or different into
   `.igwl-launcher/download.part` (a split file chunk by chunk, checking
   each chunk's size and hash as it arrives), verifies size and hash of the
   whole file and only then renames it into place, so an interrupted or
   corrupted download never replaces a working file. Content that is
   already on disk, in an identical file or one an earlier release had at
   another path, is copied from there instead of downloaded, checked the
   same way. Downloaded and already present files get the modification
   time and executable bit the manifest lists;
4. deletes files that an earlier manifest installed but the current one no
   longer lists. Files the launcher never installed (savegames, configs,
   mods) are never touched;
5. starts the program the manifest names for the platform (`launch.windows`
   or `launch.linux`) with the game directory as working directory, and
   closes.

The game directory defaults to the directory the launcher binary is in.
Every network or verification failure stops the sync with a message and
leaves the installed files as they were.

### How the launcher updates itself

Before all that, the launcher looks for a newer version of itself: the server
can also have a signed `launcher.json`, which names the newest launcher's
version and its binary for each platform. If the version is higher, the launcher

1. downloads the binary next to itself, as `<launcher>.<pid>.new`, and checks
   its size and SHA-256;
2. runs it with `--version`, to see whether it works here;
3. puts it in its own place, under the name it has. Windows can't overwrite a
   running program, so there the old one is renamed to `<launcher>.old`, which
   the new one deletes later;
4. restarts as the new launcher, which goes on with the sync.

If any of this fails, the launcher logs why and syncs the game as it is. A server
without a `launcher.json` offers no launcher, and only the game is synced.
[docs/proposal-self-update.md](docs/proposal-self-update.md) has the reasons
behind the details, and what later launchers must not change so that older ones
can still update to them.

TLS is handled by Schannel and the Windows certificate store on Windows,
and by a vendored mbedTLS on Linux, which uses the distribution's CA bundle
(found at runtime, or set with `SSL_CERT_FILE`). The signature is what makes
the content trustworthy, though: a compromised web server can withhold
updates but cannot get the launcher to install anything that was not signed
with the private key.

### The window

The launcher opens a compact 1024x319 window: the logo on the left and,
to its right, the server URL, Start, a progress bar for the whole sync and
a status line. While a sync runs, Start turns into Cancel.

Both this window and the full one below show the launcher's version in the
bottom right corner.

Clicking the logo four times in a row switches to the full window for
troubleshooting, which adds the log (selectable and copyable), a progress
bar for the current file and a separate Quit/Cancel button. A sync in
progress carries on across the switch. The full window lasts until the
launcher is closed; the next start opens the compact one again.

Both windows, as well as dialogs such as the one reporting a failed
update, use the colours of the logo (`Theme` in `src/gui.cpp`).

The logo (`assets/logo_flat.png`) is compiled into the binary by
`cmake/EmbedFile.cmake`, so the launcher stays a single file.

The Windows executables carry `assets/logo.ico` as their icon, through the
resource script `src/icon.rc`. The launcher loads the same resource again
for its windows and dialogs, so their title bars and taskbar buttons show it
too. The `.ico` is generated from `assets/logo.png`; the command to
regenerate it is in `src/icon.rc`.

### Command line

```
igwlegacy-launcher [--headless] [--no-launch] [--dir PATH]
                   [--base-url URL] [--public-key HEX] [--no-self-update]
                   [--after-update VERSION] [--version] [--help]
igwlegacy-launcher --check-retail PATH
```

`--headless` syncs without a window and prints progress, `--no-launch`
skips starting the game. `--base-url` and `--public-key` override the
configured values for one run, which is mostly useful for testing.

`--no-self-update` keeps the launcher from updating itself for one run.
`./dev.py run` passes it, so that the published launcher doesn't replace the
build. `--after-update` is what the launcher restarts itself with: it starts
at once, without waiting for Start.

`--check-retail` checks retail's 20 `.pk3` files in the `base/` of the game
installed in `PATH` against the SHA-256 checksums of
the Steam version and exits with 0 only if all of them are there and right.
It names each file that is missing or different, changes nothing and needs
no network. The copies that retail's dedicated server has of some of them
aren't checked, as igwlegacy's server uses those in `base/`. The checksums are `assets/igw-steam-31700-11348.sha256`, a copy of the file
in igwlegacy's `docs/checksums/`, and are compiled into the launcher.

### Configuration

These CMake cache variables in `CMakeLists.txt` are compiled into the binary:

| Variable                   | What it is                                           |
| -------------------------- | ---------------------------------------------------- |
| `IGWL_BASE_URL`            | Default base URL of the published game               |
| `IGWL_MANIFEST_PUBLIC_KEY` | 64 hex digits, the Ed25519 public key                |
| `IGWL_SELF_UPDATE`         | `OFF` for packages, which something else updates: the launcher then never replaces itself |
| `IGWL_VERSION`             | Another version than that of `project()`, only for tests |

A build without a public key still succeeds (with a configure warning), but
the launcher then refuses to sync and doesn't update itself.

The server can be changed in the window's "Server URL" field. When Start is
pressed with a changed value, it is saved next to the launcher binary in
`igwlegacy-launcher-config.json`:

```json
{
  "base_url": "https://mirror.example.org/igwlegacy/"
}
```

Clearing the field returns to the compiled-in default and removes the
entry. The server is taken from `--base-url`, else from this file, else
from `IGWL_BASE_URL`. Whatever server is used, the manifest still has to be
signed with the compiled-in key, so a mirror can serve the game but cannot
change it. The sync never overwrites or deletes the config file or the
launcher binary, even if a manifest lists them.

### Publishing

`tools/manifest.py` creates keys and manifests. It is plain Python 3 without
dependencies (Ed25519 included), so it also runs on the web server.

```sh
# once: create the signing key and put the printed public key into
# IGWL_MANIFEST_PUBLIC_KEY; keep the private key secret, off the web server
./tools/manifest.py keygen ~/igwlegacy-signing.key

# per release: write the game into <publish>, split and signed
./tools/manifest.py build <game> <publish> --key ~/igwlegacy-signing.key \
    --launch-windows game.exe --launch-linux game.sh
./tools/manifest.py verify <publish> --public-key <hex>   # optional
# upload <publish>/ to the base URL; manifest.json and manifest.json.sig last
```

`<game>` is the game directory as it should end up on the players'
machines. `build` stores the content of its files in `<publish>/chunks/`,
splitting those larger than 20 MB, and writes the signed manifest with
each file's path, modification time and executable bit. It removes the
chunks the new manifest no longer uses (`--keep-unreferenced` keeps them),
so `<publish>` is an exact copy of what the server needs; chunks that exist
already are not rewritten and keep their modification time, so upload
tools can skip them. `--chunk-size`
changes the 20 MB limit (in bytes; the default is 20,000,000, below the
limit whether it means MB or MiB). `verify` reassembles every file from
`<publish>` like the launcher does and reports anything larger than the
limit.

Uploading new chunks before the manifest keeps the server consistent for
launchers syncing meanwhile. If unused chunks are deleted on the server
only after the new manifest is up, even launchers still working from the
previous manifest finish their sync.

`sign-launcher` adds the launcher itself to `<publish>`:

```sh
./tools/manifest.py sign-launcher <publish> --binaries dist --version 0.5.0 \
    --key ~/igwlegacy-signing.key
```

It writes the four binaries of `./dev.py dist` to `<publish>/chunks/` and their
version, sizes and checksums to the signed `launcher.json`, after checking that
each binary has that version and the right platform. `build` keeps them, and
`verify` checks them too. igwlegacy's `./dev.py deploy` uses it to publish the
launcher with the game. Launchers from 0.5.0 on
[update themselves](#how-the-launcher-updates-itself) with it.

#### Releasing the launcher

```sh
./deploy.sh 0.6.0      # raise the version to 0.6.0 and release it
./deploy.sh            # release the version in CMakeLists.txt, or go on after a failure
./deploy.sh --dry-run  # only check, build and test
```

builds and tests the launcher here, pushes `main` and runs igwlegacy's
`./dev.py deploy`, which signs the launcher and puts it online for the launchers
that update themselves. It expects igwlegacy's checkout next to this one. As
`deploy` also publishes the game and the website, the script stops if they differ
from those online, unless `--with-game` is given.

Last, it has CI publish the same version on GitHub, for new players, and doesn't
wait for that; `--no-github` leaves it out. So CI's tests on Windows only finish
once players have the launcher. If they fail, there is no release on GitHub, but
the launcher on igwlegacy.com stays until a higher version replaces it.

Files with the executable bit set below `<game>` are marked as executable
in the manifest, and the launcher sets the bit on Linux. Paths that cannot
exist on both Windows and Linux (reserved names like `CON`, characters such
as `:` or `\`, names differing only in case) are rejected by the launcher.

### Limitations

* No rollback protection: an attacker who controls the server can serve an
  older, validly signed manifest. Only content signed with the key installs.
* The launcher must not be listed in the game's manifest; the running
  binary and its config file are skipped if they are. Launchers up to 0.4.0
  don't update themselves and have to be replaced by hand.
* A changed file is downloaded completely (all of its chunks, if split);
  there is no delta transfer. Only content identical to a whole local file
  is copied instead; chunks shared by otherwise different files are
  downloaded for each of them.
* Launchers older than manifest format 2 refuse it with "unsupported
  manifest format", and have to be replaced by a current one.

### Testing

```sh
./tools/e2e-test.py build/linux-64-debug/bin/igwlegacy-launcher
./tools/e2e-test.py build/linux-64-release/bin/igwlegacy-launcher <retail>  # see below
```

publishes a small signed test game with a small chunk size, so that it has
single-chunk and split files, serves it on `127.0.0.1` and runs the launcher
headless against it: download and reassembly, modification times and the
executable bit, rerun, repair, copying identical and moved files instead of
downloading them again, a file growing beyond the chunk size, removal
of dropped files, launch, the server URL from the config file, and refusal
of tampered manifests and chunks. It also tests `sign-launcher` with made-up
binaries, and the launcher's update of itself with a script as the newer
launcher. CI runs it on the linux-64 release binary and on a build with
`IGWL_SELF_UPDATE=OFF`, for which it tests that there is no update.

```sh
./tools/e2e-test.py <launcher> --update-to <newer launcher> [--window]
```

has a real launcher update itself to another one, which is built in a directory
of its own with `-DIGWL_VERSION=999.0.0` (see
[Using CMake directly](#using-cmake-directly)). It also runs on Windows, and for
an `.exe` on Linux with wine, where `TMPDIR` must not be on a tmpfs. With
`--window`, the launcher does it in its window; use `xvfb-run` for that. CI does
this for `linux-64` on Linux and for both Windows platforms on Windows, also with
the last published launcher from 0.5.0 on.

It also tests `--check-retail`, with files of the right names and wrong
contents. Only with `<retail>`, the directory of a retail installation, does
it test that retail's own files are accepted and that a single changed byte
is noticed. CI doesn't have these files and skips that. A debug build takes
half a minute to hash them, a release build one second.

## Quick start

```sh
./dev.py build              # debug build for the host platform
./dev.py build -r -a        # release build for every supported platform
./dev.py build -t win-64    # debug build for 64 bit Windows only
./dev.py build -t           # list the platforms -t accepts
./dev.py run -r             # build for the host and run the binary
./dev.py run -t win-64      # build for Windows and run it through wine
./dev.py dist               # release build of everything into ./dist
./dev.py dist -t win-64     # the same for 64 bit Windows only
./dev.py repro              # dist, then check an independent build matches
./dev.py repro -t win-64    # the same for 64 bit Windows only
./dev.py clean              # remove build/ and dist/
```

`dev.py` always re-executes itself through `pixi run --locked`, even if a
cmake, ninja or zig is installed system-wide. A different zig release
produces different bytes, so only the pinned toolchain gives reproducible
output. Build trees end up in `build/<platform>-<config>/` and each one
installs into `build/<platform>-<config>/install/`.

## Platforms

| Platform   | zig triple              | Runs on                                    |
| ---------- | ----------------------- | ------------------------------------------ |
| `linux-64` | `x86_64-linux-gnu.2.17` | x86_64 Linux with glibc 2.17 or newer      |
| `linux-32` | `x86-linux-gnu.2.17`    | i686 Linux with glibc 2.17 or newer        |
| `win-64`   | `x86_64-windows-gnu`    | 64 bit Windows 10+, or 7/8 with the UCRT   |
| `win-32`   | `x86-windows-gnu`       | 32 bit Windows 10+, or 7/8 with the UCRT   |

They are defined in `cmake/targets.json`, which both the toolchain file and
`dev.py` read, so the two cannot drift apart. Adding a platform is a matter
of adding an entry there.

* **glibc 2.17** is pinned in the Linux triples. Without the suffix zig would
  target the glibc of the build machine, and the result would refuse to start
  on anything older.
* **Windows uses the mingw-w64 (`gnu`) ABI**, which keeps the project at
  C++11 with zig's own libc++ linked statically and needs no SDK download.
  The C runtime is Microsoft's UCRT (the `api-ms-win-crt-*` imports): built
  into Windows 10 and later, and available for Windows 7/8 through the
  Universal C Runtime update (KB2999226).
* **`"cpu": "baseline"`** pins the instruction set. For a native target zig
  would otherwise default to the build machine's CPU, which makes the output
  depend on the hardware that built it.

libc++ and libc++abi are linked statically on every target, as are all
vendored libraries. On Windows the binaries depend on system DLLs only; on
Linux on the C library and on the X11 libraries every desktop has
(`libX11`, `libXrender`, `libXft`, `libfontconfig`), see below.

## Vendored libraries

| Submodule                    | Used for                                           |
| ---------------------------- | -------------------------------------------------- |
| `vendor/fltk`                | The GUI (X11 + Xft on Linux, GDI+ on Windows), and the logo through its bundled libpng and zlib |
| `vendor/curl`                | HTTP(S), built static and HTTP-only                |
| `vendor/mbedtls`             | SHA-256 everywhere, TLS for curl on Linux          |
| `vendor/monocypher`          | Ed25519 signature verification (RFC 8032)          |
| `vendor/json`                | nlohmann/json, parsing the manifest                |
| `vendor/filesystem`          | ghc::filesystem, `std::filesystem` for C++11       |
| `vendor/xorgproto`, `vendor/libx11`, `vendor/libxrender`, `vendor/libxft`, `vendor/fontconfig`, `vendor/freetype` | Headers only, for linking against the system's X11 libraries |

`cmake/Vendor.cmake` builds them and pins every option they read, so the
build never depends on a library default or on something found on the build
machine. To update one, check out a newer release tag inside the submodule
and commit the new gitlink.

### Linking X11 without a sysroot

zig ships a glibc for every target but no X11. The launcher has to use the
X11 libraries of the system it runs on anyway, so it only needs something to
link against at build time. `cmake/LinuxSysroot.cmake` assembles that in the
build directory: the headers from the submodules above (plus the few that
upstream generates at configure time), and stub shared libraries with the
real sonames that export the right function names but contain nothing. The
binary ends up with the usual `DT_NEEDED` entries and the dynamic loader
picks up the real libraries at runtime. CMake's stock `FindX11`,
`FindFreetype` and `FindFontconfig` then work unchanged for FLTK.

The exported symbol lists live in `cmake/linux-stubs/*.symbols` and are
created by `tools/gen-linux-stub-symbols.py` from the libraries of a Linux
machine. Since these libraries only ever add functions, a list taken from a
recent system covers every function FLTK calls on older ones too.

## Reproducible builds

The goal is that `./dev.py dist` writes the same `dist/SHA256SUMS` on every
machine. What makes that hold:

| Input that could leak        | How it is kept out                                        |
| ---------------------------- | --------------------------------------------------------- |
| Compiler version             | zig pinned in `pixi.lock`, checked against `targets.json` |
| Build machine CPU            | `-mcpu=baseline`                                          |
| Checkout and build paths     | `-ffile-prefix-map` for the source and build directories  |
| zig install path in libc++   | Release builds are stripped (`-s`)                        |
| `__DATE__` / `__TIME__`      | `-Werror=date-time`                                       |
| PE link timestamp            | zig's linker writes a content hash there instead          |
| Stale install artifacts      | install and dist trees are recreated on every run         |
| `CFLAGS`, `CPATH` and others | `dev.py` drops them from the environment                  |
| Values in CMake's cache      | `dev.py` resets the configuration and the compiler flags on every run |

The zig version check lives in `cmake/ZigToolchain.cmake`: configuring with
any zig other than the one in `targets.json` fails, unless
`-DIGWL_ALLOW_ANY_ZIG=ON` is passed (e.g. while trying out an upgrade). To
move to a new zig, update `pixi.toml`, `pixi.lock` and `targets.json`
together.

Stripping matters more than it looks: zig compiles its libc++ with debug
info even in optimised builds, and that debug info holds the absolute path of
the zig installation, which is the pixi environment inside this checkout.
Debug and RelWithDebInfo builds keep their symbols and are therefore only
reproducible from the same path.

### Checking it

```sh
./dev.py repro
```

runs `dist`, then builds everything a second time from a copy of the sources
at a different path, with a pixi environment of its own and empty zig caches,
so zig's libc++, libc++abi and libc startup code are compiled from scratch
rather than reused. That build also gets compiler flags and a broken header
through its environment, which have to be ignored. It fails if any artifact differs and keeps both trees
around for inspection (e.g. with `diffoscope`). The copy includes
uncommitted changes, so it can be run before committing.

CI runs `./dev.py repro -t <platform>` for every platform on a runner of its
own, in parallel. A single-platform `dist` writes a `SHA256SUMS` with just
that platform's line, so a final job, which waits for all tests, concatenates
and sorts the four into the same `dist/` a full local `./dev.py dist` gives,
uploads it and, when started with `publish-release`, publishes it as the GitHub
release.

## Using CMake directly

`dev.py` is only a convenience layer; the plain CMake invocation, from
inside `pixi shell`, is:

```sh
cmake -S . -B build/win-64-release -G Ninja \
      --toolchain cmake/ZigToolchain.cmake \
      -DIGWL_TARGET=win-64 \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build/win-64-release
```

## How the cross compilation works

CMake expects one executable per tool, while zig exposes everything as
sub-commands of a single binary. The toolchain file therefore generates small
shim scripts (`zig-cc`, `zig-cxx`, `zig-ar`, `zig-ranlib`, `zig-rc`) into the
build directory and pins the target triple and CPU inside them, so they apply
to compiling and linking alike. Beyond that it only tells CMake which system
it builds for and keeps `find_package` away from host libraries.

Because the triple lives in those shims rather than on the compile command
lines, ninja cannot see it change. `dev.py` records the inputs from
`targets.json` per build directory and discards the directory when they
change, instead of reporting "no work to do" against stale artifacts. It does
the same when the toolchain file changes, since the compiler flags it sets
only seed the CMake cache of a new build directory.

One flag the toolchain adds to Debug builds is `-fsanitize-trap=undefined`.
zig enables UBSan in debug builds and links its own runtime for it, and that
runtime needs a newer glibc than the one pinned. Trapping keeps every check
without the runtime: a violation becomes an illegal instruction instead of a
printed diagnostic. The flag must not reach other configurations: zig reads
it as a request to turn the checks on, so it would add them to release
builds as well. curl is built without the alignment check, because wine's
`getaddrinfo()` returns misaligned list entries that would trip it.

## Layout

| Path                       | What it is                                               |
| -------------------------- | -------------------------------------------------------- |
| `src/`                     | The launcher: `gui`, `sync`, `download`, `manifest`, `settings`, `http`, `crypto`, `hash_file`, `retail`, `self_update`, `platform`, `assets.h` |
| `vendor/`                  | The libraries, as git submodules                         |
| `assets/logo_flat.png`     | The logo shown in the window, embedded at build time     |
| `assets/logo.png`          | The square logo `assets/logo.ico` is generated from      |
| `assets/logo.ico`          | Icon of the Windows executables (`src/icon.rc`)          |
| `assets/igw-steam-31700-11348.sha256` | Checksums of the Steam version's files, embedded at build time |
| `docs/`                    | Proposals                                                |
| `CMakeLists.txt`           | The project, including configuration and reproducibility flags |
| `cmake/Vendor.cmake`       | Builds the vendored libraries with pinned options        |
| `cmake/EmbedFile.cmake`    | Turns a file into a C++ array (the logo, the checksums)  |
| `cmake/LinuxSysroot.cmake` | X11 headers and link stubs for the Linux targets         |
| `cmake/linux-stubs/`       | Symbol lists the link stubs are generated from           |
| `tools/manifest.py`        | Key generation, manifest building and signing            |
| `tools/e2e-test.py`        | End-to-end test against a local HTTP server              |
| `tools/gen-linux-stub-symbols.py` | Regenerates `cmake/linux-stubs/`                  |
| `cmake/ZigToolchain.cmake` | Toolchain file that turns `zig cc` / `zig c++` into a cross compiler |
| `cmake/targets.json`       | Platforms, zig triples, CPU baseline and the pinned zig version |
| `cmake/zig-wrapper.sh.in`  | Template of the generated compiler shims                 |
| `dev.py`                   | Thin wrapper around the CMake commands                   |
| `deploy.sh`                | Releases the launcher on igwlegacy.com and GitHub        |
| `pixi.toml`, `pixi.lock`   | The pinned toolchain                                     |
