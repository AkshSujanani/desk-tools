#include "orchestrator.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

static const char ROLE[] = R"([cli-swarm] You are the orchestrator in cli-swarm, a terminal app. The user
talks to you in its chat panel and watches your workers in the other panels.
Workers: `claude` (Claude Code), `codex` (OpenAI Codex), `local` (llama.cpp).
Use local only when requested or when you are the local orchestrator. If local
is selected, keep tasks local unless the user explicitly requests cloud workers.
)";
static const char SHELL[] = R"(You reach them only through the `cli-swarm` shell command:

  cli-swarm delegate claude -t "Title" <<'EOF'     start a task; brief on stdin
  cli-swarm delegate codex --on t1 -t "Review t1"  start from t1's unaccepted changes
  cli-swarm send t1 <<'EOF'                        follow up in the same worker session
  cli-swarm status | show t1 | diff t1             overview | report | full patch
  cli-swarm accept t1 | reject t1 | stop t1        merge | discard | interrupt

)";
static const char GUIDE[] = R"(How to work:
- Understand what the user wants. Ask only what the project files can't answer
  and what would change the plan. For anything beyond a small task, propose the
  split (who does what) and get a yes before delegating.
- Leave the building to the workers. Quick read-only lookups are fine.
- Split by files so two live tasks never edit the same ones. If one piece
  depends on another, accept the first before starting the second. Each worker
  runs one task at a time; extra ones queue.
- After delegating, end your turn. Never sleep, poll, or wait for a worker: you
  get a message starting with [cli-swarm] when one finishes, and the user can
  only talk to you between turns.
- When a task finishes, read its diff, not just its report: a worker saying
  something works is a claim. Then send corrections, accept, or reject. For
  risky changes have the other worker review with --on.
- accept merges into the user's files, uncommitted. Commit or push only if the
  user asks. If accept reports a conflict, send the worker the listed files to
  resolve, then accept again.
- A brief is all a worker gets besides the project files; it can't see this
  chat. Say what the outcome is, which files it owns or must leave alone, which
  docs matter, and how to check the result.
- Workers start from a copy of the user's files, uncommitted edits included,
  without ignored files such as node_modules. Codex normally has no network, so
  ask before delegating installs to a cloud worker.
- If a task fails, fix the cause before retrying. Tell the user about quota or
  login errors. If a worker asks a question, answer it with send when the
  project or the user already settled it; otherwise ask the user.
- Workers use the user's paid quotas: no duplicate or speculative tasks.
- The panel is narrow. Keep replies short, in plain Markdown without tables.

)";

static const char *const KINDS[] = {"you", "agy", "tool", "info", "bad"};

Orchestrator::Orchestrator(Swarm &s, std::string name) : swarm_(s) {
    if (name.empty()) name = trim(read_file(s.dir / "orchestrator"));
    if (name.empty()) name = s.config("orchestrator").str("agy");
    select(name);
}

void Orchestrator::select(std::string name) {
    if (name != "agy" && name != "claude" && name != "codex" && name != "local")
        throw Error("choose agy, claude, codex or local");
    if (busy_) throw Error("Interrupt the current turn before switching");
    if (name == name_) return;
    fs::path dir = name == "agy" ? swarm_.dir : swarm_.dir / name;
    fs::create_directories(dir);
    if (!name_.empty()) write_file(swarm_.dir / "orchestrator", name);
    shutdown(SIGTERM);
    name_ = name;
    dir_ = dir;
    chat_.clear();
    queue_.clear();
    notes_.clear();
    stream_.reset();
    version_++;
    conversation_ = trim(read_file(dir_ / "conversation"));
    for (auto &l : lines_of(read_file(dir_ / "chat.jsonl"))) {
        try {
            Json j = Json::parse(l);
            for (int k = 0; k < 5; k++)
                if ((j["k"].str() == KINDS[k] || (k == ChatItem::Assistant && j["k"].str() == "assistant"))) chat_.push_back({ChatItem::Kind(k), j["x"].str(), j["failed"].truthy()});
        } catch (const std::exception &) {} // a line cut short by a crash
    }
}

Orchestrator::~Orchestrator() { shutdown(SIGTERM); }

void Orchestrator::save(const ChatItem &c) {
    Json j = Json::object();
    j.set("k", c.kind == ChatItem::Assistant && name_ != "agy" ? "assistant" : KINDS[c.kind]).set("x", c.text);
    if (c.failed) j.set("failed", true);
    append_file(dir_ / "chat.jsonl", j.dump() + "\n");
}

void Orchestrator::add(ChatItem::Kind k, const std::string &text, bool failed) {
    finish_text();
    chat_.push_back({k, trim(clean(text)), failed});
    save(chat_.back());
    version_++;
}

// Streamed text is saved once its step is complete.
void Orchestrator::finish_text() {
    if (step_ < 0) return;
    step_ = -1;
    chat_.back().text = trim(chat_.back().text);
    if (chat_.back().text.empty()) chat_.pop_back();
    else save(chat_.back());
    version_++;
}

void Orchestrator::say(const std::string &text) {
    queue_.push_back({trim(clean(text)), true});
    version_++;
    next();
}

void Orchestrator::tell(const std::string &text) {
    queue_.push_back({"[cli-swarm] " + text, false});
    next();
}

void Orchestrator::note(const std::string &text) { notes_ += "[cli-swarm] " + text + "\n"; }

void Orchestrator::next() {
    if (busy_ || queue_.empty()) return;
    try {
        if (pid_ == 0) start();
    } catch (const std::exception &e) {
        info(e.what(), true); // the queue is kept: the next message tries again
        return;
    }
    Message m = queue_.front();
    queue_.pop_front();
    if (m.mine) add(ChatItem::You, m.text);
    inflight_ = m.text;
    const char *tools = name_ == "codex" || name_ == "local"
        ? "Use the swarm MCP tool for all task actions, including delegation and review. Never run cli-swarm from the shell.\n"
        : SHELL;
    std::string text = (conversation_.empty() ? std::string(ROLE) + tools + GUIDE + "Current orchestrator: " + name_ + "\n" : "") + notes_ + inflight_;
    notes_.clear();
    Json content = Json::object(), msg = Json::object();
    content.set("content", narrow(widen(text))); // always valid UTF-8
    msg.set("event", "user").set("message", content);
    std::string line = name_ == "agy" ? msg.dump() + "\n" : content["content"].str() + "\n";
    busy_ = true;
    version_++;
    for (size_t at = 0; at < line.size();) {
        ssize_t n = write(in_, line.data() + at, line.size() - at);
        if (n > 0) at += size_t(n);
        else if (errno != EINTR) break; // it died; pump() sees the end of its output
    }
    if (name_ != "agy") { close(in_); in_ = -1; }
}

void Orchestrator::start() {
    std::vector<std::string> argv;
    if (name_ == "agy") {
        Json cfg = swarm_.config("agy");
        argv = {swarm_.find_bin("agy"), "--input-format", "stream-json", "--output-format", "stream-json"};
        if (!cfg["model"].str().empty()) argv.insert(argv.end(), {"--model", cfg["model"].str()});
        if (!conversation_.empty()) argv.insert(argv.end(), {"--conversation", conversation_});
    } else {
        Task t;
        t.agent = name_;
        t.tree = swarm_.root;
        t.session = conversation_;
        argv = agent_command(swarm_, t, true);
        replied_ = false;
        stream_.emplace(AgentStream{swarm_, t,
            [this](const std::string &id) {
                if (!id.empty()) write_file(dir_ / "conversation", conversation_ = id);
            },
            [this](const std::string &kind, const std::string &text) {
                if (kind == "say") { add(ChatItem::Assistant, text); replied_ = true; }
                else if (kind == "do") add(ChatItem::Tool, "$ " + text);
                else info(text, true);
            }, {}, {}});
    }
    // Let the orchestrator call this very binary as plain `cli-swarm`, installed or not.
    const char *old = getenv("PATH");
    std::string path = self_path().parent_path().string() + ":" + (old ? old : "/usr/bin:/bin");

    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) throw Error("pipe failed");
    int err = open((dir_ / (name_ + ".log")).c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    pid_t pid = fork();
    if (pid < 0) throw Error("fork failed");
    if (pid == 0) {
        setpgid(0, 0);
        dup2(in[0], 0); dup2(out[1], 1); dup2(err, 2);
        exec_child(argv, swarm_.root, {{"PATH", path}, {"CLI_SWARM_AGY", "1"}, {"CLI_SWARM_ORCHESTRATOR", name_}, {"CLAUDECODE", ""}});
    }
    setpgid(pid, pid);
    close(in[0]); close(out[1]); close(err);
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    pid_ = pid; in_ = in[1]; out_ = out[0];
    buffer_.clear();
}

void Orchestrator::shutdown(int sig) {
    if (pid_ == 0) return;
    if (in_ >= 0) close(in_);
    close(out_);
    in_ = out_ = -1;
    kill(-pid_, sig);
    for (int i = 0; i < 40; i++) {
        if (waitpid(pid_, nullptr, WNOHANG) != 0) { pid_ = 0; break; }
        usleep(50000);
    }
    if (pid_) { kill(-pid_, SIGKILL); waitpid(pid_, nullptr, 0); pid_ = 0; }
}

void Orchestrator::interrupt() {
    if (!busy_) return;
    shutdown(SIGINT);
    busy_ = false;
    inflight_.clear();
    info("Interrupted");
    note("The user interrupted your previous turn.");
    next();
}

void Orchestrator::forget() {
    shutdown(SIGTERM);
    busy_ = false;
    step_ = -1;
    queue_.clear();
    notes_.clear();
    conversation_.clear();
    chat_.clear();
    std::error_code ec;
    fs::remove(dir_ / "conversation", ec);
    fs::remove(dir_ / "chat.jsonl", ec);
    version_++;
}

void Orchestrator::pump() {
    char b[65536];
    while (out_ >= 0) {
        ssize_t n = read(out_, b, sizeof b);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n <= 0) { ended(); return; }
        buffer_.append(b, size_t(n));
        for (size_t nl; (nl = buffer_.find('\n')) != buffer_.npos;) {
            std::string line = buffer_.substr(0, nl);
            buffer_.erase(0, nl + 1);
            try { event(Json::parse(line)); } catch (const std::runtime_error &) {} // not an event
        }
    }
}

// agy closed its output without being asked to.
void Orchestrator::ended() {
    shutdown(SIGTERM);
    std::string err = trim(clean(read_file(dir_ / (name_ + ".log"))));
    if (stream_) {
        busy_ = false;
        inflight_.clear();
        if (stream_->error.empty()) {
            if (stream_->result.empty()) info(name_ + " stopped. " + one_line(err, 600), true);
            else if (!replied_) add(ChatItem::Assistant, stream_->result);
        }
        stream_.reset();
        version_++;
        next();
        return;
    }
    bool lost = !conversation_.empty() && err.find("not found") != err.npos;
    bool was_busy = std::exchange(busy_, false);
    std::string retry = std::exchange(inflight_, "");
    finish_text();
    if (lost) { // the saved conversation is gone: carry on in a new one
        conversation_.clear();
        std::error_code ec;
        fs::remove(dir_ / "conversation", ec);
        info("The previous agy conversation no longer exists; starting a new one.");
        if (!retry.empty()) queue_.push_front({retry, false});
        next();
    } else if (was_busy) {
        if (err.size() > 600) err = err.substr(err.size() - 600);
        info("agy stopped unexpectedly. " + (err.empty() ? "It left no message." : err), true);
    }
}

void Orchestrator::event(const Json &e) {
    if (stream_) { stream_->event(e); return; }
    std::string type = e["event"].str();
    if (type == "init") {
        std::string id = e["conversation_id"].str();
        if (!id.empty() && id != conversation_) write_file(dir_ / "conversation", conversation_ = id);
    } else if (type == "step_update") {
        const Json &u = e["step_update"];
        double step = u["step_index"].num();
        bool done = u["state"].str() == "DONE" || u["state"].str() == "ERROR";
        if (u["step_type"].str() == "agent_response") {
            std::string delta = clean(u["text_delta"].str());
            if (!delta.empty()) {
                if (step != step_) {
                    finish_text();
                    chat_.push_back({ChatItem::Assistant, ""});
                    step_ = step;
                }
                chat_.back().text += delta;
                version_++;
            }
            if (done && step == step_) finish_text();
        } else if (u["step_type"].str() == "tool" && done) {
            const Json &info = u["tool_info"];
            std::string arg, out = info["output"].str();
            for (auto &[k, v] : info["parameters"].fields())
                if (arg.empty()) arg = v.str();
            bool failed = u["state"].str() == "ERROR" ||
                          (out.find("exited with code ") != out.npos && out.find("exited with code 0") == out.npos);
            std::string name = u["tool_name"].str();
            std::string first = arg.substr(0, arg.find("\n"));
            add(ChatItem::Tool, name == "run_command" ? "$ " + one_line(first, 300) : name + " " + one_line(first, 300), failed);
        }
    } else if (type == "result") {
        finish_text();
        busy_ = false;
        inflight_.clear();
        version_++;
        const Json &r = e["result"];
        if (r["status"].str() != "SUCCESS") info("agy: " + r["error"].str(r["status"].str("turn failed")), true);
        next();
    }
}
