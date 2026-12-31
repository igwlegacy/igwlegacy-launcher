// The FLTK window: a minimal view with the logo, server URL, Start, a
// progress bar and the status, and the full view with log and Quit/Cancel
// as a fallback (four clicks on the logo).
#ifndef IGWL_GUI_H
#define IGWL_GUI_H

#include "self_update.h"
#include "sync.h"

#include <string>

namespace igwl {

// What the window needs to know beyond the sync options.
struct GuiContext {
    fs::path settings_file;      // where a changed server URL is saved
    std::string settings_error;  // why loading the settings failed, if it did
    SelfUpdateOptions update;    // with `updated_from`, the sync starts at once
    // For the restart after an update: the value of --base-url, empty without,
    // and the launcher's arguments.
    std::string base_url_override;
    char** argv;
};

// Shows the launcher window and runs the FLTK event loop until it closes.
// The server URL field starts out with `options.base_url`; Start saves it
// to the settings file if it was changed, then updates the launcher and runs
// the sync on a worker thread. After an update, the new launcher is started and
// the window closes. Once the sync succeeds, the program the manifest names for this
// platform is started (unless `launch` is false) and the window closes.
// Returns the process exit code.
int run_gui(const SyncOptions& options, const GuiContext& context, bool launch);

}  // namespace igwl

#endif
