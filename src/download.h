// Verified downloads from the game's server, for the sync and the launcher's
// own update: signed files such as manifest.json, and chunks.
#ifndef IGWL_DOWNLOAD_H
#define IGWL_DOWNLOAD_H

#include "fs.h"
#include "http.h"
#include "manifest.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace igwl {

// `url` with the trailing '/' that the names of the server's files need.
std::string with_trailing_slash(const std::string& url);

// Fetches `name` and `name`.sig from below `base_url`, which ends in '/', and
// returns the content once its Ed25519 signature is verified, so that callers
// only ever parse what the publisher signed. Throws HttpStatusError if the
// server doesn't have the file, and like HttpClient::get otherwise.
std::string download_signed(HttpClient& http, const std::string& base_url, const std::string& name,
                            std::size_t max_size, const std::string& public_key_hex,
                            const HttpClient::Progress& progress);

// How the errors of download_chunk() call what it downloads and where to.
struct ChunkNames {
    std::string what;       // the chunk; its name on the server tells nobody which file it is of
    std::string listed_in;  // the signed file that lists it
    fs::path target;        // where `write` puts it
};

// Streams `chunk` from below `base_url` into `write`, which returns false if
// it fails, and checks its size and SHA-256. `on_progress` gets the bytes of
// the chunk received so far. Throws if anything is wrong, by when `write` may
// have got wrong content already, and Cancelled once `cancel` is set.
void download_chunk(HttpClient& http, const std::string& base_url, const ManifestChunk& chunk,
                    const ChunkNames& names, const std::atomic<bool>& cancel,
                    const HttpClient::Sink& write,
                    const std::function<void(std::uint64_t)>& on_progress);

}  // namespace igwl

#endif
