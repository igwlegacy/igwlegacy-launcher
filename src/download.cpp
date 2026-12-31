#include "download.h"

#include "crypto.h"

#include <stdexcept>
#include <vector>

namespace igwl {

namespace {

const std::size_t kMaxSignatureSize = 1024;

std::string trim(const std::string& text) {
    const char* whitespace = " \t\r\n";
    const std::size_t begin = text.find_first_not_of(whitespace);
    if (begin == std::string::npos) {
        return std::string();
    }
    return text.substr(begin, text.find_last_not_of(whitespace) - begin + 1);
}

}  // namespace

std::string with_trailing_slash(const std::string& url) {
    return url.empty() || url[url.size() - 1] != '/' ? url + '/' : url;
}

std::string download_signed(HttpClient& http, const std::string& base_url, const std::string& name,
                            std::size_t max_size, const std::string& public_key_hex,
                            const HttpClient::Progress& progress) {
    if (public_key_hex.empty()) {
        throw std::runtime_error(
            "This launcher build has no manifest public key configured, so it "
            "cannot verify any update. Set IGWL_MANIFEST_PUBLIC_KEY when building.");
    }
    std::vector<std::uint8_t> public_key;
    if (!hex_decode(public_key_hex, public_key) || public_key.size() != 32) {
        throw std::runtime_error("The configured manifest public key is malformed.");
    }

    const std::string text = http.get_string(base_url + name, max_size, progress);
    const std::string signature_hex =
        trim(http.get_string(base_url + name + ".sig", kMaxSignatureSize, progress));
    std::vector<std::uint8_t> signature;
    if (!hex_decode(signature_hex, signature) || signature.size() != 64) {
        throw std::runtime_error(name + ".sig is malformed");
    }
    if (!ed25519_verify(public_key, signature, text)) {
        throw std::runtime_error("The signature of " + name +
                                 " is invalid: the server content was not published with the "
                                 "expected key.");
    }
    return text;
}

void download_chunk(HttpClient& http, const std::string& base_url, const ManifestChunk& chunk,
                    const ChunkNames& names, const std::atomic<bool>& cancel,
                    const HttpClient::Sink& write,
                    const std::function<void(std::uint64_t)>& on_progress) {
    Sha256 hash;
    std::uint64_t got = 0;
    bool write_failed = false;
    try {
        http.get(
            base_url + chunk_url_path(chunk),
            [&](const char* data, std::size_t size) {
                // Refuse more data than announced right away instead of
                // filling the disk with whatever the server sends.
                if (size > chunk.size - got) {
                    return false;
                }
                if (!write(data, size)) {
                    write_failed = true;
                    return false;
                }
                hash.update(data, size);
                got += size;
                return true;
            },
            [&](std::uint64_t, std::uint64_t) {
                on_progress(got);
                return !cancel.load();
            });
    } catch (const SinkAborted&) {
        // The sink above refused data: either the disk write failed
        // (reported below) or the server sent more than announced.
        if (!write_failed) {
            throw std::runtime_error("the server sent more data for " + names.what + " than " +
                                     names.listed_in + " lists; the server copy is "
                                     "inconsistent with " + names.listed_in);
        }
    }

    if (write_failed) {
        throw std::runtime_error("could not write " + names.target.u8string() + " (disk full?)");
    }
    if (got != chunk.size || hash.hex_digest() != chunk.sha256) {
        throw std::runtime_error("downloaded " + names.what + " does not match " + names.listed_in +
                                 "; the server copy is inconsistent with it");
    }
}

}  // namespace igwl
