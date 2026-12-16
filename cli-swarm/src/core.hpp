// core.hpp - tasks, their git worktrees, and everything you can do to them.
// State is plain files, so the TUI, the orchestrator and the detached
// worker supervisors can all work on it at once.
#pragma once
#include "json.hpp"
#include "util.hpp"

#include <functional>

constexpr int SUPERVISOR_LOCK_FD = 3;

struct Task {
    std::string id, agent, title, model, by; // by: orchestrator name or "you"
    std::string state; // queued running done failed stopped conflict accepted rejected
    std::string base, work, tree; // base: commit it started from; work: final commit
    std::string session, last, result;
    double created = 0, started = 0, ended = 0, touched = 0;
    pid_t pid = 0;
    bool notified = false; // the orchestrator has been told how it ended

    bool active() const { return state == "queued" || state == "running"; }
    bool closed() const { return state == "accepted" || state == "rejected"; }
    Json to_json() const;
    static Task from_json(const Json &j);
};

class Swarm {
public:
    explicit Swarm(const fs::path &start); // finds the repository; throws if there is none

    const fs::path root; // the user's project
    const fs::path dir;  // our state for it, outside the project

    std::vector<Task> tasks();
    Task get(const std::string &id);
    Task update(const std::string &id, const std::function<void(Task &)> &change);
    fs::path task_dir(const std::string &id) const { return dir / "tasks" / id; }
    void log(const std::string &id, const char *kind, std::string_view text);

    std::string delegate(const std::string &agent, const std::string &title, const std::string &brief,
                         const std::string &model, const std::string &on, const std::string &by);
    void send(const std::string &id, const std::string &message, const std::string &by);
    std::string accept(const std::string &id); // returns a diffstat
    void reject(const std::string &id);
    void stop(const std::string &id);

    std::string diff(const Task &t);   // works on running tasks too
    std::string report(const Task &t); // result plus changed files
    std::string branch() const;

    Json config(const std::string &agent) const;
    std::string find_bin(const std::string &agent) const; // throws when missing

private:
    std::string git(std::vector<std::string> args, const fs::path &cwd = {}, const Env &env = {},
                    const std::string &input = "") const; // throws on failure
    Proc try_git(std::vector<std::string> args, const fs::path &cwd = {}) const;
    std::string snapshot(const fs::path &tree, const std::string &parent) const;
    std::string head() const;
    std::string work_commit(const Task &t);
    bool alive(const Task &t) const;
    Task idle(const std::string &id, const char *verb);
    void drop_tree(const Task &t) const;
    void launch(const std::string &id);
};
