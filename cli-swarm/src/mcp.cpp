// The orchestrator can manage worktrees through this stdio tool while its
// shell retains the normal Codex sandbox. Only expose swarm task operations.
#include "core.hpp"
#include <iostream>

static const char TOOLS[] = R"({
  "tools": [{
    "name": "swarm",
    "description": "Manage coding workers. delegate requires worker and message (brief), optionally title and on (base task ID). send requires id and message. status lists tasks. All other actions require id. accept merges, reject discards.",
    "inputSchema": {
      "type":"object", "required":["action"], "additionalProperties":false,
      "properties":{
        "action":{"type":"string","enum":["delegate","send","status","show","diff","accept","reject","stop"]},
        "worker":{"type":"string","enum":["claude","codex","local"]},
        "id":{"type":"string"}, "title":{"type":"string"},
        "on":{"type":"string"}, "message":{"type":"string"}
      }
    }
  }]
})";

static std::string action(Swarm &s, const std::string &owner, const Json &args) {
    std::string op = args["action"].str(), id = args["id"].str();
    if (op == "delegate")
        return s.delegate(args["worker"].str(), args["title"].str(), args["message"].str(), "", args["on"].str(), owner);
    if (op == "status") {
        std::string out;
        for (auto &t : s.tasks()) out += t.id + " " + t.agent + " " + t.state + " " + t.title + "\n";
        return out.empty() ? "No tasks yet" : out;
    }
    if (op == "send") s.send(id, args["message"].str(), owner);
    else if (op == "show") return s.report(s.get(id));
    else if (op == "diff") return s.diff(s.get(id));
    else if (op == "accept") return "Accepted " + id + "\n" + s.accept(id);
    else if (op == "reject") s.reject(id);
    else if (op == "stop") s.stop(id);
    else throw Error("unknown action");
    return op + " " + id + " succeeded";
}

int serve_swarm(Swarm &s, const std::string &owner) {
    if (owner != "codex" && owner != "local") throw Error("invalid orchestrator");
    for (std::string line; std::getline(std::cin, line);) {
        Json req;
        try { req = Json::parse(line); } catch (const std::exception &) { continue; }
        if (req["id"].is_null()) continue; // notification
        Json reply = Json::object(), result = Json::object();
        reply.set("jsonrpc", "2.0").set("id", req["id"]);
        std::string method = req["method"].str();
        if (method == "initialize") {
            result.set("protocolVersion", req["params"]["protocolVersion"].str("2025-06-18"))
                  .set("capabilities", Json::object().set("tools", Json::object()))
                  .set("serverInfo", Json::object().set("name", "cli-swarm").set("version", "1"));
        } else if (method == "tools/list") result = Json::parse(TOOLS);
        else if (method == "tools/call" && req["params"]["name"].str() == "swarm") {
            std::string text;
            try { text = action(s, owner, req["params"]["arguments"]); }
            catch (const std::exception &e) { text = e.what(); result.set("isError", true); }
            result.set("content", Json::array({Json::object().set("type", "text").set("text", narrow(widen(text)))}));
        } else if (method != "ping")
            reply.set("error", Json::object().set("code", -32601).set("message", "Unknown method"));
        if (reply["error"].is_null()) reply.set("result", result);
        std::cout << reply.dump() << std::endl;
    }
    return 0;
}
