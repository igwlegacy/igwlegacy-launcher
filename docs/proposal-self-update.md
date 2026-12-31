# Proposal: let the launcher update itself

Goal: players download the launcher once. From then on it replaces itself with
the newest release when they press Start, before it syncs the game, and without
asking.

Status: implemented, but no launcher with it is released yet. Of the
[steps](#steps), releasing it (6) and what follows are left, and of the
[checks](#checks) those by hand.

## Summary

- The server gets a small signed file, `launcher.json`, with the newest
  launcher's version and the SHA-256 of its four binaries. They are among the
  chunks, like the game's files.
- Start fetches it first. If it names a newer version, the launcher downloads
  the binary for its platform, checks it, puts it in its own place, restarts
  and goes on with the sync. The player presses Start once.
- If anything about the update fails, the launcher logs it and syncs the game
  as today.
- It comes before the game's manifest and doesn't depend on it. So a launcher
  that is too old for a new manifest format, or whose server address is about to
  change, still gets its update.
- Launchers up to 0.4.0 can't do any of this. Their players have to download the
  launcher by hand once more.

## launcher.json

```json
{
 "files": {
  "linux-x86": {"sha256": "26eb607e...", "size": 3152012},
  "linux-x86_64": {"sha256": "cf63014d...", "size": 3141608},
  "windows-x86": {"sha256": "0317e09a...", "size": 2831360},
  "windows-x86_64": {"sha256": "c8655a47...", "size": 2844672}
 },
 "launcher_format": 1,
 "version": "0.5.0"
}
```

- It is `<base>/launcher.json`, with its Ed25519 signature in
  `launcher.json.sig`, as with `manifest.json`. A binary is
  `<base>/chunks/<sha256>`. Each has about 3 MB, so none needs splitting.
- The platforms have the names that `--version` prints. A launcher only takes
  the binary of its own, so a 32-bit one stays 32-bit.
- **Same key as the game's.** Whoever has it can already run code on the
  players' machines, through the game's executables. A second key next to it on
  the same machine would protect nothing.
- The file has `launcher_format` and not `format`, so that neither signed file
  can be passed off as the other: `parse_manifest()` refuses one without
  `format`, and the launcher refuses a `launcher.json` without
  `launcher_format`.
- **Format 1 is forever.** Every launcher from the first one with this has to be
  able to read the file, however old it is. Keys may be added, and unknown ones
  are ignored, but none is changed or removed.
- `version` is three numbers, compared as numbers. Only a higher one than the
  launcher's own is an update, so a server can't bring back an old launcher. To
  take a broken release back, we publish the previous code with a higher number.

## The update

Start, or `--headless`, begins with this:

1. Fetch `launcher.json` and its signature from the server in use, and check the
   signature before parsing. "HTTP status 404" means that the server offers no
   launcher, such as a mirror with only the game.
2. If its version isn't higher, go on with the sync.
3. Download the binary next to the launcher, as `<launcher>.<pid>.new`. It has
   to be on the same drive for the renaming, which the game's directory needn't
   be with `--dir`. The file is created anew, never opened if it exists, so that
   two launchers can't write into the same one.
4. Check its size and SHA-256, give it the permissions of the old binary, and
   flush it to the disk. Without the latter, a power cut can leave an empty file
   under the launcher's name, and nothing repairs the launcher as it repairs the
   game.
5. **Run it with `--version`**, with a time limit of 10 seconds. It has to exit
   with 0 and print the expected version and platform. That shows before the
   switch if it can't run here, such as with a library missing or a virus
   scanner in the way.
6. Put it in place and restart, see below. Cancel works up to here.

If the launcher's file is the new one already, as another launcher that was open
at the same time was faster, only steps 5 and 6 are left, without the replacing.

The launcher keeps the name and place it has, also if the browser saved it as
`igwlegacy-launcher (1).exe`. So shortcuts go on working.

### Replacing the binary

| | how |
| --- | --- |
| Linux | rename the new file over the old one, in one step. The running process keeps the old one |
| Windows | rename the running `.exe` to `<launcher>.old`, then the new one to the launcher's name |

Windows refuses to delete or overwrite a running `.exe`, but allows renaming it.
Wine does the same, which was tried with launcher 0.3.0.

- If the second renaming fails on Windows, the first one is undone. Virus
  scanners often hold a new file for a moment, so each is tried again for up to
  3 seconds. Only a crash right between the two leaves no launcher under its
  name, and `<launcher>.old` then has the old one.
- `<launcher>.old` can't be deleted before the old process is gone. So the
  launcher tries it at each start and after each sync, and ignores a failure. At
  each start it also deletes `<launcher>.*.new` files older than a day, which
  killed launchers left behind.
- The path of the launcher is the one that `main()` finds at startup. On Linux,
  `/proc/self/exe` ends in ` (deleted)` once the file is replaced, so it must
  not be read again.
- The name of the new file must not have "update", "setup", "install" or "patch"
  in it. Our 32-bit `.exe` has no application manifest, and Windows can take
  such a program for an installer and ask for administrator rights in step 5.

### Restarting

- The new launcher gets the same arguments and `--after-update <old version>`.
  With that option, it
  - starts at once, without waiting for Start
  - logs "Launcher updated from 0.5.0 to 0.6.0" and looks for an update again,
    if its own version is higher than the old one. After
    [the move](#moving-the-server-and-changing-the-key), the first update may be
    an old one that only knows the new address, and the newest is found there
  - logs that the update had no effect and goes on with the sync, if its version
    isn't higher. So a replacement that doesn't work can't make it restart
    forever.
- If there is a second update, another `--after-update` is appended. The last
  one counts.
- **Every later launcher has to accept all options of the older ones**, not only
  `--after-update`, and read their config file with the same meaning. Otherwise
  an update that nobody asked for breaks shortcuts, scripts and saved mirrors.
- If `--base-url` was given and the player then changed the address in the
  window, the new address is appended as another `--base-url`, as the last one
  counts. Without `--base-url`, nothing is appended: the changed address is
  saved already, and a new default has to take effect.
- **Linux:** `execv()` from the main thread, after the worker thread has ended
  and the window is closed. The process stays the same, so a script or Steam
  goes on waiting for the right one.
- **Windows:** `CreateProcessW()` with the original command line from
  `GetCommandLineW()`, as `argv` loses characters outside the ANSI code page.
  With `--headless`, the old process passes on its output handles, waits for the
  new one and exits with its exit code. Otherwise it ends at once.
- If the restart fails, the old process goes on with the sync. The next start is
  the new launcher.

## When it fails

| what | what happens |
| --- | --- |
| no `launcher.json` on the server | nothing is logged, and the sync goes on |
| network error, wrong signature, wrong checksum, malformed file | logged, and the sync goes on |
| the launcher's directory isn't writable, or the disk is full | the same |
| the new binary doesn't pass `--version` | the same, and the new file is deleted |
| cancelled | the whole sync is cancelled |

Going on is safe, since the game has its own signature. Stopping would lock
players out of a game that works, because of an update they may not need.

There are two cases where they do need it, and the error then has to help:

- **The manifest has a format that this launcher doesn't know.** The error says
  that a newer launcher is needed, instead of only "unsupported manifest
  format".
- **The server has no manifest**, as after
  [the move](#moving-the-server-and-changing-the-key). The error says that the
  address is wrong or a newer launcher is needed, instead of only "HTTP status
  404".

Both also say where to download the launcher and, if an update failed, why.

## For the player

- The status line says "Updating the launcher to 0.6.0", and the progress bar
  shows the download. Then the window closes, opens again and syncs. The full
  window for troubleshooting comes back as the compact one.
- There is no question and no setting. `--no-self-update` turns it off for one
  run. `./dev.py run` passes it, so that a build from an old commit isn't
  replaced by the published one.
- A build without a public key never updates itself.

### Turning it off in a build

The CMake variable `IGWL_SELF_UPDATE` is `ON` by default, and so in our
releases. `-DIGWL_SELF_UPDATE=OFF` is for those who package the launcher, such
as for a Linux distribution: the package manager updates it there, and a
launcher run as root would replace the package manager's file.

- Such a launcher never fetches `launcher.json`, never replaces its own binary
  and doesn't clean up `.old` and `.new` files. The code for it isn't compiled
  in.
- It still syncs the game as always.
- It accepts `--no-self-update` and `--after-update`, so that scripts work with
  every build. The first changes nothing, and the second only starts the sync.
- If the manifest is missing or has a format it doesn't know, the error says to
  update the launcher the way it was installed, and has no download link.
- `--help` says that the build doesn't update itself. `--version` stays the
  same, as step 5 of [the update](#the-update) compares its output.

## Publishing

`./dev.py deploy` in igwlegacy builds the launcher, signs it and puts it online
together with the game. The key stays on our machine, where `deploy` already
signs the game with it, and doesn't go to GitHub. So a release is:

1. Raise the version and let CI publish the GitHub release.
2. Run `./dev.py deploy` in igwlegacy, with the launcher's checkout at the
   release's commit.

Every deploy replaces the whole site, so each one has to include the launcher,
12 MB in total. `deploy` compares the version in the checkout's `CMakeLists.txt`
with that of the `launcher.json` online:

| the checkout's version | what `deploy` does |
| --- | --- |
| higher, and released on GitHub | builds, compares, signs and publishes it |
| higher, but not released yet | keeps the launcher that is online, and says so |
| the same or lower | keeps the launcher that is online |
| below 0.5.0, with none online | publishes none, as these can't update themselves |

So work on the launcher doesn't get in the way of deploying the game, and one
version is always the same bytes for all players.

- **A new launcher** is built with `./dev.py dist` in the launcher's checkout.
  Its `SHA256SUMS` has to be the same as the release's, as the builds are
  reproducible. Otherwise `deploy` stops before it uploads anything: the
  checkout is at another commit or has changes, or a binary was changed on
  GitHub or in CI. `--keep-launcher` deploys the game anyway, with the launcher
  that is online, if there is one.
- **The launcher that is online** is downloaded from there with its signed file
  and published again as it is. The signature and the checksums are checked, so
  the server needn't be trusted.
- If there is no `launcher.json` online, as before the first time, any version
  from 0.5.0 on counts as higher. If it can't be fetched for another reason than
  "HTTP status 404", `deploy` stops, so that it can't take the launcher offline
  by mistake. It also stops if it can't ask GitHub for the release.
- `deploy` always publishes the game as well, as it is in igwlegacy's checkout.
  There is no command for the launcher alone.

The comparison was tried with 0.4.0: all four binaries, built locally from
f6ebcf9, are the same as the published ones.

`deploy` uses `tools/manifest.py` for this, as for the game:

- `sign-launcher <publish> --binaries DIR --version 0.5.0 --key KEY` copies the
  four binaries to `<publish>/chunks/` and writes `launcher.json` and its
  signature. It fails unless all four are there and each has the given version
  and its own platform in it. Both are plain text in the binaries, so it doesn't
  have to run them.
- `verify` also checks a `launcher.json` in the directory, with its signature
  and its chunks. `deploy` runs it before each upload, with the public key from
  the checkout's `CMakeLists.txt`. So it also notices a signing key that the
  launchers don't know.
- `build` deletes chunks that the manifest doesn't use. It has to keep those of
  a `launcher.json` in the same directory.

The website's link stays the one to the newest GitHub release.

This is for as long as `./dev.py deploy` exists. igwlegacy's
`docs/proposal-versions.md` replaces it with `./dev.py publish` and the
directory `../igwlegacy-site`, which holds all that is online. The launcher is
then signed into that directory in the same way, and needn't be downloaded to
keep it.

## Moving the server and changing the key

igwlegacy's `docs/proposal-versions.md` moves the game from
`igwlegacy.com/latest/` to `dl.igwlegacy.com`, and today's launchers then stop
with "HTTP status 404". With this, they don't have to:

- **The update has to be out before the move**, in a release that still uses
  `igwlegacy.com/latest/`.
- After the move, `igwlegacy.com/latest/` keeps `launcher.json`, its signature
  and the four binaries, but no game. An old launcher finds its update there,
  restarts and uses the new address.
- These files never have to change again. Any launcher that knows the new
  address will do, as it gets further updates from there.
- At the new address, `launcher.json` is directly below
  `https://dl.igwlegacy.com/`, next to `chunks/`, and not in the directory of a
  build. An old release of the game doesn't come with an old launcher.
- `proposal-versions.md` has to say so: `latest/` isn't taken offline as a
  whole, and `deploy.py dl` counts the launcher's binaries as used chunks.
- It also has the launcher append the build and the target to the server
  address. A `base_url` saved before, or a `--base-url` in a shortcut, names the
  directory with the `manifest.json` itself. Both have to go on working after
  the update, which `proposal-versions.md` has to settle before the move.

The signing key can be changed in the same way: the launcher with the new key
also gets a new address, and the last `launcher.json` that is signed with the
old key stays at the old one. If the old key was stolen, this doesn't help, as
the thief can sign launchers too.

[proposal-retail-import.md](proposal-retail-import.md) also gains from it: new
installations need a launcher that can import retail's files, and every launcher
from 0.5.0 on becomes one by itself.

## Steps

1. `manifest.py`: `sign-launcher`, and the changes to `build` and `verify`.
   Implemented.
2. The launcher: the check, the download and the replacement in a new
   `src/self_update.cpp`, the restart in `src/platform.cpp`, the two options and
   `IGWL_SELF_UPDATE`, with its row in the README's table. `download_chunk()`
   moves out of `src/sync.cpp`, so that both use it. The CMake variable
   `IGWL_VERSION` overrides the version of `project()`, only for
   [the checks](#checks). Implemented.
3. The window: the status and the restart. Implemented.
4. The CI jobs that update real launchers, on Linux and Windows. Implemented.
5. igwlegacy's `tools/deploy.py`, which builds, signs and publishes the
   launcher. Implemented.
6. Release it as 0.5.0, deploy it, and say on the website that players of older
   launchers have to download it once.
7. Release 0.5.1 soon after, even without other changes. It is the first real
   update, and a mistake in the updating is best found while few have it.
8. The import of retail's files and the move of the server only come after that.

## Rejected

- **Only showing that there is a new version:** much less code, but players have
  to act each time, and those who don't are stuck at the next change of the
  format or the address.
- **Listing the launcher in the game's manifest:** a launcher that can't read
  the manifest couldn't update itself, which is when it matters most. Each
  release of the launcher would also need a new manifest for every build of the
  game.
- **Asking GitHub for the newest release:** its files aren't signed with our
  key, so whoever gets into the GitHub account could run code on every player's
  machine. Mirrors wouldn't work either.
- **Signing in CI:** the key would be on GitHub, with the same result.
- **A separate updater program:** it would have to be updated as well, and the
  launcher would no longer be a single file.
- **Checking when the window opens:** the launcher uses no network before Start
  today, and the player could press Start while it is being replaced.
- **Comparing checksums instead of versions:** the launcher would also go back
  to an older release, and replace every build of our own.
- **Reaching launchers up to 0.4.0 through the game's manifest:** they never
  replace their own file. The manifest could have them install a second launcher
  and start it instead of the game, but the player's shortcut would keep opening
  the old one.

## Checks

`tools/e2e-test.py`, with a key of its own. The update is a script that prints
the right line for `--version` and otherwise records its arguments:

- a higher version replaces the launcher under its own name, also a renamed one
  with a space in it, keeps its permissions, and gets the original arguments and
  `--after-update`
- `0.10.0` is higher than `0.9.0`. The same and a lower version change nothing,
  and no binary is downloaded
- a wrong signature, a `manifest.json` passed off as `launcher.json` and the
  other way round, a wrong checksum, a file larger than listed, no entry for the
  platform and unknown keys: the launcher stays as it is or updates, as
  described above, and the game is synced in each case but that of the swapped
  manifest
- an update that fails at `--version`, prints another version or never exits
- a directory that isn't writable
- `--no-self-update` doesn't fetch `launcher.json`, and neither does
  `--after-update` with the launcher's own version or a higher one. With a lower
  one, it does, and updates again
- a build with `IGWL_SELF_UPDATE=OFF` doesn't fetch `launcher.json` either,
  leaves files named `.old` and `.new` alone, accepts both options and syncs the
  game. CI builds it for `linux-64` only, and never publishes it
- a manifest with an unknown format, or none: the update still works, and
  without one the error says where to get the launcher
- a launcher killed during the download still starts, and the next one updates
- `build` keeps the launcher's chunks, `sign-launcher` refuses a wrong version,
  a missing binary and swapped platforms, and `verify` a changed binary

A script can't stand in for an `.exe`, and players can't get a fix for a broken
update through an update. So CI also updates real launchers with
`tools/e2e-test.py --update-to`, for `linux-64` on Linux, there also in the
window, and for `win-64` and `win-32` on a `windows-latest` runner:

- It builds the current sources a second time as version 999.0.0, with
  `-DIGWL_VERSION=999.0.0`. The version is only raised right before a release,
  so a normal build mostly has the one of the last release and is no update.
  These builds are never published.
- The normal build has to update itself to it with `--headless`, and then sync
  and exit with 0. The test signs `launcher.json` with a key of its own and
  passes it with `--public-key`.
- Once 0.5.0 is out, the last published launcher has to do the same, as only
  that one shows what players have.

By hand, with `./dev.py deploy --no-upload` in igwlegacy: each row of
[the table](#publishing), a checkout that differs from the release, and no
connection to the server.

By hand, on Windows 10 and 11, 32-bit and 64-bit:

- the update from the window and with `--headless`, with Defender turned on,
  from a directory with characters outside the ANSI code page, and with a second
  launcher open
- the 32-bit launcher in `C:\Program Files (x86)`, without administrator rights.
  As it has no application manifest, Windows may redirect what it writes to the
  user's `VirtualStore` instead of refusing it. The update must then either work
  or be logged as failed, and the game is synced in both cases

## Open questions

- Does Defender object to a program that isn't signed for Windows and replaces
  itself? That has to be tried before step 6. If it does, a certificate for
  Authenticode would help, but it costs money, and the signature would have to
  be added after the reproducible build.
- Should the `.exe` get an application manifest with `asInvoker`? Windows would
  then neither redirect its files to `VirtualStore` nor take it for an
  installer. But a launcher whose game is in `VirtualStore` already would no
  longer find it there. The check in `Program Files` has to show first if that
  happens at all.
