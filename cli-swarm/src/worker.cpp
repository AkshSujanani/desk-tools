#include "worker.hpp"
#include "quota.hpp"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

using Argv = std::vector<std::string>;

static Argv claude_command(Swarm &s, const Task &t, const std::string &model) {
    // The empty strict MCP config keeps your connectors out of unattended runs.
    Argv a{s.find_bin("claude"), "-p", "--output-format", "stream-json", "--verbose",
           "--permission-mode", "auto", "--permission-prompts", "none", "--strict-mcp-config"};
    if (!model.empty()) a.insert(a.end(), {"--model", model});
    if (!t.session.empty()) a.insert(a.end(), {"--resume", t.session});
    return a;
}

// A top-level `key = "value"` from Codex's config.toml.
static std::string codex_default(const std::string &key) {
    fs::path p = codex_home() / "config.toml";
    for (auto &raw : lines_of(read_file(p))) {
        std::string l = trim(raw);
        if (!l.empty() && l[0] == '[') break; // first table: top level is over
        auto eq = l.find('=');
        if (eq == l.npos || trim(std::string_view(l).substr(0, eq)) != key) continue;
        auto a = l.find('"', eq), b = a == l.npos ? a : l.find('"', a + 1);
        if (b != l.npos) return l.substr(a + 1, b - a - 1);
    }
    return "";
}

Argv agent_command(Swarm &s, const Task &t, bool orchestrator) {
    Json cfg = s.config(t.agent);
    std::string model = t.model.empty() ? cfg["model"].str() : t.model;
    if (t.agent == "claude") return claude_command(s, t, model);
    // Skip the user config so desktop and browser plugins stay out of
    // unattended runs, but keep the model choice it contains.
    bool net = cfg["network"].truthy();
    Argv a{s.find_bin(t.agent), "exec", "--json", "--ignore-user-config", "-s", "workspace-write", "-C", t.tree,
           "-c", "approval_policy=\"never\"",
           "-c", std::string("sandbox_workspace_write.network_access=") + (net ? "true" : "false")};
    if (orchestrator) {
        a.insert(a.end(), {"-c", "mcp_servers.swarm.command=" + Json(self_path().string()).dump(),
                           "-c", "mcp_servers.swarm.args=" + Json::array({"_mcp", t.agent}).dump(),
                           "-c", "mcp_servers.swarm.cwd=" + Json(t.tree).dump(),
                           "-c", "mcp_servers.swarm.env_vars=[\"XDG_STATE_HOME\",\"XDG_CONFIG_HOME\",\"CODEX_HOME\"]",
                           "-c", "mcp_servers.swarm.required=true"});
    }
    if (t.agent == "local") {
        std::string url = cfg["base_url"].str("http://127.0.0.1:8080/v1");
        if (url.empty()) throw Error("local.base_url must point to llama-server");
        if (model.empty()) model = "local";
        a.insert(a.end(), {"-c", "model_provider=\"llamacpp\"",
                           "-c", "model_providers.llamacpp.name=\"llama.cpp\"",
                           "-c", "model_providers.llamacpp.base_url=" + Json(url).dump(),
                           "-c", "model_providers.llamacpp.wire_api=\"responses\"",
                           "-c", "model_providers.llamacpp.requires_openai_auth=false"});
    } else if (model.empty()) {
        model = codex_default("model");
        std::string effort = codex_default("model_reasoning_effort");
        if (!effort.empty()) a.insert(a.end(), {"-c", "model_reasoning_effort=\"" + effort + "\""});
    }
    if (!model.empty()) a.insert(a.end(), {"-m", model});
    if (!t.session.empty()) a.insert(a.end(), {"resume", t.session});
    a.push_back("-");
    return a;
}

void AgentStream::fail(const std::string &text) {
    error = text.empty() ? "unknown error" : text;
    note("bad", error);
}

void AgentStream::claude(const Json &e) {
    std::string type = e["type"].str();
    if (type == "system" && e["subtype"].str() == "init") session(e["session_id"].str());
    else if (type == "assistant") {
        for (auto &b : e["message"]["content"].items()) {
            if (b["type"].str() == "text") note("say", b["text"].str());
            else if (b["type"].str() == "tool_use") {
                std::string arg;
                for (const char *k : {"command", "file_path", "pattern", "query", "description", "url"})
                    if (arg.empty()) arg = b["input"][k].str();
                note("do", b["name"].str() + " " + one_line(arg, 300));
            }
        }
    } else if (type == "user") {
        for (auto &b : e["message"]["content"].items())
            if (b["type"].str() == "tool_result" && b["is_error"].truthy())
                note("bad", one_line(b["content"].str("tool failed"), 300));
    } else if (type == "rate_limit_event") {
        const Json &w = e["rate_limit_info"]["unifiedWindows"];
        if (!w.is_null()) write_file(swarm.dir / "quota.json", w.dump());
    } else if (type == "result") {
        std::string text = e["result"].str(e["subtype"].str());
        if (e["is_error"].truthy()) fail(text); else result = text;
    }
}

// Codex reports `/bin/bash -lc '<command>'`; only the command is interesting.
static std::string unwrap(std::string c) {
    size_t lc = c.find(" -lc ");
    if (lc == c.npos || lc > 20) return c;
    c = c.substr(lc + 5);
    if (c.size() > 1 && (c[0] == '\'' || c[0] == '"') && c.back() == c[0]) c = c.substr(1, c.size() - 2);
    return c;
}

void AgentStream::codex(const Json &e) {
    std::string type = e["type"].str(), what = e["item"]["type"].str();
    const Json &item = e["item"];
    if (type == "thread.started") session(e["thread_id"].str());
    else if (type == "item.started" && what == "command_execution") note("do", one_line(unwrap(item["command"].str()), 300));
    else if (type == "item.started" && what == "mcp_tool_call")
        note("do", item["tool"].str() + " " + item["arguments"]["action"].str() + " " + item["arguments"]["id"].str());
    else if (type == "item.completed") {
        if (what == "agent_message") note("say", result = item["text"].str()); // the last one is the report
        else if (what == "command_execution" && item["exit_code"].num() != 0) {
            std::string o = item["aggregated_output"].str();
            note("bad", "exit " + std::to_string(int(item["exit_code"].num())) + ": " +
                        one_line(o.size() > 300 ? o.substr(o.size() - 300) : o, 300));
        } else if (what == "file_change") {
            Argv paths;
            for (auto &c : item["changes"].items()) {
                std::string p = c["path"].str();
                if (p.starts_with(task.tree + "/")) p = p.substr(task.tree.size() + 1);
                paths.push_back(p);
            }
            note("do", "edit " + join(paths, ", "));
        } else if (what == "error") note("bad", item["message"].str());
    } else if (type == "turn.failed") fail(e["error"]["message"].str());
    else if (type == "error") fail(e["message"].str());
}

void AgentStream::event(const Json &e) {
    task.agent == "claude" ? claude(e) : codex(e);
}

namespace {
struct Turn : AgentStream {
    Turn(Swarm &s, Task t) : AgentStream{s, std::move(t),
        [this](const std::string &sid) {
            if (!sid.empty()) swarm.update(task.id, [&](Task &u) { u.session = sid; });
        },
        [this](const std::string &kind, const std::string &text) {
            if (trim(text).empty()) return;
            swarm.log(task.id, kind.c_str(), text);
            swarm.update(task.id, [&](Task &u) { u.last = one_line(text, 120); u.touched = now(); });
        }, {}, {}} {}

    void line(const std::string &text) {
        append_file(swarm.task_dir(task.id) / "events.jsonl", text + "\n");
        Json e;
        try { e = Json::parse(text); } catch (const std::exception &) { return; } // not an event
        event(e);
    }

    int run_agent() {
        Argv argv = agent_command(swarm, task, false);
        fs::path d = swarm.task_dir(task.id);
        int fd[2];
        if (pipe2(fd, O_CLOEXEC)) throw Error("pipe failed");
        pid_t pid = fork();
        if (pid < 0) throw Error("fork failed");
        if (pid == 0) {
            int in = open((d / "prompt.md").c_str(), O_RDONLY);
            dup2(in, 0); dup2(fd[1], 1); // stderr already goes to stderr.log
            exec_child(argv, task.tree, {{"CLI_SWARM_WORKER", task.id}, {"CLI_SWARM_ORCHESTRATOR", ""},
                                         {"CLI_SWARM_AGY", ""}, {"CLAUDECODE", ""},
                                         {"CLAUDE_CODE_ENTRYPOINT", ""}, {"CLAUDE_CODE_SESSION_ID", ""}});
        }
        close(fd[1]);
        std::string buf;
        char b[65536];
        for (ssize_t n; (n = read(fd[0], b, sizeof b)) != 0;) {
            if (n < 0) { if (errno == EINTR) continue; break; }
            buf.append(b, size_t(n));
            size_t from = 0;
            for (size_t nl; (nl = buf.find('\n', from)) != buf.npos; from = nl + 1) line(buf.substr(from, nl - from));
            buf.erase(0, from);
        }
        if (!buf.empty()) line(buf);
        close(fd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    }
};
}

static FileLock wait_for_slot(Swarm &s, const std::string &agent) {
    int slots = std::max(1, int(s.config(agent)["parallel"].num(1)));
    while (true) {
        for (int i = 0; i < slots; i++) {
            FileLock l(s.dir / ("slot-" + agent + "-" + std::to_string(i) + ".lock"), false);
            if (l) return l;
        }
        usleep(300000);
    }
}

int supervise(Swarm &swarm, const std::string &id) {
    fcntl(SUPERVISOR_LOCK_FD, F_SETFD, FD_CLOEXEC);
    Turn turn{swarm, swarm.get(id)};
    try {
        FileLock slot = wait_for_slot(swarm, turn.task.agent);
        swarm.update(id, [](Task &t) { t.state = "running"; t.started = t.touched = now(); t.last = "starting"; });
        auto errors = swarm.task_dir(id) / "stderr.log";
        size_t before = read_file(errors).size();
        int code = turn.run_agent();
        if (turn.error.empty() && (code || turn.result.empty())) {
            std::string e = read_file(errors).substr(before);
            turn.fail(turn.task.agent + " exited with code " + std::to_string(code) + "\n" +
                      (turn.result.empty() ? trim(e.size() > 800 ? e.substr(e.size() - 800) : e) : turn.result));
        }
    } catch (const std::exception &e) { turn.fail(e.what()); }
    std::string state = turn.error.empty() ? "done" : "failed";
    swarm.log(id, "end", state);
    swarm.update(id, [&](Task &t) {
        t.state = state; t.ended = now(); t.notified = false;
        t.result = turn.error.empty() ? turn.result : turn.error;
    });
    return 0;
}
