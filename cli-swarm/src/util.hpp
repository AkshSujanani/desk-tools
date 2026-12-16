// util.hpp - files, text and child processes.
#pragma once
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// Anything the user should read as a plain message.
struct Error : std::runtime_error { using std::runtime_error::runtime_error; };

double now();
std::string read_file(const fs::path &p);                  // "" when missing
void write_file(const fs::path &p, std::string_view text); // atomic replace
void append_file(const fs::path &p, std::string_view text);

std::string trim(std::string_view s);
std::vector<std::string> lines_of(std::string_view s);
std::string clean(std::string_view s);    // drop escape sequences and control characters
std::string one_line(std::string_view s, size_t max_chars = 160);
std::wstring widen(std::string_view utf8); // invalid bytes become U+FFFD
std::string narrow(std::wstring_view text);
std::string join(const std::vector<std::string> &v, std::string_view sep);
std::string hhmmss(double t);
std::string elapsed(double seconds);

using Env = std::vector<std::pair<std::string, std::string>>; // empty value = unset

struct Proc { int code = -1; std::string out, err; };
struct RunOpts { fs::path cwd; Env env; std::string input; };
Proc run(const std::vector<std::string> &argv, const RunOpts &opts = {});

// For use between fork and exec; does not return.
[[noreturn]] void exec_child(const std::vector<std::string> &argv, const fs::path &cwd, const Env &env);

std::string which(const std::string &name); // "" when not on PATH
fs::path self_path();

class FileLock {
public:
    explicit FileLock(const fs::path &p, bool wait = true);
    ~FileLock();
    FileLock(FileLock &&o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    FileLock(const FileLock &) = delete;
    explicit operator bool() const { return fd_ >= 0; }
private:
    int fd_ = -1;
};
