// Command line and TUI entry point.
#include "ui.hpp"
#include "worker.hpp"

#include <csignal>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <map>
#include <unistd.h>

int serve_swarm(Swarm &s, const std::string &owner);

static const char USAGE[] = R"(usage: cli-swarm [--orchestrator agy|claude|codex|local] [DIR]
  -o NAME                           select an orchestrator for this run

These are what the orchestrator runs; they work from any shell inside the project too:
  cli-swarm delegate claude|codex|local [-t TITLE] [-m MODEL] [--on ID] [BRIEF]
  cli-swarm send ID [MESSAGE]       follow up in the same worker session
  cli-swarm status                  one line per task
  cli-swarm show ID                 report and changed files
  cli-swarm diff ID                 full patch
  cli-swarm accept ID               merge into the project, uncommitted
  cli-swarm reject ID               discard the changes
  cli-swarm stop ID                 interrupt a running worker
  cli-swarm doctor                  check that the three CLIs are usable

BRIEF and MESSAGE are read from stdin when omitted.
)";

static std::string text_or_stdin(const std::string &arg) {
    if (!arg.empty() || isatty(0)) return arg;
    return {std::istreambuf_iterator<char>(std::cin), {}};
}

static int doctor(Swarm &s) {
    bool ok = true;
    const std::vector<std::pair<std::string, std::vector<std::string>>> checks{
        {"agy", {"--version"}}, {"claude", {"--version"}}, {"claude", {"auth", "status"}},
        {"codex", {"--version"}}, {"codex", {"login", "status"}}};
    for (auto &[name, args] : checks) {
        bool version = args[0] == "--version", good = false;
        std::string what;
        try {
            std::vector<std::string> argv{s.find_bin(name)};
            argv.insert(argv.end(), args.begin(), args.end());
            Proc p = run(argv);
            good = p.code == 0;
            what = version ? one_line(p.out) : good ? "logged in" : "not logged in";
        } catch (const Error &e) { what = e.what(); }
        ok = ok && good;
        std::printf("%-5s %-7s %s\n", good ? "ok" : "FAIL", name.c_str(), what.c_str());
    }
    return ok ? 0 : 1;
}

static int command(Swarm &s, const std::string &cmd, std::vector<std::string> args) {
    std::map<std::string, std::string> opt;
    std::vector<std::string> pos;
    for (size_t i = 0; i < args.size(); i++) {
        std::string a = args[i] == "-t" ? "--title" : args[i] == "-m" ? "--model" : args[i];
        if (cmd == "delegate" && (a == "--title" || a == "--model" || a == "--on")) {
            if (++i == args.size()) throw Error(a + " needs a value");
            opt[a] = args[i];
        } else pos.push_back(args[i]);
    }
    const char *owner = getenv("CLI_SWARM_ORCHESTRATOR");
    const std::string by = owner ? owner : getenv("CLI_SWARM_AGY") ? "agy" : "you";
    auto arg = [&](size_t i) { return i < pos.size() ? pos[i] : std::string(); };
    auto id = [&] { if (pos.empty()) throw Error(cmd + " needs a task ID"); return pos[0]; };

    if (cmd == "delegate") {
        std::string t = s.delegate(arg(0), opt["--title"], text_or_stdin(arg(1)), opt["--model"], opt["--on"], by);
        std::cout << t << " delegated to " << arg(0) << "\n";
    } else if (cmd == "send") {
        std::string t = id();
        s.send(t, text_or_stdin(arg(1)), by);
        std::cout << "message sent to " << t << "\n";
    } else if (cmd == "status") {
        auto all = s.tasks();
        if (all.empty()) std::cout << "No tasks yet.\n";
        for (auto &t : all) {
            double start = t.started ? t.started : t.created;
            std::printf("%-4s %-7s %-9s %8s  %s\n", t.id.c_str(), t.agent.c_str(), t.state.c_str(),
                        elapsed((t.ended ? t.ended : now()) - start).c_str(), t.title.c_str());
        }
    } else if (cmd == "show") {
        Task t = s.get(id());
        std::cout << "Brief:\n" << read_file(s.task_dir(t.id) / "brief.md") << "\n";
        if (t.active()) std::cout << t.id << " is " << t.state << ": " << t.last << "\n";
        else std::cout << s.report(t) << "\n";
    } else if (cmd == "diff") std::cout << s.diff(s.get(id()));
    else if (cmd == "accept") {
        std::string stat = s.accept(id());
        std::cout << id() << " accepted; the changes are in the project, uncommitted\n"
                  << (stat.empty() ? "(no changes)\n" : stat);
    } else if (cmd == "reject") { s.reject(id()); std::cout << id() << " rejected\n"; }
    else if (cmd == "stop") { s.stop(id()); std::cout << id() << " stopped\n"; }
    else if (cmd == "doctor") return doctor(s);
    else throw Error("unknown command '" + cmd + "' (see cli-swarm --help)");
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    std::vector<std::string> args(argv + 1, argv + argc);
    try {
        if (!args.empty() && (args[0] == "-h" || args[0] == "--help" || args[0] == "help")) { std::cout << USAGE; return 0; }
        if (getenv("CLI_SWARM_WORKER")) throw Error("workers can't use cli-swarm; finish your task and report back");
        std::string orchestrator;
        if (!args.empty() && (args[0] == "--orchestrator" || args[0] == "-o")) {
            if (args.size() < 2 || args.size() > 3 || args[1].empty()) throw Error("expected -o NAME [DIR]");
            orchestrator = args[1];
            args.erase(args.begin(), args.begin() + 2);
            if (!args.empty() && !fs::is_directory(args[0])) throw Error("invalid project directory");
        }
        if (args.empty() || (args.size() == 1 && fs::is_directory(args[0]))) {
            if (!isatty(0) || !isatty(1)) throw Error("the interface needs a terminal (see cli-swarm --help)");
            if (getenv("CLI_SWARM_AGY")) throw Error("already running inside cli-swarm");
            Swarm s(args.empty() ? fs::current_path() : fs::absolute(args[0]));
            return run_ui(s, orchestrator);
        }
        Swarm s(fs::current_path());
        if (args[0] == "_mcp" && args.size() == 2) return serve_swarm(s, args[1]);
        if (args[0] == "_run" && args.size() == 2) return supervise(s, args[1]);
        return command(s, args[0], {args.begin() + 1, args.end()});
    } catch (const std::exception &e) {
        std::fflush(stdout);
        std::cerr << "cli-swarm: " << e.what() << "\n";
        return 1;
    }
}
