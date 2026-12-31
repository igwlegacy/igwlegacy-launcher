#include "platform.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
// NOMINMAX keeps the min/max macros from breaking std::min/std::max.
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace igwl {
namespace platform {

const char* target_platform() {
#if defined(_WIN64)
    return "windows-x86_64";
#elif defined(_WIN32)
    return "windows-x86";
#elif defined(__linux__) && defined(__x86_64__)
    return "linux-x86_64";
#elif defined(__linux__) && defined(__i386__)
    return "linux-x86";
#else
    return "unknown";
#endif
}

#if IGWL_SELF_UPDATE
namespace {

// Collects the output of run_program(). The rest of what a program prints that
// never stops is dropped.
void append_output(std::string& output, const char* data, std::size_t size) {
    const std::size_t limit = 4096;
    output.append(data, std::min(size, limit - std::min(limit, output.size())));
}

}  // namespace
#endif

#ifdef _WIN32

fs::path executable_path() {
    // MAX_PATH is not a real limit for long-path aware processes, so grow
    // the buffer until the name fits.
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const DWORD length = GetModuleFileNameW(NULL, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            throw std::runtime_error("GetModuleFileNameW failed");
        }
        if (length < buffer.size()) {
            return fs::path(std::wstring(buffer.data(), length));
        }
        buffer.resize(buffer.size() * 2);
    }
}

const char* launch_key() {
    return "windows";
}

std::string ca_bundle() {
    return std::string();
}

void make_executable(const fs::path&) {}

bool launch(const fs::path& program, const fs::path& directory, std::string& error) {
    // CreateProcessW may modify the command line buffer, so it has to be a
    // writable copy. The program path is quoted in case it contains spaces.
    std::wstring command_line = L"\"" + program.wstring() + L"\"";
    std::vector<wchar_t> buffer(command_line.begin(), command_line.end());
    buffer.push_back(L'\0');

    STARTUPINFOW startup;
    std::memset(&startup, 0, sizeof startup);
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process;
    std::memset(&process, 0, sizeof process);

    if (!CreateProcessW(program.wstring().c_str(), buffer.data(), NULL, NULL, FALSE, 0, NULL,
                        directory.wstring().c_str(), &startup, &process)) {
        error = "could not start " + program.u8string() + " (error " +
                std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

namespace {

// Whether a standard handle already leads somewhere (a file or pipe the
// caller redirected to, or a console); the C runtime binds those itself.
bool std_handle_usable(DWORD which) {
    const HANDLE handle = GetStdHandle(which);
    return handle != NULL && handle != INVALID_HANDLE_VALUE &&
           GetFileType(handle) != FILE_TYPE_UNKNOWN;
}

}  // namespace

void attach_parent_console() {
    // Checked before attaching, which makes the console's handles the
    // standard ones; redirected output must stay redirected.
    const bool stdout_usable = std_handle_usable(STD_OUTPUT_HANDLE);
    const bool stderr_usable = std_handle_usable(STD_ERROR_HANDLE);
    if (stdout_usable && stderr_usable) {
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        // Reconnect the C streams that were bound to nothing at startup.
        if (!stdout_usable) {
            std::freopen("CONOUT$", "w", stdout);
        }
        if (!stderr_usable) {
            std::freopen("CONOUT$", "w", stderr);
        }
    }
}

#if IGWL_SELF_UPDATE

namespace {

// What a Windows function failed with.
std::string last_error() {
    return "error " + std::to_string(static_cast<unsigned long>(GetLastError()));
}

// Closes a handle at the end of the scope.
struct Handle {
    HANDLE value;

    explicit Handle(HANDLE handle) : value(handle) {}
    ~Handle() { close(); }

    void close() {
        if (value != NULL && value != INVALID_HANDLE_VALUE) {
            CloseHandle(value);
        }
        value = NULL;
    }

private:
    Handle(const Handle&);
    Handle& operator=(const Handle&);
};

// Quotes an argument the way the C runtime splits a command line: backslashes
// only count before a quotation mark.
std::wstring quote(const std::wstring& argument) {
    std::wstring quoted = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t c : argument) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        quoted.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        quoted += c;
    }
    quoted.append(backslashes * 2, L'\\');
    return quoted + L"\"";
}

// Renames a file, also over another one. Virus scanners often hold a new file
// for a moment, so it is tried for up to 3 seconds.
bool rename_file(const fs::path& from, const fs::path& to) {
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(from.wstring().c_str(), to.wstring().c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return true;
        }
        if (attempt == 30) {
            return false;
        }
        const DWORD error = GetLastError();
        Sleep(100);
        SetLastError(error);
    }
}

// A copy of a standard handle for a child process to inherit, if it leads to a
// file or pipe. A console isn't passed on: the child attaches to it by itself
// (attach_parent_console()).
HANDLE inheritable_output(DWORD which) {
    const HANDLE handle = GetStdHandle(which);
    DWORD console_mode;
    HANDLE copy = NULL;
    if (!std_handle_usable(which) || GetConsoleMode(handle, &console_mode) ||
        !DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &copy, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
        return NULL;
    }
    return copy;
}

}  // namespace

unsigned long process_id() {
    return GetCurrentProcessId();
}

NewFile::NewFile(const fs::path& path)
    : path_(path),
      file_(CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW,
                        FILE_ATTRIBUTE_NORMAL, NULL)) {
    if (file_ == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("could not create " + path.u8string() + " (" + last_error() + ")");
    }
}

bool NewFile::write(const char* data, std::size_t size) {
    // Never more than what curl passes on at once, so it fits a DWORD.
    DWORD written = 0;
    return WriteFile(file_, data, static_cast<DWORD>(size), &written, NULL) && written == size;
}

void NewFile::finish(const fs::path&) {
    const bool flushed = FlushFileBuffers(file_) != 0;
    const std::string error = last_error();
    close();
    if (!flushed) {
        throw std::runtime_error("could not write " + path_.u8string() + " (" + error + ")");
    }
}

void NewFile::close() {
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
}

bool run_program(const fs::path& program, const std::string& argument,
                 std::chrono::milliseconds limit, const std::atomic<bool>& cancel,
                 std::string& output, std::string& error) {
    SECURITY_ATTRIBUTES inheritable;
    std::memset(&inheritable, 0, sizeof inheritable);
    inheritable.nLength = sizeof inheritable;
    inheritable.bInheritHandle = TRUE;

    HANDLE pipe_read = NULL;
    HANDLE pipe_write = NULL;
    if (!CreatePipe(&pipe_read, &pipe_write, &inheritable, 0)) {
        error = "CreatePipe failed (" + last_error() + ")";
        return false;
    }
    Handle reader(pipe_read);
    Handle writer(pipe_write);
    SetHandleInformation(reader.value, HANDLE_FLAG_INHERIT, 0);
    // With both outputs leading somewhere, the launcher doesn't look for a
    // console.
    Handle null(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &inheritable, OPEN_EXISTING, 0, NULL));

    std::wstring command_line = quote(program.wstring()) + L" " + fs::u8path(argument).wstring();
    std::vector<wchar_t> buffer(command_line.begin(), command_line.end());
    buffer.push_back(L'\0');

    STARTUPINFOW startup;
    std::memset(&startup, 0, sizeof startup);
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null.value;
    startup.hStdOutput = writer.value;
    startup.hStdError = null.value;
    PROCESS_INFORMATION process;
    std::memset(&process, 0, sizeof process);

    // The child inherits the error mode: without a DLL it needs, it fails
    // instead of showing a message that waits for the player.
    const UINT error_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const BOOL started = CreateProcessW(program.wstring().c_str(), buffer.data(), NULL, NULL, TRUE,
                                        CREATE_NO_WINDOW, NULL, NULL, &startup, &process);
    const std::string start_error = last_error();
    SetErrorMode(error_mode);
    if (!started) {
        error = "it could not be started (" + start_error + ")";
        return false;
    }
    Handle thread(process.hThread);
    Handle child(process.hProcess);
    writer.close();

    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + limit;
    for (;;) {
        const bool ended = WaitForSingleObject(child.value, 50) == WAIT_OBJECT_0;
        // Anonymous pipes can't be waited for, so see what is there.
        DWORD available = 0;
        while (PeekNamedPipe(reader.value, NULL, 0, NULL, &available, NULL) && available > 0) {
            char data[512];
            DWORD got = 0;
            if (!ReadFile(reader.value, data, sizeof data, &got, NULL) || got == 0) {
                break;
            }
            append_output(output, data, got);
        }
        if (ended) {
            break;
        }
        const bool cancelled = cancel.load();
        if (cancelled || std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(child.value, 1);
            // Its file can only be deleted once it is gone.
            WaitForSingleObject(child.value, 5000);
            error = cancelled ? "cancelled" : "it didn't exit in time";
            return false;
        }
    }

    DWORD exit_code = 1;
    GetExitCodeProcess(child.value, &exit_code);
    if (exit_code != 0) {
        error = "it exited with code " + std::to_string(static_cast<unsigned long>(exit_code));
        return false;
    }
    return true;
}

void replace_running(const fs::path& replacement, const fs::path& program, const fs::path& old) {
    if (!rename_file(program, old)) {
        throw std::runtime_error("could not rename " + program.u8string() + " (" + last_error() + ")");
    }
    if (!rename_file(replacement, program)) {
        const std::string error = last_error();
        std::string message = "could not replace " + program.u8string() + " (" + error + ")";
        if (!rename_file(old, program)) {
            message += "; the launcher is now " + old.u8string();
        }
        throw std::runtime_error(message);
    }
}

bool restart(const fs::path& program, char**, const std::vector<std::string>& added, bool wait,
             int& exit_code, std::string& error) {
    // The original command line and not argv, which has lost what the ANSI code
    // page can't represent.
    std::wstring command_line = GetCommandLineW();
    for (const std::string& argument : added) {
        command_line += L" " + quote(fs::u8path(argument).wstring());
    }
    std::vector<wchar_t> buffer(command_line.begin(), command_line.end());
    buffer.push_back(L'\0');

    STARTUPINFOW startup;
    std::memset(&startup, 0, sizeof startup);
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process;
    std::memset(&process, 0, sizeof process);

    std::fflush(NULL);
    Handle output(wait ? inheritable_output(STD_OUTPUT_HANDLE) : NULL);
    Handle errors(wait ? inheritable_output(STD_ERROR_HANDLE) : NULL);
    const bool pass_on = output.value != NULL || errors.value != NULL;
    if (pass_on) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = output.value;
        startup.hStdError = errors.value;
    }
    if (!CreateProcessW(program.wstring().c_str(), buffer.data(), NULL, NULL, pass_on, 0, NULL, NULL,
                        &startup, &process)) {
        error = "could not start " + program.u8string() + " (" + last_error() + ")";
        return false;
    }
    Handle thread(process.hThread);
    Handle child(process.hProcess);
    exit_code = 0;
    if (wait) {
        // Whoever reads the output sees its end as soon as the new launcher
        // is done.
        output.close();
        errors.close();
        DWORD code = 1;
        WaitForSingleObject(child.value, INFINITE);
        GetExitCodeProcess(child.value, &code);
        exit_code = static_cast<int>(code);
    }
    return true;
}

#endif  // IGWL_SELF_UPDATE

#else  // Linux

fs::path executable_path() {
    return fs::read_symlink("/proc/self/exe");
}

const char* launch_key() {
    return "linux";
}

std::string ca_bundle() {
    const char* override_path = std::getenv("SSL_CERT_FILE");
    if (override_path && *override_path) {
        return override_path;
    }
    // The usual suspects, in the order curl's own configure script probes
    // them, plus the RHEL/CentOS 7 extracted bundle.
    static const char* const candidates[] = {
        "/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu, Arch, Gentoo
        "/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora, RHEL
        "/usr/share/ssl/certs/ca-bundle.crt",                 // old Red Hat
        "/usr/local/share/certs/ca-root-nss.crt",             // FreeBSD ports layout
        "/etc/ssl/cert.pem",                                  // Alpine, Void
        "/etc/ssl/ca-bundle.pem",                             // openSUSE
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // RHEL/CentOS 7
    };
    for (const char* candidate : candidates) {
        if (access(candidate, R_OK) == 0) {
            return candidate;
        }
    }
    // Nothing found: curl then fails verification with a clear message,
    // which is better than silently skipping it.
    return std::string();
}

void make_executable(const fs::path& file) {
    std::error_code ignored;
    fs::permissions(file,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, ignored);
}

bool launch(const fs::path& program, const fs::path& directory, std::string& error) {
    // The child reports a failing chdir/exec through this pipe. On success
    // exec closes the write end (O_CLOEXEC), so the read below sees EOF.
    int status_pipe[2];
    if (pipe2(status_pipe, O_CLOEXEC) != 0) {
        error = std::string("pipe2 failed: ") + std::strerror(errno);
        return false;
    }

    const std::string program_name = program.string();
    const std::string directory_name = directory.string();

    const pid_t child = fork();
    if (child < 0) {
        error = std::string("fork failed: ") + std::strerror(errno);
        close(status_pipe[0]);
        close(status_pipe[1]);
        return false;
    }

    if (child == 0) {
        // Only async-signal-safe calls from here on: the launcher has other
        // threads, whose locks may be held by threads that no longer exist.
        close(status_pipe[0]);
        int failure = 0;
        if (chdir(directory_name.c_str()) != 0) {
            failure = errno;
        } else {
            execl(program_name.c_str(), program_name.c_str(), static_cast<char*>(NULL));
            failure = errno;
        }
        ssize_t ignored = write(status_pipe[1], &failure, sizeof failure);
        (void)ignored;
        _exit(127);
    }

    close(status_pipe[1]);
    int failure = 0;
    ssize_t received;
    do {
        received = read(status_pipe[0], &failure, sizeof failure);
    } while (received < 0 && errno == EINTR);
    close(status_pipe[0]);

    if (received == static_cast<ssize_t>(sizeof failure)) {
        // Reap the failed child, it has already exited.
        waitpid(child, NULL, 0);
        error = "could not start " + program_name + ": " + std::strerror(failure);
        return false;
    }
    return true;
}

void attach_parent_console() {}

#if IGWL_SELF_UPDATE

unsigned long process_id() {
    return static_cast<unsigned long>(getpid());
}

NewFile::NewFile(const fs::path& path)
    // Not executable before it is complete.
    : path_(path), file_(open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) {
    if (file_ < 0) {
        throw std::runtime_error("could not create " + path.u8string() + ": " + std::strerror(errno));
    }
}

bool NewFile::write(const char* data, std::size_t size) {
    while (size > 0) {
        const ssize_t written = ::write(file_, data, size);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        data += written;
        size -= static_cast<std::size_t>(written);
    }
    return true;
}

void NewFile::finish(const fs::path& model) {
    struct stat status;
    if (stat(model.c_str(), &status) != 0 || fchmod(file_, status.st_mode & 07777) != 0 ||
        fsync(file_) != 0) {
        throw std::runtime_error("could not write " + path_.u8string() + ": " + std::strerror(errno));
    }
    close();
}

void NewFile::close() {
    if (file_ >= 0) {
        ::close(file_);
        file_ = -1;
    }
}

bool run_program(const fs::path& program, const std::string& argument,
                 std::chrono::milliseconds limit, const std::atomic<bool>& cancel,
                 std::string& output, std::string& error) {
    int output_pipe[2];
    if (pipe2(output_pipe, O_CLOEXEC) != 0) {
        error = std::string("pipe2 failed: ") + std::strerror(errno);
        return false;
    }
    // Whoever started the launcher may have it ignore SIGCHLD, and then there
    // would be no exit code to wait for.
    signal(SIGCHLD, SIG_DFL);

    const std::string program_name = program.string();
    const pid_t child = fork();
    if (child < 0) {
        error = std::string("fork failed: ") + std::strerror(errno);
        close(output_pipe[0]);
        close(output_pipe[1]);
        return false;
    }
    if (child == 0) {
        // Only async-signal-safe calls, as in launch(). Errors, such as a
        // missing library, go to where the launcher's own go.
        if (output_pipe[1] == STDOUT_FILENO) {
            fcntl(output_pipe[1], F_SETFD, 0);
        } else {
            dup2(output_pipe[1], STDOUT_FILENO);
        }
        const int null = open("/dev/null", O_RDONLY);
        if (null >= 0) {
            dup2(null, STDIN_FILENO);
        }
        execl(program_name.c_str(), program_name.c_str(), argument.c_str(), static_cast<char*>(NULL));
        _exit(127);
    }
    close(output_pipe[1]);
    fcntl(output_pipe[0], F_SETFL, O_NONBLOCK);

    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + limit;
    int status = 0;
    for (;;) {
        const bool ended = waitpid(child, &status, WNOHANG) == child;
        char data[512];
        ssize_t got;
        while ((got = read(output_pipe[0], data, sizeof data)) > 0) {
            append_output(output, data, static_cast<std::size_t>(got));
        }
        if (ended) {
            break;
        }
        const bool cancelled = cancel.load();
        if (cancelled || std::chrono::steady_clock::now() >= deadline) {
            kill(child, SIGKILL);
            waitpid(child, NULL, 0);
            close(output_pipe[0]);
            error = cancelled ? "cancelled" : "it didn't exit in time";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    close(output_pipe[0]);

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error = WIFEXITED(status) ? "it exited with code " + std::to_string(WEXITSTATUS(status))
                                  : "it was ended by signal " + std::to_string(WTERMSIG(status));
        return false;
    }
    return true;
}

void replace_running(const fs::path& replacement, const fs::path& program, const fs::path&) {
    // In one step. This process keeps the file it was started from.
    if (std::rename(replacement.c_str(), program.c_str()) != 0) {
        throw std::runtime_error("could not replace " + program.u8string() + ": " + std::strerror(errno));
    }
}

bool restart(const fs::path& program, char** argv, const std::vector<std::string>& added, bool, int&,
             std::string& error) {
    std::vector<char*> arguments;
    for (; *argv != NULL; ++argv) {
        arguments.push_back(*argv);
    }
    for (const std::string& argument : added) {
        // execv() doesn't write to them.
        arguments.push_back(const_cast<char*>(argument.c_str()));
    }
    arguments.push_back(NULL);

    std::fflush(NULL);
    execv(program.c_str(), arguments.data());
    error = "could not start " + program.u8string() + ": " + std::strerror(errno);
    return false;
}

#endif  // IGWL_SELF_UPDATE

#endif

#if IGWL_SELF_UPDATE

NewFile::~NewFile() {
    close();
}

#endif

}  // namespace platform
}  // namespace igwl
