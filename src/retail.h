// Checks retail's .pk3 files, which the player provides, against the
// checksums of the Steam version.
//
// The checksums are compiled into the launcher rather than listed in the
// signed manifest: retail's files never change, so the check needs neither
// the network nor a release that knows them.
#ifndef IGWL_RETAIL_H
#define IGWL_RETAIL_H

#include "fs.h"
#include "sync.h"

#include <atomic>
#include <string>

namespace igwl {

struct RetailCheck {
    bool ok;            // every .pk3 file is there and is retail's
    bool cancelled;
    std::string error;  // set if !ok && !cancelled
};

// Checks the .pk3 files of the game installed in `directory`, the one that
// holds base/. Only reads them. The log names each file that is missing or
// different, so that a player sees all of them at once; other files, such as
// a mod's .pk3, are ignored. Blocks until done or cancelled, like run_sync().
RetailCheck check_retail(const fs::path& directory, SyncObserver& observer,
                         const std::atomic<bool>& cancel);

}  // namespace igwl

#endif
