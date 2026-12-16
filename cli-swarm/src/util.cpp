#include "util.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

double now() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string read_file(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    if (f) s << f.rdbuf();
    return s.str();
}

void write_file(const fs::path &p, std::string_view text) {
    fs::path tmp = p;
    tmp += ".tmp" + std::to_string(getpid());
    {
        std::ofstream f(tmp, std::ios::binary);
        f.write(text.data(), std::streamsize(text.size()));
        if (!f.flush()) throw Error("cannot write " + p.string());
    }
    fs::rename(tmp, p);
}

void append_file(const fs::path &p, std::string_view text) {
    std::ofstream f(p, std::ios::binary | std::ios::app);
    f.write(text.data(), std::streamsize(text.size()));
}

std::string trim(std::string_view s) {
    auto a = s.find_first_not_of(" \t\r\n");
    if (a == s.npos) return "";
    return std::string(s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1));
}

std::vector<std::string> lines_of(std::string_view s) {
    std::vector<std::string> out;
    while (!s.empty()) {
        auto n = s.find('\n');
        out.emplace_back(s.substr(0, n));
        if (n == s.npos) break;
        s.remove_prefix(n + 1);
    }
    return out;
}

std::string clean(std::string_view s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = s[i];
        if (c == 0x1b) {
            if (i + 1 < s.size() && s[i + 1] == '[') { // CSI ... final byte
                i += 2;
                while (i < s.size() && !(s[i] >= 0x40 && s[i] <= 0x7e)) i++;
            } else if (i + 1 < s.size() && s[i + 1] == ']') { // OSC ... BEL or ST
                i += 2;
                while (i < s.size() && s[i] != 7 && s[i] != 0x1b) i++;
                if (i < s.size() && s[i] == 0x1b) i++;
            } else i++;
        } else if (c == '\t') o += "    ";
        else if (c == '\n' || (c >= 0x20 && c != 0x7f)) o += char(c);
    }
    return o;
}

std::string one_line(std::string_view s, size_t max) {
    std::string o;
    bool gap = false;
    size_t chars = 0;
    for (char c : clean(s)) {
        if (c == ' ' || c == '\n') { gap = !o.empty(); continue; }
        bool starts = (c & 0xC0) != 0x80;
        if (starts && chars + gap >= max) return o + "…";
        if (gap) { o += ' '; chars++; gap = false; }
        o += c;
        chars += starts;
    }
    return o;
}

std::wstring widen(std::string_view s) {
    std::wstring o;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        int extra = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : -1;
        unsigned v = extra <= 0 ? c : c & (0x3F >> extra);
        int k = 1;
        for (; k <= extra && i + k < s.size() && (s[i + k] & 0xC0) == 0x80; k++) v = v << 6 | (s[i + k] & 0x3F);
        bool ok = extra >= 0 && k == extra + 1 && v <= 0x10FFFF && !(v >= 0xD800 && v < 0xE000);
        o += ok ? wchar_t(v) : L'\uFFFD';
        i += ok ? size_t(k) : 1;
    }
    return o;
}

std::string narrow(std::wstring_view w) {
    std::string o;
    for (wchar_t wc : w) {
        unsigned c = unsigned(wc);
        if (c < 0x80) o += char(c);
        else if (c < 0x800) { o += char(0xC0 | c >> 6); o += char(0x80 | (c & 63)); }
        else if (c < 0x10000) { o += char(0xE0 | c >> 12); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
        else { o += char(0xF0 | c >> 18); o += char(0x80 | (c >> 12 & 63)); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
    }
    return o;
}

std::string join(const std::vector<std::string> &v, std::string_view sep) {
    std::string o;
    for (size_t i = 0; i < v.size(); i++) { if (i) o += sep; o += v[i]; }
    return o;
}

std::string hhmmss(double t) {
    time_t tt = time_t(t);
    tm parts{};
    localtime_r(&tt, &parts);
    char b[16];
    strftime(b, sizeof b, "%H:%M:%S", &parts);
    return b;
}

std::string elapsed(double s) {
    long n = s > 0 ? long(s) : 0;
    char b[32];
    if (n >= 3600) std::snprintf(b, sizeof b, "%ld:%02ld:%02ld", n / 3600, n / 60 % 60, n % 60);
    else std::snprintf(b, sizeof b, "%ld:%02ld", n / 60, n % 60);
    return b;
}

void exec_child(const std::vector<std::string> &argv, const fs::path &cwd, const Env &env) {
    signal(SIGPIPE, SIG_DFL);
    if (!cwd.empty() && chdir(cwd.c_str()) != 0) {
        dprintf(2, "cannot enter %s: %s\n", cwd.c_str(), strerror(errno));
        _exit(126);
    }
    for (auto &[k, v] : env) v.empty() ? unsetenv(k.c_str()) : setenv(k.c_str(), v.c_str(), 1);
    std::vector<char *> args;
    for (auto &a : argv) args.push_back(const_cast<char *>(a.c_str()));
    args.push_back(nullptr);
    execvp(args[0], args.data());
    dprintf(2, "cannot run %s: %s\n", args[0], strerror(errno));
    _exit(127);
}

Proc run(const std::vector<std::string> &argv, const RunOpts &opts) {
    int in[2], out[2], err[2];
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC)) throw Error("pipe failed");
    pid_t pid = fork();
    if (pid < 0) throw Error("fork failed");
    if (pid == 0) {
        dup2(in[0], 0); dup2(out[1], 1); dup2(err[1], 2);
        exec_child(argv, opts.cwd, opts.env);
    }
    close(in[0]); close(out[1]); close(err[1]);
    fcntl(in[1], F_SETFL, O_NONBLOCK);

    Proc r;
    size_t sent = 0;
    pollfd p[3] = {{out[0], POLLIN, 0}, {err[0], POLLIN, 0}, {in[1], POLLOUT, 0}};
    if (opts.input.empty()) { close(in[1]); p[2].fd = -1; }
    while (p[0].fd >= 0 || p[1].fd >= 0) {
        if (poll(p, 3, -1) < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < 2; i++) {
            if (p[i].fd < 0 || !p[i].revents) continue;
            char b[65536];
            ssize_t n = read(p[i].fd, b, sizeof b);
            if (n > 0) (i ? r.err : r.out).append(b, size_t(n));
            else if (n == 0 || errno != EINTR) { close(p[i].fd); p[i].fd = -1; }
        }
        if (p[2].fd >= 0 && p[2].revents) {
            ssize_t n = write(p[2].fd, opts.input.data() + sent, opts.input.size() - sent);
            if (n > 0) sent += size_t(n);
            if (sent == opts.input.size() || (n < 0 && errno != EAGAIN && errno != EINTR)) { close(p[2].fd); p[2].fd = -1; }
        }
    }
    if (p[2].fd >= 0) close(p[2].fd);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    r.code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    return r;
}

std::string which(const std::string &name) {
    if (name.find('/') != name.npos) return access(name.c_str(), X_OK) == 0 ? name : "";
    std::istringstream path(getenv("PATH") ? getenv("PATH") : "");
    for (std::string d; std::getline(path, d, ':');) {
        std::string p = d + "/" + name;
        if (!d.empty() && access(p.c_str(), X_OK) == 0 && !fs::is_directory(p)) return p;
    }
    return "";
}

fs::path self_path() { return fs::read_symlink("/proc/self/exe"); }

FileLock::FileLock(const fs::path &p, bool wait) {
    fd_ = open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) throw Error("cannot open " + p.string() + ": " + strerror(errno));
    int r;
    while ((r = flock(fd_, LOCK_EX | (wait ? 0 : LOCK_NB))) < 0 && errno == EINTR) {}
    if (r < 0) { close(fd_); fd_ = -1; }
}

FileLock::~FileLock() { if (fd_ >= 0) close(fd_); }
