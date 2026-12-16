// Chat with a persistent agy process or a resumable CLI session.
#pragma once
#include "worker.hpp"
#include <optional>

#include <deque>

struct ChatItem {
    enum Kind { You, Assistant, Tool, Info, Bad };
    Kind kind;
    std::string text;
    bool failed = false; // Tool only
};

class Orchestrator {
public:
    explicit Orchestrator(Swarm &s, std::string name);
    const std::string &name() const { return name_; }
    void select(std::string name);
    ~Orchestrator();
    Orchestrator(const Orchestrator &) = delete;

    void say(const std::string &text);  // from the user; queued while the orchestrator is busy
    void tell(const std::string &text); // from cli-swarm: wakes the orchestrator
    void note(const std::string &text); // from cli-swarm: rides along with the next message
    void info(const std::string &text, bool bad = false) { add(bad ? ChatItem::Bad : ChatItem::Info, text); }
    void interrupt();
    void forget(); // start a new conversation

    int fd() const { return out_; } // poll for reading; -1 when not running
    void pump();                    // handle whatever is readable

    bool busy() const { return busy_; }
    struct Message { std::string text; bool mine; }; // mine: typed by the user, not yet in chat()
    const std::deque<Message> &queued() const { return queue_; }
    const std::vector<ChatItem> &chat() const { return chat_; }
    unsigned version() const { return version_; } // changes whenever chat() does

private:
    Swarm &swarm_;
    std::string name_;
    fs::path dir_;
    std::optional<AgentStream> stream_;
    bool replied_ = false;
    std::vector<ChatItem> chat_;
    std::deque<Message> queue_;
    std::string notes_, buffer_, conversation_, inflight_;
    pid_t pid_ = 0;
    int in_ = -1, out_ = -1;
    bool busy_ = false;
    double step_ = -1; // step whose text is being appended
    unsigned version_ = 0;

    void add(ChatItem::Kind k, const std::string &text, bool failed = false);
    void save(const ChatItem &c);
    void next();
    void start();
    void shutdown(int sig);
    void ended();
    void event(const Json &e);
    void finish_text();
};
