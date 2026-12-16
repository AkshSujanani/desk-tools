// worker.hpp - the detached supervisor that runs one agent turn.
#pragma once
#include "core.hpp"

int supervise(Swarm &swarm, const std::string &id);

// Claude print and Codex exec use the same streams in either role.
std::vector<std::string> agent_command(Swarm &s, const Task &task, bool orchestrator);

struct AgentStream {
    Swarm &swarm;
    Task task;
    std::function<void(const std::string &)> session;
    std::function<void(const std::string &, const std::string &)> note;
    std::string result, error;

    void event(const Json &e);
    void fail(const std::string &text);
private:
    void claude(const Json &e);
    void codex(const Json &e);
};
