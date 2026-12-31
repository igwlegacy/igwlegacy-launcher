// The few things that differ between Windows and Linux.
#ifndef IGWL_PLATFORM_H
#define IGWL_PLATFORM_H

#include "fs.h"

#include "igwl_config.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

namespace igwl {
namespace platform {

// Absolute path of the running launcher executable.
fs::path executable_path();

// The platform the binary was compiled for, such as "linux-x86_64": what
// --version prints, and the name of this launcher's binary in launcher.json.
const char* target_platform();

// The key selecting this platform's entry in the manifest's "launch" table:
// "windows" or "linux".
const char* launch_key();

// CA bundle for curl to verify servers against. Empty where curl's TLS
// backend uses the OS certificate store (Schannel on Windows). On Linux the
// location differs between distributions, so it is searched at runtime;
// SSL_CERT_FILE overrides the search.
std::string ca_bundle();

// Marks a file as executable (chmod +x). A no-op on Windows.
void make_executable(const fs::path& file);

// Starts `program` with `directory` as its working directory and returns
// without waiting for it. Returns false and fills `error` on failure.
bool launch(const fs::path& program, const fs::path& directory, std::string& error);

// Windows GUI executables have no console; this attaches to the one of the
// parent process (if any), so command line output such as --version shows
// up in the terminal the launcher was started from. Output redirected to a
// file or pipe is left alone. A no-op on Linux.
void attach_parent_console();

#if IGWL_SELF_UPDATE

unsigned long process_id();

// A file that is written once, to be run afterwards.
class NewFile {
public:
    // Throws std::runtime_error if it can't be created or exists already.
    explicit NewFile(const fs::path& path);
    ~NewFile();

    // False on failure.
    bool write(const char* data, std::size_t size);

    // Gives the file the permissions of `model` (on Windows, a file has those
    // of its directory anyway), waits until it is on the disk, so that a power
    // cut can't leave an empty one behind, and closes it. Throws
    // std::runtime_error on failure.
    void finish(const fs::path& model);

    // Closes the file, if it is still open.
    void close();

private:
    NewFile(const NewFile&);
    NewFile& operator=(const NewFile&);

    const fs::path path_;
#ifdef _WIN32
    void* file_;  // a HANDLE
#else
    int file_;
#endif
};

// Runs `program` with a single argument (one that needs no quoting) and
// collects what it prints to stdout, a few KB at most. True if it exits with 0
// within `limit`. Otherwise it is killed if it still runs, which it also is
// once `cancel` is set, and `error` says what happened.
bool run_program(const fs::path& program, const std::string& argument,
                 std::chrono::milliseconds limit, const std::atomic<bool>& cancel,
                 std::string& output, std::string& error);

// Puts `replacement` in the place of `program`, which is running. On Windows,
// which can't overwrite it, `program` is renamed to `old` before that. Throws
// std::runtime_error on failure, with `program` as it was.
void replace_running(const fs::path& replacement, const fs::path& program, const fs::path& old);

// Starts `program` with this process' own arguments, `argv`, and `added` ones.
// On Linux it takes the place of this process, so this only returns, with
// false and `error` set, if that failed. On Windows it returns true once
// `program` is started, or with `wait` once it has ended, with its exit code,
// and passes on this process' output then.
bool restart(const fs::path& program, char** argv, const std::vector<std::string>& added,
             bool wait, int& exit_code, std::string& error);

#endif  // IGWL_SELF_UPDATE

}  // namespace platform
}  // namespace igwl

#endif
