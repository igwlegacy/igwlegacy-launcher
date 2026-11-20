#include "sync.h"

#include "crypto.h"
#include "http.h"
#include "manifest.h"
#include "platform.h"

#include <nlohmann/json.hpp>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace igwl {

namespace {

// Upper bounds for what is downloaded into memory; a real manifest with a
// million entries is still well below this.
const std::size_t kMaxManifestSize = 256u << 20;
const std::size_t kMaxSignatureSize = 1024;

// Read size when hashing local files.
const std::size_t kHashChunk = 1u << 20;

// What the state file remembers about a file the launcher installed or
// verified: if size and modification time are unchanged, so is the content.
struct KnownFile {
    std::uint64_t size;
    std::int64_t mtime;
    std::string sha256;
};

typedef std::map<std::string, KnownFile> State;

// Local files a pending file can be copied from instead of downloading it:
// paths relative to the sync root, by SHA-256 of their content.
typedef std::map<std::string, std::vector<std::string>> Sources;

void check_cancel(const std::atomic<bool>& cancel) {
    if (cancel.load()) {
        throw Cancelled();
    }
}

std::string format_size(std::uint64_t bytes) {
    char text[32];
    if (bytes >= (1ull << 30)) {
        std::snprintf(text, sizeof text, "%.2f GiB", bytes / double(1ull << 30));
    } else if (bytes >= (1ull << 20)) {
        std::snprintf(text, sizeof text, "%.1f MiB", bytes / double(1ull << 20));
    } else if (bytes >= (1ull << 10)) {
        std::snprintf(text, sizeof text, "%.1f KiB", bytes / double(1ull << 10));
    } else {
        std::snprintf(text, sizeof text, "%llu B", static_cast<unsigned long long>(bytes));
    }
    return text;
}

// Limits progress updates to a rate the GUI can keep up with; every update
// costs a round trip through the FLTK lock.
class Throttle {
public:
    Throttle() : last_() {}

    bool due() {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (now - last_ < std::chrono::milliseconds(50)) {
            return false;
        }
        last_ = now;
        return true;
    }

private:
    std::chrono::steady_clock::time_point last_;
};

std::int64_t modification_time(const fs::path& file) {
    return static_cast<std::int64_t>(fs::last_write_time(file).time_since_epoch().count());
}

std::string trim(const std::string& text) {
    const char* whitespace = " \t\r\n";
    const std::size_t begin = text.find_first_not_of(whitespace);
    if (begin == std::string::npos) {
        return std::string();
    }
    return text.substr(begin, text.find_last_not_of(whitespace) - begin + 1);
}

// The state file is a cache: if it is missing or unreadable, the sync just
// re-hashes everything and nothing worse happens.
State load_state(const fs::path& file, SyncObserver& observer) {
    State state;
    std::error_code error;
    if (!fs::exists(file, error)) {
        return state;
    }
    try {
        fs::ifstream input(file, std::ios::binary);
        const nlohmann::json document = nlohmann::json::parse(input);
        for (nlohmann::json::const_iterator it = document.at("files").begin();
             it != document.at("files").end(); ++it) {
            KnownFile known;
            known.size = it.value().at("size").get<std::uint64_t>();
            known.mtime = it.value().at("mtime").get<std::int64_t>();
            known.sha256 = it.value().at("sha256").get<std::string>();
            state[it.key()] = known;
        }
    } catch (const std::exception& problem) {
        observer.log(std::string("Ignoring unreadable state file: ") + problem.what());
        state.clear();
    }
    return state;
}

// Written to a temporary file first and renamed over the old one, so a crash
// in the middle never leaves a truncated state file.
void save_state(const fs::path& file, const State& state) {
    nlohmann::json files = nlohmann::json::object();
    for (State::const_iterator it = state.begin(); it != state.end(); ++it) {
        files[it->first] = {
            {"size", it->second.size},
            {"mtime", it->second.mtime},
            {"sha256", it->second.sha256},
        };
    }
    const nlohmann::json document = {{"format", 1}, {"files", files}};

    const fs::path temporary = file.string() + ".tmp";
    {
        fs::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output << document.dump(1) << '\n';
        if (!output) {
            throw std::runtime_error("could not write " + temporary.u8string());
        }
    }
    fs::rename(temporary, file);
}

// SHA-256 of a local file, reporting the bytes read through `on_read`.
template <typename Callback>
std::string hash_file(const fs::path& file, const std::atomic<bool>& cancel, Callback on_read) {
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

// Removes directories that became empty after deleting a file, walking up
// towards (but never including) the sync root.
void remove_empty_parents(fs::path directory, const fs::path& root) {
    std::error_code error;
    while (directory != root && directory.has_relative_path() &&
           fs::is_directory(directory, error) && fs::is_empty(directory, error)) {
        if (!fs::remove(directory, error)) {
            break;
        }
        directory = directory.parent_path();
    }
}

// Spelling-independent form of a path for comparing it lexically: absolute,
// normalised and, on Windows, whose file systems ignore case, lower-cased
// (ASCII only, which covers every name the launcher itself uses).
std::string comparable(const fs::path& file) {
    std::error_code error;
    std::string text = fs::absolute(file, error).lexically_normal().u8string();
#ifdef _WIN32
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
#endif
    return text;
}

// Whether `file` is one of the launcher's own files, which must neither be
// replaced (impossible for the running binary on Windows) nor deleted.
// fs::equivalent catches links and other spellings of existing files, the
// lexical comparison files that do not exist yet, like a config file that
// was never saved.
bool is_protected(const fs::path& file, const std::vector<fs::path>& protected_files) {
    for (const fs::path& own : protected_files) {
        std::error_code error;
        if (fs::equivalent(file, own, error) || comparable(file) == comparable(own)) {
            return true;
        }
    }
    return false;
}

class Sync {
public:
    Sync(const SyncOptions& options, SyncObserver& observer, const std::atomic<bool>& cancel)
        : options_(options),
          observer_(observer),
          cancel_(cancel),
          base_url_(options.base_url),
          state_dir_(options.root / kStateDirectory),
          state_file_(state_dir_ / "state.json"),
          download_file_(state_dir_ / "download.part") {
        if (base_url_.empty() || base_url_[base_url_.size() - 1] != '/') {
            base_url_ += '/';
        }
    }

    SyncResult run() {
        SyncResult result;
        result.ok = false;
        result.cancelled = false;
        try {
            const Manifest manifest = fetch_manifest();
            check_files(manifest);
            download_files();
            remove_stale_files(manifest);
            finish(manifest, result);
            result.ok = true;
        } catch (const Cancelled&) {
            result.cancelled = true;
        } catch (const std::exception& error) {
            result.error = error.what();
        }

        // Whatever happened, keep what was verified so far for next time.
        try {
            if (state_loaded_) {
                save_state(state_file_, state_);
            }
        } catch (const std::exception& error) {
            observer_.log(std::string("Could not save the state file: ") + error.what());
        }
        std::error_code ignored;
        fs::remove(download_file_, ignored);
        return result;
    }

private:
    // Step 1: download and verify the manifest.
    Manifest fetch_manifest() {
        std::vector<std::uint8_t> public_key;
        if (options_.public_key_hex.empty()) {
            throw std::runtime_error(
                "This launcher build has no manifest public key configured, so it "
                "cannot verify any update. Set IGWL_MANIFEST_PUBLIC_KEY when building.");
        }
        if (!hex_decode(options_.public_key_hex, public_key) || public_key.size() != 32) {
            throw std::runtime_error("The configured manifest public key is malformed.");
        }

        observer_.status("Downloading the file list");
        observer_.log("Fetching " + base_url_ + "manifest.json");
        Throttle throttle;
        const HttpClient::Progress progress = [this, &throttle](std::uint64_t received, std::uint64_t total) {
            if (total > 0 && throttle.due()) {
                observer_.progress(double(received) / total, 0.0);
            }
            return !cancel_.load();
        };
        const std::string text = http_.get_string(base_url_ + "manifest.json", kMaxManifestSize, progress);
        const std::string signature_hex =
            trim(http_.get_string(base_url_ + "manifest.json.sig", kMaxSignatureSize, progress));

        std::vector<std::uint8_t> signature;
        if (!hex_decode(signature_hex, signature) || signature.size() != 64) {
            throw std::runtime_error("manifest.json.sig is malformed");
        }
        // Verified before parsing, so the JSON parser only ever sees content
        // the publisher signed.
        if (!ed25519_verify(public_key, signature, text)) {
            throw std::runtime_error(
                "The signature of manifest.json is invalid. Refusing to sync: the "
                "server content was not published with the expected key.");
        }

        Manifest manifest = parse_manifest(text);
        std::uint64_t total = 0;
        for (const ManifestFile& file : manifest.files) {
            total += file.size;
        }
        observer_.log("Manifest verified: " + std::to_string(manifest.files.size()) + " files, " +
                      format_size(total));
        return manifest;
    }

    // Step 2: find out which files are missing or differ.
    void check_files(const Manifest& manifest) {
        observer_.status("Checking local files");
        fs::create_directories(state_dir_);
        state_ = load_state(state_file_, observer_);
        state_loaded_ = true;

        // First a cheap pass over sizes and the cache, collecting the files
        // whose content actually has to be hashed.
        std::vector<const ManifestFile*> to_hash;
        std::uint64_t hash_bytes = 0;
        for (const ManifestFile& file : manifest.files) {
            check_cancel(cancel_);
            const fs::path local = options_.root / fs::path(file.path);
            if (is_protected(local, options_.protected_files)) {
                observer_.log("Skipping " + file.path + ": that is the launcher's own file");
                continue;
            }

            std::error_code error;
            const fs::file_status status = fs::status(local, error);
            if (!fs::is_regular_file(status) || fs::file_size(local, error) != file.size || error) {
                state_.erase(file.path);
                pending_.push_back(&file);
                continue;
            }

            State::const_iterator known = state_.find(file.path);
            if (known != state_.end() && known->second.size == file.size &&
                known->second.sha256 == file.sha256 &&
                known->second.mtime == modification_time(local)) {
                // The content is right, but a new manifest may still carry
                // another modification time.
                ensure_metadata(file, local);
                remember(file, local);
                continue;
            }
            to_hash.push_back(&file);
            hash_bytes += file.size;
        }

        // Then the expensive pass, with progress since this reads every byte.
        std::uint64_t hashed = 0;
        Throttle throttle;
        for (std::size_t i = 0; i < to_hash.size(); ++i) {
            const ManifestFile& file = *to_hash[i];
            const fs::path local = options_.root / fs::path(file.path);
            observer_.status("Checking " + file.path);
            std::uint64_t done = 0;
            const std::string digest = hash_file(local, cancel_, [&](std::uint64_t bytes) {
                done += bytes;
                hashed += bytes;
                if (throttle.due()) {
                    observer_.progress(file.size ? double(done) / file.size : 1.0,
                                       hash_bytes ? double(hashed) / hash_bytes : 1.0);
                }
            });
            if (digest == file.sha256) {
                ensure_metadata(file, local);
                remember(file, local);
            } else {
                state_.erase(file.path);
                pending_.push_back(&file);
            }
        }

        if (pending_.empty()) {
            observer_.log("All files are up to date");
        } else {
            std::uint64_t bytes = 0;
            for (const ManifestFile* file : pending_) {
                bytes += file->size;
            }
            observer_.log(std::to_string(pending_.size()) +
                          (pending_.size() == 1 ? " file needs" : " files need") +
                          " updating (" +
                          format_size(bytes) + ")");
        }
    }

    // Step 3: install whatever step 2 found missing or different, copied
    // from an identical local file where there is one, downloaded otherwise.
    void download_files() {
        std::uint64_t total = 0;
        for (const ManifestFile* file : pending_) {
            total += file->size;
        }

        // Candidates to copy from, by content: every file the state vouches
        // for, i.e. those step 2 found intact and those earlier syncs
        // installed that the manifest no longer lists (a file moved in a new
        // release), which step 4 only deletes after this. Files installed
        // below are added as they come.
        Sources sources;
        for (State::const_iterator it = state_.begin(); it != state_.end(); ++it) {
            sources[it->second.sha256].push_back(it->first);
        }

        std::uint64_t completed = 0;
        Throttle throttle;
        std::chrono::steady_clock::time_point last_save = std::chrono::steady_clock::now();

        for (std::size_t i = 0; i < pending_.size(); ++i) {
            const ManifestFile& file = *pending_[i];
            const fs::path local = options_.root / fs::path(file.path);
            const std::string counter =
                " (" + std::to_string(i + 1) + "/" + std::to_string(pending_.size()) + ")";
            const auto on_progress = [&](std::uint64_t received) {
                if (throttle.due()) {
                    observer_.progress(file.size ? double(received) / file.size : 1.0,
                                       total ? double(completed + received) / total : 1.0);
                }
            };

            const std::string copied_from = copy_from_local(file, sources, counter, on_progress);
            if (copied_from.empty()) {
                observer_.status("Downloading " + file.path + counter);
                download(file, on_progress);
            }

            // Only now, with size and hash verified, does the file replace
            // the old one.
            fs::create_directories(local.parent_path());
            std::error_code error;
            fs::rename(download_file_, local, error);
            if (error) {
                throw std::runtime_error("could not replace " + file.path + ": " + error.message() +
                                         " (is the game still running?)");
            }
            ensure_metadata(file, local);
            remember(file, local);
            sources[file.sha256].push_back(file.path);
            completed += file.size;
            observer_.log("Updated " + file.path +
                          (copied_from.empty() ? std::string() : " (copied from " + copied_from + ")"));

            // Saving the state now and then means an interrupted sync does
            // not have to re-hash what it already downloaded.
            if (std::chrono::steady_clock::now() - last_save > std::chrono::seconds(5)) {
                save_state(state_file_, state_);
                last_save = std::chrono::steady_clock::now();
            }
        }
        observer_.progress(1.0, 1.0);
    }

    // Fills download_file_ with a copy of a local file that already has the
    // content `file` needs, if there is one, so the same content is never
    // downloaded twice. Returns the path copied from, or an empty string if
    // `file` has to be downloaded after all.
    template <typename Callback>
    std::string copy_from_local(const ManifestFile& file, const Sources& sources,
                                const std::string& counter, Callback on_progress) {
        // An empty file needs no download anyway.
        Sources::const_iterator found = sources.find(file.sha256);
        if (file.size == 0 || found == sources.end()) {
            return std::string();
        }
        for (const std::string& path : found->second) {
            if (!usable_source(path, file)) {
                continue;
            }
            observer_.status("Copying " + file.path + " from " + path + counter);
            if (copy_verified(options_.root / fs::path(path), file, on_progress)) {
                return path;
            }
            // Changed without its size or modification time showing it.
            // Forgetting it makes the next sync hash it again and, if it is
            // still listed, repair it.
            observer_.log("Not copying " + file.path + " from " + path +
                          ": its content changed, downloading instead");
            state_.erase(path);
        }
        return std::string();
    }

    // Whether the state file vouches for `path` having the content `file`
    // needs, and the file still looks unchanged since. A cheap pre-check:
    // copy_verified() hashes what it copies regardless.
    bool usable_source(const std::string& path, const ManifestFile& file) const {
        State::const_iterator known = state_.find(path);
        if (known == state_.end() || known->second.sha256 != file.sha256 ||
            known->second.size != file.size) {
            return false;
        }
        // Stale entries come from the state file, which is local and
        // trusted, but like in remove_stale_files() a path that would not
        // pass as a manifest path is never acted upon.
        std::string reason;
        if (!is_valid_manifest_path(path, reason)) {
            return false;
        }
        const fs::path local = options_.root / fs::path(path);
        std::error_code error;
        if (!fs::is_regular_file(local, error) || is_protected(local, options_.protected_files)) {
            return false;
        }
        const std::uint64_t size = fs::file_size(local, error);
        if (error || size != file.size) {
            return false;
        }
        const fs::file_time_type mtime = fs::last_write_time(local, error);
        return !error && static_cast<std::int64_t>(mtime.time_since_epoch().count()) == known->second.mtime;
    }

    // Copies `source` into download_file_, checking size and hash against
    // `file` along the way. False if `source` cannot be read or does not
    // have the expected content; failing to write is an error, as it would
    // be for a download.
    template <typename Callback>
    bool copy_verified(const fs::path& source, const ManifestFile& file, Callback on_progress) {
        fs::ifstream input(source, std::ios::binary);
        if (!input) {
            return false;
        }
        fs::ofstream output(download_file_, std::ios::binary | std::ios::trunc);
        if (!output) {
            throw std::runtime_error("could not create " + download_file_.u8string());
        }

        Sha256 hash;
        std::uint64_t copied = 0;
        std::vector<char> buffer(kHashChunk);
        while (input) {
            check_cancel(cancel_);
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize got = input.gcount();
            if (got <= 0) {
                continue;
            }
            // Grown since it was checked: cannot be the right content.
            if (copied + static_cast<std::uint64_t>(got) > file.size) {
                return false;
            }
            output.write(buffer.data(), got);
            if (!output) {
                throw std::runtime_error("could not write " + download_file_.u8string() + " (disk full?)");
            }
            hash.update(buffer.data(), static_cast<std::size_t>(got));
            copied += static_cast<std::uint64_t>(got);
            on_progress(copied);
        }
        if (input.bad()) {
            return false;
        }
        output.close();
        if (output.fail()) {
            throw std::runtime_error("could not write " + download_file_.u8string() + " (disk full?)");
        }
        return copied == file.size && hash.hex_digest() == file.sha256;
    }

    // Downloads one file into download_file_ chunk by chunk, appending each
    // to the previous ones, and verifies it against the manifest (an empty
    // file has no chunks). `on_progress` gets the bytes of the file received
    // so far.
    template <typename Callback>
    void download(const ManifestFile& file, Callback on_progress) {
        fs::ofstream output(download_file_, std::ios::binary | std::ios::trunc);
        if (!output) {
            throw std::runtime_error("could not create " + download_file_.u8string());
        }

        Sha256 file_hash;
        std::uint64_t received = 0;
        for (std::size_t i = 0; i < file.chunks.size(); ++i) {
            const ManifestChunk& chunk = file.chunks[i];
            // Names the chunk in error messages; the server-side name alone
            // would not tell which file is affected.
            const std::string what = file.chunks.size() == 1
                                         ? file.path
                                         : "chunk " + std::to_string(i + 1) + "/" +
                                               std::to_string(file.chunks.size()) + " of " + file.path;
            download_chunk(base_url_ + chunk_url_path(chunk), what, chunk, output, file_hash, received,
                           on_progress);
        }
        output.close();
        if (output.fail()) {
            throw std::runtime_error("could not write " + download_file_.u8string() + " (disk full?)");
        }
        // Each chunk matched its own hash already, so this only fails if the
        // manifest's chunk list does not describe the file it claims to.
        if (received != file.size || file_hash.hex_digest() != file.sha256) {
            throw std::runtime_error("reassembled " + file.path +
                                     " does not match the manifest; manifest.json is inconsistent");
        }
    }

    // Appends one chunk from `url` to `output`, feeding it into `file_hash`
    // and advancing `received`, and checks it against `chunk` before the
    // next one is fetched.
    template <typename Callback>
    void download_chunk(const std::string& url, const std::string& what, const ManifestChunk& chunk,
                        fs::ofstream& output, Sha256& file_hash, std::uint64_t& received,
                        Callback on_progress) {
        Sha256 hash;
        std::uint64_t got = 0;
        bool write_failed = false;
        try {
            http_.get(
                url,
                [&](const char* data, std::size_t size) {
                    // Refuse more data than announced right away instead of
                    // filling the disk with whatever the server sends.
                    if (got + size > chunk.size) {
                        return false;
                    }
                    output.write(data, static_cast<std::streamsize>(size));
                    if (!output) {
                        write_failed = true;
                        return false;
                    }
                    hash.update(data, size);
                    file_hash.update(data, size);
                    got += size;
                    return true;
                },
                [&](std::uint64_t, std::uint64_t) {
                    on_progress(received + got);
                    return !cancel_.load();
                });
        } catch (const SinkAborted&) {
            // The sink above refused data: either the disk write failed
            // (reported below) or the server sent more than announced.
            if (!write_failed) {
                throw std::runtime_error("the server sent more data for " + what +
                                         " than manifest.json lists; the server copy is "
                                         "inconsistent with manifest.json");
            }
        }

        if (write_failed) {
            throw std::runtime_error("could not write " + download_file_.u8string() + " (disk full?)");
        }
        if (got != chunk.size || hash.hex_digest() != chunk.sha256) {
            throw std::runtime_error("downloaded " + what +
                                     " does not match the manifest; the server copy is "
                                     "inconsistent with manifest.json");
        }
        received += got;
    }

    // Step 4: delete what earlier syncs installed but the manifest dropped.
    void remove_stale_files(const Manifest& manifest) {
        std::set<std::string> listed;
        for (const ManifestFile& file : manifest.files) {
            listed.insert(file.path);
        }

        std::vector<std::string> stale;
        for (State::const_iterator it = state_.begin(); it != state_.end(); ++it) {
            if (!listed.count(it->first)) {
                stale.push_back(it->first);
            }
        }

        for (const std::string& path : stale) {
            state_.erase(path);
            // The state file is local and trusted, but a path that would not
            // pass as a manifest path is never acted upon regardless.
            std::string reason;
            if (!is_valid_manifest_path(path, reason)) {
                continue;
            }
            const fs::path local = options_.root / fs::path(path);
            std::error_code error;
            if (!fs::is_regular_file(local, error) || is_protected(local, options_.protected_files)) {
                continue;
            }
            if (fs::remove(local, error)) {
                observer_.log("Removed " + path);
                remove_empty_parents(local.parent_path(), options_.root);
            } else if (error) {
                observer_.log("Could not remove " + path + ": " + error.message());
            }
        }
    }

    void finish(const Manifest& manifest, SyncResult& result) {
        std::map<std::string, std::string>::const_iterator program =
            manifest.launch.find(platform::launch_key());
        if (program != manifest.launch.end()) {
            result.launch = options_.root / fs::path(program->second);
        }
        observer_.status("Up to date");
    }

    void remember(const ManifestFile& file, const fs::path& local) {
        KnownFile known;
        known.size = file.size;
        known.mtime = modification_time(local);
        known.sha256 = file.sha256;
        state_[file.path] = known;
    }

    // Gives a file whose content matches the manifest the executable bit
    // and modification time the manifest lists. Call before remember(), so
    // the state file records the modification time set here.
    void ensure_metadata(const ManifestFile& file, const fs::path& local) {
        if (file.executable) {
            platform::make_executable(local);
        }
        const fs::file_time_type wanted =
            std::chrono::system_clock::time_point(std::chrono::seconds(file.mtime));
        std::error_code error;
        if (fs::last_write_time(local, error) != wanted || error) {
            // Not worth failing the sync over: the content is what matters,
            // and the next sync tries again.
            fs::last_write_time(local, wanted, error);
            if (error) {
                observer_.log("Could not set the modification time of " + file.path + ": " +
                              error.message());
            }
        }
    }

    const SyncOptions& options_;
    SyncObserver& observer_;
    const std::atomic<bool>& cancel_;
    std::string base_url_;
    const fs::path state_dir_;
    const fs::path state_file_;
    const fs::path download_file_;

    HttpClient http_;
    State state_;
    bool state_loaded_ = false;
    std::vector<const ManifestFile*> pending_;
};

}  // namespace

SyncResult run_sync(const SyncOptions& options, SyncObserver& observer,
                    const std::atomic<bool>& cancel) {
    try {
        Sync sync(options, observer, cancel);
        return sync.run();
    } catch (const std::exception& error) {
        // Only the constructor can get here (e.g. curl failing to start).
        SyncResult result;
        result.ok = false;
        result.cancelled = false;
        result.error = error.what();
        return result;
    }
}

}  // namespace igwl
