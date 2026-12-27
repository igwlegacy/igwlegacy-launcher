#include "hash_file.h"

#include "crypto.h"
#include "http.h"

#include <cstddef>
#include <stdexcept>
#include <vector>

namespace igwl {

namespace {

// Read size when hashing local files.
const std::size_t kHashChunk = 1u << 20;

}  // namespace

void check_cancel(const std::atomic<bool>& cancel) {
    if (cancel.load()) {
        throw Cancelled();
    }
}

bool Throttle::due() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (now - last_ < std::chrono::milliseconds(50)) {
        return false;
    }
    last_ = now;
    return true;
}

std::string hash_file(const fs::path& file, const std::atomic<bool>& cancel,
                      const std::function<void(std::uint64_t)>& on_read) {
    fs::ifstream input(file, std::ios::binary);
    if (!input) {
        throw std::runtime_error("could not open " + file.u8string());
    }
    Sha256 hash;
    std::vector<char> buffer(kHashChunk);
    while (input) {
        check_cancel(cancel);
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = input.gcount();
        if (got > 0) {
            hash.update(buffer.data(), static_cast<std::size_t>(got));
            on_read(static_cast<std::uint64_t>(got));
        }
    }
    if (input.bad()) {
        throw std::runtime_error("could not read " + file.u8string());
    }
    return hash.hex_digest();
}

}  // namespace igwl
