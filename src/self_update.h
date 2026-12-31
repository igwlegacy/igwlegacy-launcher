// Replaces the launcher with the newest release that the server offers.
//
// <base>/launcher.json, signed like manifest.json and with the same key, names
// the newest launcher's version and, for each platform, its binary among the
// chunks:
//
//   {
//     "launcher_format": 1,
//     "version": "0.5.0",
//     "files": {"linux-x86_64": {"size": 3141608, "sha256": "<64 hex>"}, ...}
//   }
//
// Every launcher from 0.5.0 on has to be able to read it, however old it is:
// keys may be added, but none is changed or removed. For the same reason,
// every later launcher has to accept the options of the older ones, which a
// restart passes on, and to print the same line for --version.
//
// Without IGWL_SELF_UPDATE (CMakeLists.txt), none of this is compiled in, and
// the functions below only sync.
#ifndef IGWL_SELF_UPDATE_H
#define IGWL_SELF_UPDATE_H

#include "fs.h"
#include "sync.h"

#include <atomic>
#include <string>

namespace igwl {

struct SelfUpdateOptions {
    bool enabled;
    // The launcher's own file, found once at startup: on Linux,
    // /proc/self/exe names another path once the file is replaced.
    fs::path launcher;
    // The version before the update that started this launcher
    // (--after-update), empty if none did.
    std::string updated_from;
};

// What a restarted launcher does first: logs whether the update it was started
// by had an effect. If not, it disables further ones, so that a replacement
// that doesn't work can't make the launcher restart forever.
void report_update(SelfUpdateOptions& update, SyncObserver& observer);

// Updates the launcher if the server has a newer one, else syncs the game. A
// failed update is only logged, and the game is synced nevertheless. With
// `restart` in the result, the new launcher is in place and nothing was synced
// yet: the caller has to start it.
SyncResult update_and_sync(const SyncOptions& options, const SelfUpdateOptions& update,
                           SyncObserver& observer, const std::atomic<bool>& cancel);

// Deletes what earlier updates left next to the launcher: the replaced binary,
// which Windows keeps while it runs, and downloads of launchers that were
// killed. For the start of the launcher; failures are ignored.
void remove_update_leftovers(const SelfUpdateOptions& update);

}  // namespace igwl

#endif
