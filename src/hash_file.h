// Hashing of local files, with progress and cancelling, for everything that
// checks files by their SHA-256.
#ifndef IGWL_HASH_FILE_H
#define IGWL_HASH_FILE_H

#include "fs.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace igwl {

// Throws Cancelled (http.h) once `cancel` is set.
void check_cancel(const std::atomic<bool>& cancel);

// Limits progress updates to a rate the GUI can keep up with; every update
// costs a round trip through the FLTK lock.
class Throttle {
public:
    Throttle() : last_() {}

    bool due();

private:
    std::chrono::steady_clock::time_point last_;
};

// SHA-256 of a local file as lowercase hex, reporting the bytes of each read
// through `on_read`. Throws std::runtime_error if the file cannot be read and
// Cancelled once `cancel` is set.
std::string hash_file(const fs::path& file, const std::atomic<bool>& cancel,
                      const std::function<void(std::uint64_t)>& on_read);

}  // namespace igwl

#endif
