#include "gui.h"
#include "http.h"
#include "platform.h"
#include "retail.h"
#include "self_update.h"
#include "settings.h"
#include "sync.h"

#include "igwl_config.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>

namespace {

const char kUsage[] =
    "usage: igwlegacy-launcher [options]\n"
    "\n"
    "Without options, opens the launcher window.\n"
    "\n"
    "  --version          print the version and exit\n"
    "  --headless         sync without a window, printing progress to stdout\n"
    "  --no-launch        only sync, do not start the game afterwards\n"
    "  --dir PATH         directory to sync (default: the launcher's directory)\n"
    "  --check-retail PATH\n"
    "                     only check the .pk3 files of the retail game installed in\n"
    "                     PATH against those of the Steam version, then exit\n"
    "  --base-url URL     server to sync from, for this run only (default: the\n"
    "                     one set in the window, saved next to the launcher in\n"
    "                     igwlegacy-launcher-config.json, else " IGWL_BASE_URL ")\n"
    "  --public-key HEX   Ed25519 key the manifest must be signed with\n"
    "                     (default: the key compiled into this build)\n"
#if IGWL_SELF_UPDATE
    "  --no-self-update   do not look for a newer launcher, for this run only\n"
    "  --after-update VERSION\n"
    "                     start at once, without waiting for Start; what the\n"
    "                     launcher restarts itself with after it replaced VERSION\n"
    "  --help             show this text\n";
#else
    "  --no-self-update   accepted for compatibility: this build does not update\n"
    "                     itself, update it the way it was installed\n"
    "  --after-update VERSION\n"
    "                     start at once, without waiting for Start\n"
    "  --help             show this text\n";
#endif

// Prints the sync's progress as plain lines for --headless runs.
class ConsoleObserver : public igwl::SyncObserver {
public:
    ConsoleObserver() : last_percent_(-1) {}

    void log(const std::string& line) override {
        std::cout << line << std::endl;
    }

    void status(const std::string& text) override {
        std::cout << "== " << text << std::endl;
        last_percent_ = -1;
    }

    // Only every 10% of overall progress, to keep logs readable.
    void progress(double, double overall) override {
        const int percent = static_cast<int>(overall * 10) * 10;
        if (percent != last_percent_ && overall > 0) {
            last_percent_ = percent;
            std::cout << "   " << percent << "%" << std::endl;
        }
    }

private:
    int last_percent_;
};

int run_headless(const igwl::SyncOptions& options, igwl::SelfUpdateOptions update, char** argv,
                 bool launch) {
    ConsoleObserver observer;
    std::atomic<bool> cancel(false);
    igwl::report_update(update, observer);
    igwl::SyncResult result = igwl::update_and_sync(options, update, observer, cancel);
#if IGWL_SELF_UPDATE
    if (result.restart) {
        observer.log("Restarting the launcher");
        std::string error;
        int exit_code = 0;
        // On Linux, this process goes on as the new launcher if it works.
        if (igwl::platform::restart(update.launcher, argv, {"--after-update", IGWL_VERSION}, true,
                                    exit_code, error)) {
            return exit_code;
        }
        // The next start is the new launcher.
        observer.log("Could not restart the launcher: " + error);
        update.enabled = false;
        result = igwl::update_and_sync(options, update, observer, cancel);
    }
#else
    (void)argv;
#endif
    if (!result.ok) {
        std::cerr << "error: " << result.error << std::endl;
        return 1;
    }
    if (launch && !result.launch.empty()) {
        std::string error;
        if (!igwl::platform::launch(result.launch, options.root, error)) {
            std::cerr << "error: " << error << std::endl;
            return 1;
        }
        std::cout << "Started " << result.launch.u8string() << std::endl;
    }
    return 0;
}

// --check-retail: exits with 0 only if every retail .pk3 file is right.
int run_check_retail(const fs::path& directory) {
    ConsoleObserver observer;
    std::atomic<bool> cancel(false);
    const igwl::RetailCheck result = igwl::check_retail(directory, observer, cancel);
    if (!result.ok) {
        std::cerr << "error: " << result.error << std::endl;
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    igwl::SyncOptions options;
    options.public_key_hex = IGWL_MANIFEST_PUBLIC_KEY;
    std::string base_url_override;
    bool headless = false;
    bool launch = true;
    bool root_given = false;
    igwl::SelfUpdateOptions update;
    update.enabled = true;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        // Options taking a value; a missing value is a usage error.
        const bool has_value = i + 1 < argc;
        if (arg == "--version" || arg == "--help" || arg == "-h") {
            igwl::platform::attach_parent_console();
            if (arg == "--version") {
                std::cout << "igwlegacy-launcher " << IGWL_VERSION << " (" << igwl::platform::target_platform() << ")\n";
            } else {
                std::cout << kUsage;
            }
            return 0;
        } else if (arg == "--headless") {
            headless = true;
        } else if (arg == "--no-launch") {
            launch = false;
        } else if (arg == "--dir" && has_value) {
            // argv is UTF-8 on Linux; on Windows it is in the ANSI code page,
            // so non-ASCII directories should rather be given via the default.
            options.root = fs::absolute(fs::path(argv[++i]));
            root_given = true;
        } else if (arg == "--check-retail" && has_value) {
            // Encoded like --dir's path.
            igwl::platform::attach_parent_console();
            return run_check_retail(fs::absolute(fs::path(argv[++i])));
        } else if (arg == "--base-url" && has_value) {
            base_url_override = argv[++i];
        } else if (arg == "--public-key" && has_value) {
            options.public_key_hex = argv[++i];
        } else if (arg == "--no-self-update") {
            update.enabled = false;
        } else if (arg == "--after-update" && has_value) {
            // Given once per update in a row; the last one counts.
            update.updated_from = argv[++i];
        } else {
            igwl::platform::attach_parent_console();
            std::cerr << "unknown or incomplete option: " << arg << "\n\n" << kUsage;
            return 2;
        }
    }

    if (headless) {
        igwl::platform::attach_parent_console();
    }

    fs::path launcher;
    try {
        launcher = igwl::platform::executable_path();
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << std::endl;
        return 1;
    }
    // The game lives next to the launcher by default.
    if (!root_given) {
        options.root = launcher.parent_path();
    }

    // The server: --base-url beats the saved setting, which beats the
    // compiled-in default. A broken config file only costs the setting.
    const fs::path settings_file = igwl::settings_path(launcher);
    igwl::Settings settings;
    std::string settings_error;
    if (!igwl::load_settings(settings_file, settings, settings_error)) {
        settings = igwl::Settings();
    }
    options.base_url = settings.base_url.empty() ? IGWL_BASE_URL : settings.base_url;
    if (!base_url_override.empty()) {
        options.base_url = base_url_override;
    }
    options.protected_files.push_back(launcher);
    options.protected_files.push_back(settings_file);

    update.launcher = launcher;
    igwl::remove_update_leftovers(update);

    igwl::http_global_init();

    if (headless) {
        if (!settings_error.empty()) {
            std::cerr << "warning: ignoring settings: " << settings_error << std::endl;
        }
        return run_headless(options, update, argv, launch);
    }
    igwl::GuiContext context;
    context.settings_file = settings_file;
    context.settings_error = settings_error;
    context.update = update;
    context.base_url_override = base_url_override;
    context.argv = argv;
    return igwl::run_gui(options, context, launch);
}
