# Proposal: take retail's files from the player

Goal: we stop distributing retail's `.pk3` files. The launcher takes them from
where the player has them: a directory, a `.zip` or `.7z` archive or a link to
one. It installs them unchanged, and only if they are the Steam version's.

Status: proposed. Only the check of an installation exists
(`--check-retail`, `src/retail.cpp`).

## Summary

- The signed manifest keeps listing retail's files with their size and SHA-256,
  but marks them as retail's, and the server doesn't have their content. So the
  sync goes on checking and repairing them like every other file, and only
  gets them from somewhere else.
- Players who have the game already keep their files and aren't asked for
  anything.
- Launchers from before this go on updating a game that is installed. Only a new
  installation needs the new launcher.

## Which files

The 27 `.pk3` files of `assets/igw-steam-31700-11348.sha256`, 482 MB. Six of
them are in both `base/` and the server's `base/`, so there are 21 different
ones with 422 MB. The largest, `sound.pk3`, has 99 MB.

A release takes 17 more files from retail today. None of them has to come from
the player:

| files | what happens to them |
| --- | --- |
| 15 loose `.dds` below `base/textures/` | dropped. They are compressed copies of `.tga` files in `zpatch114media.pk3`, and our renderer ignores them |
| `server/base/maprotation.txt` | igwlegacy ships one of its own, a list of the 8 maps |
| `base/bans.txt` | dropped. Retail's is empty, and the game writes the host's bans into it (see [Files the player changed](#files-the-player-changed)) |

## The manifest

A file of retail's gets one more key, and no list of chunks:

```json
{
 "path": "base/maps.pk3",
 "mtime": 1787777586,
 "retail": true,
 "sha256": "89d3f7cb...",
 "size": 39497194
}
```

- `tools/manifest.py build` gets the option `--retail-checksums FILE`. It marks
  every file with the content of a `.pk3` file in that list and writes no chunk
  for it. As it goes by the content, it doesn't matter that Steam's
  `dedicated server/` is our `server/`, and none of these files is published by
  accident under another name.
- `build` fails if a checksum of the list matches none of the files. Otherwise a
  file that differs from the Steam version's would be published like one of
  ours.
- `build` also splits retail's files, without writing the pieces, and fails if
  one of them is in `chunks/` in the end, such as from an earlier build. Nothing
  else would notice: the manifest doesn't name the pieces, and the 8 files that
  are larger than a chunk make up 377 of the 422 MB.
- `verify` accepts that the content of these files isn't there. It fails if a
  chunk has the checksum of one of them, or if `chunks/` holds one that the
  manifest doesn't name. For a directory made with `--keep-unreferenced`, it
  gets the same option, which allows the latter.
- `deploy.py` always passes the option, so that it can't be forgotten.
- **The format stays 2**, so that old launchers still take the manifest (see
  [The switch](#the-switch)).

The checksums so come from the signed manifest. The list that is compiled into
the launcher stays for `--check-retail`, which works without a manifest.

## The source

| the player gives | what the launcher does |
| --- | --- |
| a directory | looks for the files in it and in everything below it |
| an archive | looks for them in every directory of the archive, and unpacks only those |
| an `http://` or `https://` link to an archive | downloads it, treats it like a local archive and deletes it afterwards |

A file is found by its name, ignoring case, and taken if its SHA-256 is right.
The directories it is in don't matter. If several files have the name, such as
those of two installations, they are tried until one is right. A renamed file
isn't found.

### Directories

- Links to directories aren't followed, so that the search always ends. On
  Windows that includes junctions, which `ghc::filesystem` takes for normal
  directories, so the launcher has to check for them itself. Only the directory
  the player gives may be a link.
- Directories that can't be read are skipped. The search ends once every missing
  file is found.
- Only files of the right size are hashed.
- **The files are hard links to the player's**, which takes no space and no
  time. Where that isn't possible, on another drive or on a file system without
  hard links, they are copied. If the player's file is a symbolic link, the file
  it leads to is linked: on Linux, the link itself would be otherwise.
- **The player's file must never be opened for writing through our link.** The
  sync empties `.igwl-launcher/download.part` when it opens it, and with a hard
  link left there by a launcher that was killed, it overwrites the player's
  file. So
  - a file is hashed where it is, and only linked if it is right
  - the link gets a temporary name of its own,
    `.igwl-launcher/retail-link.part`, as old launchers open `download.part` too
  - every temporary file is deleted before it is created, never emptied
- A hard link is the same file under two names, so the launcher must not change
  it: `ensure_metadata()` leaves the modification time and the executable bit of
  retail's files alone, and only old launchers use the entry's `mtime`. The sync
  already replaces files only by renaming a new one over them, and the game only
  reads them.
- Uninstalling the retail game leaves our links intact. If something writes into
  the player's file, the next sync notices it by the size or the modification
  time, as with every other file.

### Archives

- **`.zip` and `.7z`.** The type is told by the content, not by the name. Any
  other file gets an error that says to unpack it and choose the directory. For
  `.rar`, which is recognised, it names the type.
- Reading them takes a library: **libarchive**, which reads both, with liblzma
  from XZ Utils for `.7z` and FLTK's copy of zlib, which the launcher links
  already. Both would be added as submodules. They are plain C under BSD
  licences, and read through callbacks, so that paths with any characters work
  on Windows as well. Of libarchive's formats, only 7-Zip and the seekable
  reader of zip are turned on, and its other optional libraries, its programs
  and its tests are turned off. Building it for the four platforms isn't tried
  yet.
- **A `.7z` is read from front to back, once.** 7-Zip packs many files into one
  block by default, and a file in it can only be reached by unpacking all before
  it. So the launcher goes through the entries in their order, unpacks those it
  needs and stops after the last one.
- libarchive unpacks as a stream and needs little more memory than the archive's
  dictionary. Measured with the whole Steam version, where 587 MB are in one
  block, and all 27 files unpacked on a fast machine:

  | archive | size | time | memory |
  | --- | --- | --- | --- |
  | `.zip` | 588 MB | 0.7 s | 13 MB |
  | `.7z`, 7-Zip's defaults | 576 MB | 4.3 s | 43 MB |
  | `.7z`, `-mx9` | 529 MB | 4.4 s | 267 MB |

- libarchive refuses dictionaries of more than 1 GiB. If the memory isn't enough
  for a smaller one, which can happen to the 32-bit launchers, the error says to
  unpack the archive and choose the directory.
- The archive is untrusted. Its paths are never used to write anything: a file
  goes to the path that the manifest has for it. Unpacking stops at the size the
  manifest lists, so a file that inflates without end does no harm. What is
  before it in a `.7z` is unpacked without being stored, and can be cancelled.
- The names in it are split at `/` and at `\`, which some Windows tools write.
- Archives within archives aren't searched. Encrypted ones aren't read, and the
  error says so.

### Links

- The archive goes to `.igwl-launcher/retail.part`. It is deleted after the
  import, also if that fails or is cancelled. Until then both take up space:
  about 850 MB for an archive that has nothing but these files. The launcher
  checks the free space before the download if the server says how large the
  file is.
- The limit is 2 GB. The whole Steam version has less than a third of that.
- Plain `http://` is fine: a file with the wrong content isn't installed.
- Many hosts answer with a web page instead of the file. The launcher then says
  that the link leads to a page and not to an archive.
- Links may have a `?`, unlike the server's URL. As such a link can hold a
  password or a token, the log and the errors only show its host, and it isn't
  saved. The errors of `HttpClient` have the whole URL today, so it has to learn
  to leave it out.
- We don't suggest a link anywhere: not in the launcher, its documentation or on
  the website.

## The sync

1. Fetch the manifest and check the local files, as today.
2. **New:** if retail's files are missing or wrong, link or copy those whose
   content the game has elsewhere, such as one of the six that are in both
   `base/` and `server/base/`. Only if some are still missing, import them. This
   comes before the download, so that a player without a source learns it at
   once.
3. Download the rest, about 45 MB for a new installation.
4. Remove what the manifest no longer lists, and start the game.

Each file is unpacked or copied to a temporary name and only renamed into place
once its size and SHA-256 are right. One that is linked is checked before
instead (see [Directories](#directories)). So a cancelled import leaves no
broken file, and the next one goes on with those that are still missing. The six
files that are needed twice are imported once.

If files are still missing afterwards, the sync fails. The log names each of
them, and whether it wasn't found or only with another content. The game isn't
started, as with every other failed sync.

### Files the player changed

`remove_stale_files()` deletes every file that an earlier manifest installed and
the current one doesn't list, whatever is in it by now. `check_files()` sets a
file that is listed back to our content.

So today every sync empties `base/bans.txt`, and the bans of a host who starts
the game with the launcher are lost. A release without the file would delete it
once more. The launcher therefore has to keep a file that is no longer listed if
its content isn't what was installed, going by the SHA-256 in `state.json`. It
only has to hash a file whose size is the same and whose modification time
isn't. The time alone says nothing: copying the game to another place can change
it, and the files a release dropped would then stay forever.

A `.pk3` file is deleted even if it was changed, as today: the game would go on
loading it on top of the new release. Old launchers still delete `bans.txt` that
one time.

## For the player

- **The window** gets a field for the source with two buttons, one to choose a
  directory and one to choose an archive, as no file dialog of FLTK offers both.
  It only shows up when a sync needs it: Start stops with
  "Retail's files are needed: choose the directory or archive that has them, or
  paste a link". The compact window has no room to show it all the time, and
  most players need it once.
- **The setting** is saved as `retail_source` in
  `igwlegacy-launcher-config.json`, for a later repair, if it is a directory or
  an archive. A link isn't saved: it may hold a password, and a repair would
  download hundreds of MB without asking. If there is no source by then, the
  field shows up again.
- **The command line** gets `--retail SOURCE`, which beats the setting for one
  run. With `--headless` and without a source, the error names the option.
- `--check-retail` stays as it is.

## The switch

| launcher | game installed | what happens |
| --- | --- | --- |
| new | yes | the files are right already, and nothing is asked |
| new | no | the player gives a source |
| old | yes | works as before: it ignores the key and finds the files right |
| old | no | the sync fails with "HTTP status 404" at the first of retail's files |

The two rows of the old launcher were tried with launcher 0.3.0 and a made-up
game.

**The files must stay in the manifest.** An old launcher deletes what an earlier
manifest listed and the current one doesn't, and did so with the `.pk3` file in
the same test. The game would be broken, with nowhere to get the file back from.

An old launcher can't repair one of retail's files either and stops with the
same 404. In both cases the new launcher helps, but the message doesn't say so.
So the website has to, and the new launcher has to be out before the first
release without the files.

## In igwlegacy

- `tools/deploy.py` passes `--retail-checksums` with
  `docs/checksums/igw-steam-31700-11348.sha256`. It still needs `retail/`, but
  only to list the files.
- `tools/dist.py` leaves out the loose textures and `bans.txt`, and takes
  `maprotation.txt` from `assets/server/base/`, where it has to be added.
- `docs/proposal-versions.md` counts on retail's files being published and needs
  an update:
  - A release no longer has 468 MB but about 45 MB.
  - It keeps every release forever, starting with today's as `releases/00001/`,
    and so would go on distributing retail's files. That one has to be published
    with a new manifest that marks them, and without their chunks.
  - `deploy.py dl` has to refuse chunks of retail's files, as all releases share
    one `chunks/`.
- The website explains where the files come from.

## Steps

1. Keep changed files that are no longer listed.
2. `manifest.py` marks retail's files, and the launcher imports them from a
   directory, with `--retail` and the setting.
3. Archives, with libarchive and liblzma: first `.zip`, then `.7z`.
4. Links.
5. The field in the window.
6. The changes in igwlegacy, once the new launcher is out.

## Rejected

- **Converting the files**, such as to zstd: 7 % less space at the most, for an
  import that takes an estimated 2 to 3 minutes on a slow machine. From a
  directory, it would even take 390 MB more than hard links.
- **Reading the files where they are**, without installing them: the game would
  also load whatever else is in that directory, and stop working once it is
  moved.
- **Taking the paths from the list in the launcher** instead of the manifest:
  the sync would need exceptions for files it doesn't know, old launchers would
  delete them, and a change of the files would need a new launcher.
- **A new manifest format:** old launchers would refuse every new release, also
  for players who have all of retail's files.
- **`.rar`:** libarchive can read it, but that is two more parsers for untrusted
  data, only to save the player from unpacking the archive.
- **The LZMA SDK for `.7z`**, with miniz for `.zip`: less code, but its
  ready-made function unpacks a whole block into memory, 587 MB in one piece for
  the archive above. That is too much for the 32-bit launchers. Avoiding it
  means writing the unpacking ourselves.

## Checks

`tools/e2e-test.py`, with a made-up game whose "retail" files have checksums of
their own:

- a new installation from a directory, with the files at different depths, names
  in another case and a wrong file of the same name; from a `.zip`, stored,
  deflated and with `\` in its names; from a `.7z`, with one block for all files
  and with one for each; from a link to either, with a redirect
- hard links on the same drive, whose original keeps its modification time, and
  copies where linking fails
- the content of the player's files is unchanged after an import that was killed
  at any point and the next sync, by this launcher or the last published one,
  and after a wrong file that is tried before the right one
- a source that has links to directories in a circle, on Windows junctions, and
  one whose files are symbolic links
- one of the six files that are needed twice is missing: it comes from the
  other, and nothing is asked
- an installation from before the switch: nothing is asked, downloaded or
  deleted
- no source, one that is gone, one with a file missing and one with a changed
  byte: the error names the files, and the game isn't started
- a cancelled import that the next sync completes
- a `.zip` and a `.7z` that are cut short, encrypted, or have a file larger than
  listed, a `.rar`, and a web page in place of an archive
- a link with a token: it is neither in the log nor in an error or the settings
- `manifest.py` publishes no chunk of a retail file, also of a renamed one, and
  fails if a piece of one is left in `chunks/` or a file of the list is missing
- a changed `bans.txt` survives the release that drops it, while a dropped file
  that only has another modification time is deleted, and so is a changed `.pk3`

By hand: retail's own files from a directory, a `.zip`, a `.7z` and a link, on
Linux and on Windows, the `.7z` with `-mx9` on the 32-bit launchers as well, and
the last published launcher against a release without the files, with and
without the game installed.

## Open questions

- Do other editions than Steam's have the same `.pk3` files? If not, their
  owners can't play, unless the list of accepted checksums grows.
- Should the launcher look for Steam's installation by itself and suggest it?
  Steam's `libraryfolders.vdf` names its directories. It would spare most
  players the question.
- Should a cancelled or failed download go on where it stopped? Today no
  download does, but none has several hundred MB in one piece either.
