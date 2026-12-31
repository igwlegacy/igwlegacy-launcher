#include "self_update.h"

#include "igwl_config.h"

#if IGWL_SELF_UPDATE

#include "download.h"
#include "hash_file.h"
#include "http.h"
#include "manifest.h"
#include "platform.h"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace igwl {

namespace {

const char kLauncherFile[] = "launcher.json";

// The one format there will ever be; see self_update.h. Must match
// LAUNCHER_FORMAT in tools/manifest.py.
const int kLauncherFormat = 1;

// Far more than the few lines the file has.
const std::size_t kMaxLauncherFileSize = 1u << 20;

// How long the new launcher may take to print its version. It takes a moment,
// but a virus scanner may look at it first.
const std::chrono::seconds kVersionTimeLimit(10);

// Downloads this old can't belong to a launcher that is still running.
const std::chrono::hours kLeftoverAge(24);

typedef std::array<std::uint32_t, 3> Version;

// Parses three numbers such as 0.10.0, each spelled in the one way that
// manifest.py's sign-launcher accepts too.
bool parse_version(const std::string& text, Version& version) {
    std::size_t position = 0;
    for (std::size_t i = 0; i < version.size(); ++i) {
        if (i > 0 && (position >= text.size() || text[position++] != '.')) {
            return false;
        }
        const std::size_t begin = position;
        std::uint32_t number = 0;
        while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
            number = number * 10 + static_cast<std::uint32_t>(text[position++] - '0');
            // Nine digits always fit.
            if (position - begin > 9) {
                return false;
            }
        }
        if (position == begin || (text[begin] == '0' && position - begin > 1)) {
            return false;
        }
        version[i] = number;
    }
    return position == text.size();
}

// Whether this launcher is newer than `other`; false if that is no version.
bool newer_than(const std::string& other) {
    Version own, version;
    return parse_version(IGWL_VERSION, own) && parse_version(other, version) && own > version;
}

struct Release {
    std::string version;
    ManifestChunk binary;  // only if `newer`
    bool newer;
};

// Reads launcher.json, whose signature is verified already. What this launcher
// doesn't need isn't checked, as a later one may have other uses for it.
Release parse_release(const std::string& text) {
    const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
    if (!document.is_object() || !document.contains("launcher_format") ||
        document["launcher_format"] != kLauncherFormat) {
        throw std::runtime_error(std::string(kLauncherFile) + " is not a list of launchers");
    }

    Version own, offered;
    if (!document.contains("version") || !document["version"].is_string() ||
        !parse_version(document["version"].get<std::string>(), offered)) {
        throw std::runtime_error(std::string(kLauncherFile) + " has no valid version");
    }
    Release release;
    release.version = document["version"].get<std::string>();
    // Only a higher version is an update, so that no server can bring back an
    // old launcher.
    release.newer = parse_version(IGWL_VERSION, own) && offered > own;
    if (!release.newer) {
        return release;
    }

    const char* const platform = platform::target_platform();
    if (!document.contains("files") || !document["files"].is_object() ||
        !document["files"].contains(platform)) {
        throw std::runtime_error(std::string(kLauncherFile) + " has no launcher for " + platform);
    }
    if (!parse_chunk(document["files"][platform], release.binary)) {
        throw std::runtime_error(std::string(kLauncherFile) + " has a malformed entry for " + platform);
    }
    return release;
}

// `<launcher><suffix>`, in the launcher's directory.
fs::path beside(const fs::path& launcher, const std::string& suffix) {
    fs::path path = launcher;
    path += suffix;
    return path;
}

// The new launcher's file until it is in place. Whatever happens before that,
// it is deleted.
class Download {
public:
    explicit Download(const fs::path& path) : path_(path), file_(path) {}

    ~Download() {
        file_.close();
        std::error_code ignored;
        fs::remove(path_, ignored);
    }

    const fs::path& path() const { return path_; }
    platform::NewFile& file() { return file_; }

private:
    Download(const Download&);
    Download& operator=(const Download&);

    const fs::path path_;
    // Its constructor throws if the file exists, before there is a Download
    // whose destructor would delete another launcher's file.
    platform::NewFile file_;
};

class SelfUpdate {
public:
    SelfUpdate(const SyncOptions& options, const fs::path& launcher, SyncObserver& observer,
               const std::atomic<bool>& cancel)
        : base_url_(with_trailing_slash(options.base_url)),
          public_key_hex_(options.public_key_hex),
          launcher_(launcher),
          observer_(observer),
          cancel_(cancel) {}

    // Whether a newer launcher is in place now.
    bool run() {
        observer_.status("Looking for a newer launcher");
        const HttpClient::Progress progress = [this](std::uint64_t, std::uint64_t) {
            return !cancel_.load();
        };
        std::string text;
        try {
            text = download_signed(http_, base_url_, kLauncherFile, kMaxLauncherFileSize,
                                   public_key_hex_, progress);
        } catch (const HttpStatusError& error) {
            if (error.status() == 404) {
                // The server offers no launcher, such as a mirror with only
                // the game.
                return false;
            }
            throw;
        }
        const Release release = parse_release(text);
        if (!release.newer) {
            return false;
        }

        observer_.status("Updating the launcher to " + release.version);
        if (already_in_place(release)) {
            // Another launcher that was open at the same time was faster.
            check_runs(launcher_, release);
            return true;
        }

        // Next to the launcher, as renaming needs both on the same drive. The
        // name must not have a word like "update" or "setup" in it, by which
        // Windows takes a 32-bit program for an installer.
        Download download(beside(launcher_, "." + std::to_string(platform::process_id()) + ".new"));
        fetch(release, download);
        check_runs(download.path(), release);
        check_cancel(cancel_);
        platform::replace_running(download.path(), launcher_, beside(launcher_, ".old"));
        return true;
    }

private:
    bool already_in_place(const Release& release) {
        std::error_code error;
        return fs::file_size(launcher_, error) == release.binary.size && !error &&
               hash_file(launcher_, cancel_, [](std::uint64_t) {}) == release.binary.sha256;
    }

    void fetch(const Release& release, Download& download) {
        ChunkNames names;
        names.what = "launcher " + release.version;
        names.listed_in = kLauncherFile;
        names.target = download.path();
        Throttle throttle;
        download_chunk(
            http_, base_url_, release.binary, names, cancel_,
            [&download](const char* data, std::size_t size) { return download.file().write(data, size); },
            [&](std::uint64_t got) {
                if (throttle.due()) {
                    const double done = double(got) / release.binary.size;
                    observer_.progress(done, done);
                }
            });
        download.file().finish(launcher_);
        observer_.progress(1.0, 1.0);
    }

    // Runs the new launcher before it replaces this one, which shows if it
    // can't run here, such as with a library missing.
    void check_runs(const fs::path& file, const Release& release) {
        std::string output;
        std::string error;
        const bool ok = platform::run_program(file, "--version", kVersionTimeLimit, cancel_, output, error);
        check_cancel(cancel_);
        if (!ok) {
            throw std::runtime_error("launcher " + release.version + " doesn't run here: " + error);
        }
        while (!output.empty() && (output[output.size() - 1] == '\n' || output[output.size() - 1] == '\r')) {
            output.erase(output.size() - 1);
        }
        if (output != "igwlegacy-launcher " + release.version + " (" + platform::target_platform() + ")") {
            throw std::runtime_error("the launcher offered as " + release.version +
                                     " says that it is \"" + output + "\"");
        }
    }

    const std::string base_url_;
    const std::string public_key_hex_;
    const fs::path launcher_;
    SyncObserver& observer_;
    const std::atomic<bool>& cancel_;
    HttpClient http_;
};

// Windows can't delete the replaced binary while it runs, which its process
// may still do for a while after the restart. There is none on Linux.
void remove_replaced(const fs::path& launcher) {
#ifdef _WIN32
    std::error_code ignored;
    fs::remove(beside(launcher, ".old"), ignored);
#else
    (void)launcher;
#endif
}

// Whether `name` is that of a Download of the launcher called `launcher`.
bool is_download(const std::string& name, const std::string& launcher) {
    const std::string prefix = launcher + ".";
    const std::string suffix = ".new";
    if (name.size() <= prefix.size() + suffix.size() || name.compare(0, prefix.size(), prefix) != 0 ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return false;
    }
    const std::string id = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    return id.find_first_not_of("0123456789") == std::string::npos;
}

}  // namespace

void report_update(SelfUpdateOptions& update, SyncObserver& observer) {
    if (update.updated_from.empty()) {
        return;
    }
    if (newer_than(update.updated_from)) {
        observer.log("Launcher updated from " + update.updated_from + " to " IGWL_VERSION);
    } else {
        observer.log("The launcher's update had no effect: this is " IGWL_VERSION ", and it was " +
                     update.updated_from + " before");
        update.enabled = false;
    }
}

SyncResult update_and_sync(const SyncOptions& options, const SelfUpdateOptions& update,
                           SyncObserver& observer, const std::atomic<bool>& cancel) {
    SyncOptions sync_options = options;
    // Without a key nothing can be verified, which the sync reports.
    if (update.enabled && !options.public_key_hex.empty()) {
        SyncResult result;
        result.ok = false;
        result.cancelled = false;
        try {
            if (SelfUpdate(options, update.launcher, observer, cancel).run()) {
                // Cancelled too late: the new launcher is only started next time.
                result.cancelled = cancel.load();
                result.restart = !result.cancelled;
                return result;
            }
        } catch (const Cancelled&) {
            result.cancelled = true;
            return result;
        } catch (const std::exception& error) {
            // The game has a signature of its own, so syncing it is safe, and
            // most of the time the player doesn't need the update.
            sync_options.update_error = error.what();
            observer.log("Could not update the launcher: " + sync_options.update_error);
        }
    }

    const SyncResult result = run_sync(sync_options, observer, cancel);
    if (update.enabled) {
        // By now, the launcher that was replaced has ended.
        remove_replaced(update.launcher);
    }
    return result;
}

void remove_update_leftovers(const SelfUpdateOptions& update) {
    if (!update.enabled) {
        return;
    }
    remove_replaced(update.launcher);

    const std::string launcher = update.launcher.filename().u8string();
    const fs::file_time_type limit = fs::file_time_type::clock::now() - kLeftoverAge;
    std::vector<fs::path> leftovers;
    std::error_code error;
    for (fs::directory_iterator it(update.launcher.parent_path(), error), end; !error && it != end;
         it.increment(error)) {
        std::error_code unreadable;
        if (is_download(it->path().filename().u8string(), launcher) &&
            fs::last_write_time(it->path(), unreadable) < limit && !unreadable) {
            leftovers.push_back(it->path());
        }
    }
    for (const fs::path& file : leftovers) {
        std::error_code ignored;
        fs::remove(file, ignored);
    }
}

}  // namespace igwl

#else  // !IGWL_SELF_UPDATE

namespace igwl {

void report_update(SelfUpdateOptions&, SyncObserver&) {}

SyncResult update_and_sync(const SyncOptions& options, const SelfUpdateOptions&,
                           SyncObserver& observer, const std::atomic<bool>& cancel) {
    return run_sync(options, observer, cancel);
}

void remove_update_leftovers(const SelfUpdateOptions&) {}

}  // namespace igwl

#endif
