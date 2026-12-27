#include "retail.h"

#include "assets.h"
#include "hash_file.h"
#include "http.h"

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace igwl {

namespace {

// Where the Steam version has the dedicated server, and where the game this
// launcher installs has it. Both hold the same .pk3 files.
const char kSteamServer[] = "dedicated server/";
const char kLegacyServer[] = "server/";

struct RetailFile {
    std::string path;  // relative to the installation, as the player has it
    std::string sha256;
    fs::path local;
    std::uint64_t size;
};

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// The .pk3 files of the embedded list, which is in sha256sum's format: 64 hex
// digits, two spaces and the path. The list has every file of the Steam
// version, but the others are either ours (the executables and modules), the
// player's (config.cfg) or not needed.
std::vector<RetailFile> listed_files() {
    std::istringstream list(std::string(
        reinterpret_cast<const char*>(assets::retail_sha256), assets::retail_sha256_size));
    std::vector<RetailFile> files;
    std::string line;
    while (std::getline(list, line)) {
        if (!ends_with(line, ".pk3")) {
            continue;
        }
        if (line.size() <= 66 || line.compare(64, 2, "  ") != 0) {
            throw std::runtime_error("the launcher's list of retail files is broken: " + line);
        }
        RetailFile file;
        file.sha256 = line.substr(0, 64);
        file.path = line.substr(66);
        file.size = 0;
        files.push_back(file);
    }
    if (files.empty()) {
        // Checking nothing must not count as everything being right.
        throw std::runtime_error("the launcher's list of retail files is empty");
    }
    return files;
}

RetailCheck check(const fs::path& directory, SyncObserver& observer,
                  const std::atomic<bool>& cancel) {
    RetailCheck result;
    result.ok = false;
    result.cancelled = false;

    std::error_code error;
    if (!fs::is_directory(directory / "base", error)) {
        result.error = directory.u8string() +
                       " is not an installation of Iron Grip: Warlord: it has no directory base";
        return result;
    }
    const bool legacy_server = !fs::is_directory(directory / fs::path(kSteamServer), error) &&
                               fs::is_directory(directory / fs::path(kLegacyServer), error);

    std::vector<RetailFile> files = listed_files();
    std::vector<const RetailFile*> present;
    std::uint64_t total = 0;
    std::size_t missing = 0;
    std::size_t different = 0;
    for (RetailFile& file : files) {
        if (legacy_server && starts_with(file.path, kSteamServer)) {
            file.path = kLegacyServer + file.path.substr(sizeof kSteamServer - 1);
        }
        file.local = directory / fs::path(file.path);
        if (!fs::is_regular_file(file.local, error)) {
            observer.log("Missing: " + file.path);
            ++missing;
            continue;
        }
        file.size = fs::file_size(file.local);
        total += file.size;
        present.push_back(&file);
    }

    std::uint64_t hashed = 0;
    Throttle throttle;
    for (const RetailFile* file : present) {
        observer.status("Checking " + file->path);
        std::uint64_t done = 0;
        const std::string digest = hash_file(file->local, cancel, [&](std::uint64_t bytes) {
            done += bytes;
            hashed += bytes;
            if (throttle.due()) {
                observer.progress(file->size ? double(done) / file->size : 1.0,
                                  total ? double(hashed) / total : 1.0);
            }
        });
        if (digest != file->sha256) {
            observer.log("Different from the Steam version: " + file->path);
            ++different;
        }
    }

    if (missing + different > 0) {
        result.error = "retail's " + std::to_string(files.size()) + " .pk3 files: " +
                       std::to_string(missing) + " missing, " + std::to_string(different) +
                       " different from the Steam version";
        return result;
    }
    observer.log("All " + std::to_string(files.size()) +
                 " retail .pk3 files are those of the Steam version");
    result.ok = true;
    return result;
}

}  // namespace

RetailCheck check_retail(const fs::path& directory, SyncObserver& observer,
                         const std::atomic<bool>& cancel) {
    RetailCheck result;
    result.ok = false;
    result.cancelled = false;
    try {
        return check(directory, observer, cancel);
    } catch (const Cancelled&) {
        result.cancelled = true;
    } catch (const std::exception& error) {
        result.error = error.what();
    }
    return result;
}

}  // namespace igwl
