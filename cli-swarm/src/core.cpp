#include "core.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

static const char PREAMBLE[] = R"(You are a worker in a small team. An orchestrator wrote the brief below and
will read your final message; nobody is watching this session live.

- Your current directory is a private git worktree of the project. Work only
  inside it. Do not commit, push, or run cli-swarm: your file changes are
  collected from the working tree when you finish.
- It is a fresh checkout: ignored files such as node_modules are absent.
- Nobody can answer questions mid-task. If a decision is genuinely blocking,
  stop and put the question in your final message; you can be resumed.
- End with a short report: what you changed, how you checked it (with the real
  outcome, including failures), and anything unfinished.

BRIEF
)";

// --- task records ----------------------------------------------------------

Json Task::to_json() const {
    Json j = Json::object();
    j.set("id", id).set("agent", agent).set("title", title).set("model", model).set("by", by)
     .set("state", state).set("base", base).set("work", work).set("tree", tree)
     .set("session", session).set("last", last).set("result", result)
     .set("created", created).set("started", started).set("ended", ended).set("touched", touched)
     .set("pid", int(pid)).set("notified", notified);
    return j;
}

Task Task::from_json(const Json &j) {
    Task t;
    t.id = j["id"].str(); t.agent = j["agent"].str(); t.title = j["title"].str();
    t.model = j["model"].str(); t.by = j["by"].str(); t.state = j["state"].str();
    t.base = j["base"].str(); t.work = j["work"].str(); t.tree = j["tree"].str();
    t.session = j["session"].str(); t.last = j["last"].str(); t.result = j["result"].str();
    t.created = j["created"].num(); t.started = j["started"].num(); t.ended = j["ended"].num();
    t.touched = j["touched"].num(); t.pid = pid_t(j["pid"].num()); t.notified = j["notified"].truthy();
    return t;
}

static fs::path find_root(const fs::path &start) {
    Proc p = run({"git", "rev-parse", "--show-toplevel"}, {.cwd = start, .env = {}, .input = {}});
    if (p.code) throw Error(start.string() + " is not inside a git repository (run `git init` first)");
    return trim(p.out);
}

static fs::path state_dir(const fs::path &root) {
    const char *xdg = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    fs::path base = xdg && *xdg ? fs::path(xdg) : fs::path(home ? home : "/tmp") / ".local/state";
    uint64_t h = 1469598103934665603ull; // FNV-1a keeps same-named projects apart
    for (unsigned char c : root.string()) h = (h ^ c) * 1099511628211ull;
    char tail[10];
    std::snprintf(tail, sizeof tail, "-%08x", unsigned(h ^ h >> 32));
    return base / "cli-swarm" / (root.filename().string() + tail);
}

Swarm::Swarm(const fs::path &start) : root(find_root(start)), dir(state_dir(root)) {
    fs::create_directories(dir / "tasks");
    fs::create_directories(dir / "worktrees");
}

static bool valid_id(const std::string &id) {
    return id.size() > 1 && id.size() < 9 && id[0] == 't' &&
           std::all_of(id.begin() + 1, id.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// A supervisor holds this lock for as long as it lives; see launch().
bool Swarm::alive(const Task &t) const { return !FileLock(task_dir(t.id) / "alive.lock", false); }

Task Swarm::get(const std::string &id) {
    auto load = [&] {
        std::string text = valid_id(id) ? read_file(task_dir(id) / "task.json") : "";
        if (text.empty()) throw Error("no task '" + id + "'");
        return Task::from_json(Json::parse(text));
    };
    Task t = load();
    // A supervisor that vanished (reboot, OOM kill) can't record its own failure.
    if (t.active() && t.pid > 0 && !alive(t)) {
        pid_t gone = t.pid;
        t = update(id, [&](Task &u) {
            if (!u.active() || u.pid != gone) return; // it finished, or was relaunched, meanwhile
            u.state = "failed"; u.ended = now(); u.notified = false;
            u.result = "The worker process died unexpectedly.";
        });
    }
    return t;
}

std::vector<Task> Swarm::tasks() {
    std::vector<Task> v;
    for (auto &e : fs::directory_iterator(dir / "tasks")) {
        std::string id = e.path().filename();
        if (valid_id(id) && fs::exists(e.path() / "task.json")) v.push_back(get(id));
    }
    std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return std::stoi(a.id.substr(1)) < std::stoi(b.id.substr(1)); });
    return v;
}

Task Swarm::update(const std::string &id, const std::function<void(Task &)> &change) {
    FileLock l(dir / "state.lock");
    fs::path p = task_dir(id) / "task.json";
    std::string text = read_file(p);
    Task t = text.empty() ? Task{} : Task::from_json(Json::parse(text));
    change(t);
    write_file(p, t.to_json().dump());
    return t;
}

void Swarm::log(const std::string &id, const char *kind, std::string_view text) {
    Json j = Json::object();
    j.set("t", now()).set("k", kind).set("x", trim(clean(text)));
    append_file(task_dir(id) / "log.jsonl", j.dump() + "\n");
}

// --- configuration ---------------------------------------------------------

Json Swarm::config(const std::string &agent) const {
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    fs::path p = (xdg && *xdg ? fs::path(xdg) : fs::path(home ? home : "/") / ".config") / "cli-swarm/config.json";
    std::string text = read_file(p);
    if (text.empty()) return {};
    try { return Json::parse(text)[agent]; }
    catch (const std::exception &e) { throw Error(p.string() + ": " + e.what()); }
}

std::string Swarm::find_bin(const std::string &agent) const {
    std::string set = config(agent)["bin"].str(), found = which(set.empty() ? agent : set);
    if (agent == "local" && set.empty()) return find_bin("codex");
    // The ChatGPT desktop app ships a full Codex CLI that isn't on PATH.
    if (found.empty() && set.empty() && agent == "codex") found = which("/usr/lib/chatgpt/resources/codex");
    if (found.empty()) throw Error((set.empty() ? agent : set) + " is not installed (or set \"bin\" for " + agent + " in the config)");
    return found;
}

// --- git -------------------------------------------------------------------

Proc Swarm::try_git(std::vector<std::string> args, const fs::path &cwd) const {
    args.insert(args.begin(), "git");
    return run(args, {.cwd = cwd.empty() ? root : cwd, .env = {}, .input = {}});
}

std::string Swarm::git(std::vector<std::string> args, const fs::path &cwd, const Env &env, const std::string &input) const {
    args.insert(args.begin(), "git");
    Proc p = run(args, {.cwd = cwd.empty() ? root : cwd, .env = env, .input = input});
    if (p.code) throw Error("git " + args[1] + " failed: " + trim(p.err));
    return p.out;
}

std::string Swarm::head() const { // "" in a repository without commits
    Proc p = try_git({"rev-parse", "--verify", "-q", "HEAD"});
    return p.code ? "" : trim(p.out);
}

std::string Swarm::branch() const { return trim(try_git({"branch", "--show-current"}).out); }

// Commit a working tree exactly as it is, without touching its index or HEAD.
std::string Swarm::snapshot(const fs::path &tree, const std::string &parent) const {
    std::string pattern = (dir / "index-XXXXXX").string();
    int fd = mkstemp(pattern.data());
    if (fd < 0) throw Error("cannot create a temporary index in " + dir.string());
    close(fd);
    struct Cleanup {
        std::string p;
        ~Cleanup() { std::error_code ec; fs::remove(p, ec); fs::remove(p + ".lock", ec); }
    } cleanup{pattern};
    fs::path index = tree / trim(git({"rev-parse", "--git-path", "index"}, tree));
    if (fs::exists(index)) fs::copy_file(index, pattern, fs::copy_options::overwrite_existing);
    else fs::remove(pattern); // git rejects a zero-byte index
    Env env{{"GIT_INDEX_FILE", pattern}};
    git({"add", "-A"}, tree, env);
    std::string oid = trim(git({"write-tree"}, tree, env));
    std::vector<std::string> args{"commit-tree", oid, "-m", "cli-swarm snapshot"};
    if (!parent.empty()) args.insert(args.end(), {"-p", parent});
    return trim(git(args, tree, {{"GIT_AUTHOR_NAME", "cli-swarm"}, {"GIT_AUTHOR_EMAIL", "cli-swarm@localhost"},
                                 {"GIT_COMMITTER_NAME", "cli-swarm"}, {"GIT_COMMITTER_EMAIL", "cli-swarm@localhost"}}));
}

std::string Swarm::work_commit(const Task &t) {
    if (!t.work.empty()) return t.work;
    if (t.state == "rejected") throw Error(t.id + " was rejected; its changes are gone");
    std::string c = snapshot(t.tree, t.base);
    git({"update-ref", "refs/cli-swarm/" + t.id, c}); // keep it from being pruned
    return c;
}

void Swarm::drop_tree(const Task &t) const {
    try_git({"worktree", "remove", "--force", t.tree});
    std::error_code ec;
    fs::remove_all(t.tree, ec);
    try_git({"worktree", "prune"});
}

std::string Swarm::diff(const Task &t) { return git({"diff", t.base, work_commit(t)}); }

std::string Swarm::report(const Task &t) {
    std::string s = t.id + " [" + t.agent + "] " + t.state + ": " + t.title + "\n\n" +
                    (t.result.empty() ? "(no report)" : trim(clean(t.result)));
    if (t.state != "rejected") {
        std::string stat = git({"diff", "--stat", t.base, work_commit(t)});
        s += "\n\nChanged files:\n" + (stat.empty() ? "(none)" : stat);
    }
    return s;
}

// --- actions ---------------------------------------------------------------

Task Swarm::idle(const std::string &id, const char *verb) {
    Task t = get(id);
    if (t.active()) throw Error(id + " is still " + t.state + "; stop it or let it finish before you " + verb + " it");
    if (t.closed()) throw Error(id + " is already " + t.state);
    return t;
}

// Start the detached supervisor. It leads its own process group, so it
// survives the TUI and can be stopped together with the agent it runs.
void Swarm::launch(const std::string &id) {
    int fd[2];
    if (pipe2(fd, O_CLOEXEC)) throw Error("pipe failed");
    pid_t mid = fork();
    if (mid < 0) throw Error("fork failed");
    if (mid == 0) {
        if (fork() != 0) _exit(0);
        setsid();
        // Take the lock before anyone learns our pid, so a live task never
        // looks dead. It stays on fd 3 across exec; supervise() keeps it from
        // leaking into the agent.
        int held = open((task_dir(id) / "alive.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (held < 0 || flock(held, LOCK_EX) < 0) _exit(1);
        pid_t me = getpid();
        if (write(fd[1], &me, sizeof me) != sizeof me) _exit(1);
        int null = open("/dev/null", O_RDWR);
        int err = open((task_dir(id) / "stderr.log").c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        dup2(null, 0); dup2(null, 1); dup2(err, 2);
        if (held != SUPERVISOR_LOCK_FD) dup2(held, SUPERVISOR_LOCK_FD); else fcntl(held, F_SETFD, 0);
        exec_child({self_path().string(), "_run", id}, root, {});
    }
    close(fd[1]);
    pid_t pid = 0;
    ssize_t n;
    while ((n = read(fd[0], &pid, sizeof pid)) < 0 && errno == EINTR) {}
    close(fd[0]);
    waitpid(mid, nullptr, 0);
    if (n != sizeof pid) throw Error("could not start a supervisor for " + id);
    update(id, [&](Task &t) { t.pid = pid; });
}

std::string Swarm::delegate(const std::string &agent, const std::string &title, const std::string &brief,
                            const std::string &model, const std::string &on, const std::string &by) {
    if (agent != "claude" && agent != "codex" && agent != "local") throw Error("unknown worker '" + agent + "' (claude, codex or local)");
    if (trim(brief).empty()) throw Error("the brief is empty");
    find_bin(agent);
    std::string base = on.empty() ? snapshot(root, head()) : work_commit(idle(on, "build on"));

    int n = 1;
    for (auto &e : fs::directory_iterator(dir / "tasks")) {
        std::string name = e.path().filename();
        if (valid_id(name)) n = std::max(n, std::stoi(name.substr(1)) + 1);
    }
    while (!fs::create_directory(task_dir("t" + std::to_string(n)))) n++;
    std::string id = "t" + std::to_string(n);
    fs::path tree = dir / "worktrees" / id;
    git({"worktree", "add", "--detach", tree.string(), base});

    std::string text = trim(brief);
    write_file(task_dir(id) / "brief.md", text + "\n");
    write_file(task_dir(id) / "prompt.md", PREAMBLE + text + "\n");
    update(id, [&](Task &t) {
        t.id = id; t.agent = agent; t.model = model; t.by = by; t.state = "queued";
        t.title = one_line(title.empty() ? text : title, 70);
        t.base = base; t.tree = tree; t.created = now();
    });
    log(id, "in", text);
    launch(id);
    return id;
}

void Swarm::send(const std::string &id, const std::string &message, const std::string &by) {
    if (trim(message).empty()) throw Error("the message is empty");
    Task t = idle(id, "message");
    if (t.session.empty()) throw Error(id + " never started a session; create a new task instead");
    write_file(task_dir(id) / "prompt.md", trim(message) + "\n");
    update(id, [&](Task &u) {
        u.state = "queued"; u.pid = 0; u.by = by; u.notified = false;
        u.started = u.ended = 0; u.last = "follow-up queued"; u.created = now();
    });
    log(id, "in", message);
    launch(id);
}

std::string Swarm::accept(const std::string &id) {
    FileLock l(dir / "accept.lock");
    Task t = idle(id, "accept");
    if (t.state != "done") throw Error(id + " is " + t.state + ", not done; send it a message or reject it");
    std::string mine = work_commit(t), cur = snapshot(root, head());
    // Three-way merge of the worker's changes into the project as it is now.
    Proc m = try_git({"merge-tree", "--write-tree", "--name-only", "--no-messages", "--merge-base=" + t.base, cur, mine});
    std::vector<std::string> out = lines_of(m.out);
    if (m.code > 1 || out.empty()) throw Error("merge failed: " + trim(m.err));
    if (m.code == 1) {
        git({"reset", "--hard", cur}, t.tree);
        git({"read-tree", "--reset", "-u", out[0]}, t.tree);
        std::vector<std::string> files;
        for (size_t i = 1; i < out.size(); i++) if (!out[i].empty()) files.push_back(out[i]);
        std::string what = id + " conflicts with newer changes in: " + join(files, ", ");
        update(id, [&](Task &u) { u.state = "conflict"; u.base = cur; });
        log(id, "bad", what);
        throw Error(what + ". Your project is untouched. The worker's copy now has conflict markers: "
                    "message " + id + " to resolve them, then accept it again.");
    }
    std::string patch = git({"diff", "--binary", cur, out[0]});
    if (!patch.empty()) git({"apply", "--whitespace=nowarn", "-"}, {}, {}, patch);
    update(id, [&](Task &u) { u.state = "accepted"; u.work = mine; u.notified = true; });
    log(id, "end", "accepted");
    drop_tree(t);
    return git({"diff", "--stat", cur, out[0]});
}

void Swarm::reject(const std::string &id) {
    Task t = idle(id, "reject");
    update(id, [](Task &u) { u.state = "rejected"; u.notified = true; });
    log(id, "end", "rejected");
    drop_tree(t);
    try_git({"update-ref", "-d", "refs/cli-swarm/" + id});
}

void Swarm::stop(const std::string &id) {
    Task t = get(id);
    if (!t.active()) throw Error(id + " is not running");
    if (t.pid > 0 && alive(t)) {
        // TERM first so the agent can clean up its own children, then KILL.
        kill(-t.pid, SIGTERM);
        for (int i = 0; i < 60 && kill(-t.pid, 0) == 0; i++) usleep(50000);
        kill(-t.pid, SIGKILL);
    }
    update(id, [](Task &u) {
        u.state = "stopped"; u.ended = now(); u.notified = false;
        u.result = "Stopped before finishing. Partial changes are kept: message it to resume, or reject it.";
    });
    log(id, "end", "stopped");
}
