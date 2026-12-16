#include "ui.hpp"
#include "orchestrator.hpp"
#include "quota.hpp"
#include "text.hpp"

#include <algorithm>
#include <clocale>
#include <csignal>
#include <functional>
#include <poll.h>
#include <unistd.h>

namespace {

enum Pair { GREEN = 1, RED, CYAN, YELLOW, MAGENTA, BLUE, SELECT, CLAUDE, CODEX };
enum Panel { MAIN, STATUS, TASKS, FILES, CHAT };
enum Tab { LOG, DIFF, REPORT, BRIEF, TABS };
const char *const TAB_NAMES[] = {"Log", "Diff", "Report", "Brief"};
const int KEY_PASTE_ON = KEY_MAX - 1, KEY_PASTE_OFF = KEY_MAX - 2;
const size_t DIFF_LIMIT = 20000; // lines shown; the real diff is never cut

attr_t color(int pair) { return COLOR_PAIR(pair); }
attr_t agent_color(const std::string &a) { return color(a == "claude" ? CLAUDE : a == "local" ? MAGENTA : CODEX); }

struct Look { const char *icon; attr_t attr; };
Look state_look(const std::string &s) {
    if (s == "queued") return {"◌", color(YELLOW)};
    if (s == "running") return {"●", color(CYAN)};
    if (s == "done") return {"✓", color(GREEN) | A_BOLD};
    if (s == "failed") return {"✗", color(RED)};
    if (s == "stopped") return {"■", color(YELLOW)};
    if (s == "conflict") return {"!", color(MAGENTA) | A_BOLD};
    if (s == "accepted") return {"✓", A_DIM};
    return {"–", A_DIM};
}

struct Rect {
    int y = 0, x = 0, h = 0, w = 0;
    bool has(int py, int px) const { return py >= y && py < y + h && px >= x && px < x + w; }
    int rows() const { return std::max(0, h - 2); }
    int cols() const { return std::max(0, w - 2); }
};

struct FileDiff { std::string path; char status = 'M'; int add = 0, del = 0; size_t from = 0, to = 0; };

// Scroll position that sticks to the end until you scroll away from it.
struct Scroll {
    int top = 0;
    bool follow = false;
    void clamp(int total, int rows) {
        int max = std::max(0, total - rows);
        if (follow || top > max) top = max;
        top = std::max(0, top);
    }
    void by(int n, int total, int rows, bool sticky) {
        clamp(total, rows);
        follow = false;
        top += n;
        clamp(total, rows);
        if (sticky && top >= std::max(0, total - rows)) follow = true;
    }
};

struct Modal {
    enum Kind { None, Confirm, Input, Menu, Text } kind = None;
    std::string title, text;
    Editor editor;
    std::vector<std::pair<char, std::string>> choices;
    std::function<void(char)> choose;                // Confirm ('y') and Menu
    std::function<void(const std::string &)> submit; // Input
    int scroll = 0;
};

class Ui {
public:
    explicit Ui(Swarm &s, const std::string &name) : swarm(s), lead(s, name) { chat_scroll.follow = true; }
    int loop();

private:
    Swarm &swarm;
    Orchestrator lead;
    std::vector<Task> tasks;
    std::string branch;
    Json claude_limits, codex_limits;
    double quota_at = 0;

    Panel focus = CHAT, side = TASKS; // side: which left panel drives the main view
    bool typing = true, zoom = false, pasting = false, quit = false;
    int task_sel = 0, file_sel = 0;
    Tab tab = LOG;
    Editor input;
    Modal modal;
    std::string toast;
    bool toast_bad = false;
    double toast_until = 0;
    Rect rects[5];

    std::vector<std::string> diff_lines;
    std::vector<FileDiff> files;
    std::string diff_key;
    double diff_at = 0;

    std::vector<Row> body; // main view content, rebuilt when body_key changes
    std::string body_key;
    Scroll body_scroll;
    int body_skip = 0;
    std::vector<Row> chat_rows;
    std::string chat_key;
    Scroll chat_scroll;

    // data
    void refresh_data();
    void notify_orchestrator();
    void load_diff();
    const Task *current() const { return task_sel < int(tasks.size()) ? &tasks[size_t(task_sel)] : nullptr; }
    int busy_workers() const { return int(std::count_if(tasks.begin(), tasks.end(), [](auto &t) { return t.active(); })); }

    // drawing
    void layout();
    void draw();
    void box(Panel p, const Row &title, const std::string &foot);
    void frame(const Rect &r, const Row &title, const std::string &foot, attr_t a);
    void draw_status();
    void draw_tasks();
    void draw_files();
    void draw_main();
    void draw_chat();
    void draw_modal();
    void draw_bar();
    void build_body(int width);
    void build_log(const Task &t, int width);
    void build_diff(size_t from, size_t to);
    void build_overview(int width);
    void build_chat(int width);
    Row panel_title(int number, const std::string &name) const;

    // input
    void read_keys();
    void key(int kind, wint_t ch);
    void key_modal(int kind, wint_t ch);
    void key_typing(int kind, wint_t ch);
    void mouse();
    void set_focus(Panel p);
    void move(int n);
    void scroll_main(int n);
    void scroll_chat(int n);
    void select_task(int i);
    void act(const std::function<void()> &f);
    void say(const std::string &text, bool bad = false) { toast = one_line(text, 400); toast_bad = bad; toast_until = now() + (bad ? 10 : 4); }
    void confirm(const std::string &title, const std::string &text, std::function<void()> yes);
    void prompt(const std::string &title, const std::string &text, std::function<void(const std::string &)> submit);
    void do_accept();
    void do_reject();
    void do_stop();
    void do_message();
    void do_new();
    void do_quit();
    void do_help();
};

// --- data ------------------------------------------------------------------

void Ui::refresh_data() {
    std::string sel = current() ? current()->id : "";
    bool at_end = tasks.empty() || task_sel == int(tasks.size()) - 1;
    size_t before = tasks.size();
    try { tasks = swarm.tasks(); } catch (const std::exception &e) { say(e.what(), true); }
    // Follow new tasks only if the newest one was selected.
    if (tasks.size() > before && at_end) select_task(int(tasks.size()) - 1);
    else for (size_t i = 0; i < tasks.size(); i++) if (tasks[i].id == sel) task_sel = int(i);
    branch = trim(read_file(swarm.root / ".git" / "HEAD"));
    branch = branch.starts_with("ref: refs/heads/") ? branch.substr(16) : swarm.branch();
    try { std::string q = read_file(swarm.dir / "quota.json"); if (!q.empty()) claude_limits = Json::parse(q); }
    catch (const std::exception &) {}
    if (now() >= quota_at) {
        codex_limits = codex_quota();
        quota_at = now() + 10;
    }
    load_diff();
    notify_orchestrator();
}

// Wake the orchestrator for tasks it owns that ended, all in one message.
void Ui::notify_orchestrator() {
    if (lead.busy() || !lead.queued().empty()) return;
    std::string text;
    std::vector<std::string> ids;
    for (auto &t : tasks) {
        if (t.active() || t.closed() || t.notified || t.by != lead.name()) continue;
        try { text += (text.empty() ? "" : "\n\n") + swarm.report(t); }
        catch (const std::exception &e) { text += t.id + " " + t.state + " (no report: " + e.what() + ")"; }
        swarm.update(t.id, [](Task &u) { u.notified = true; });
        t.notified = true;
        ids.push_back(t.id + " " + t.state);
    }
    if (ids.empty()) return;
    lead.info(join(ids, ", ") + " → " + lead.name());
    lead.tell(text);
}

void Ui::load_diff() {
    const Task *t = current();
    if (!t) { diff_lines.clear(); files.clear(); diff_key.clear(); return; }
    std::string key = t->id + t->state + t->base + std::to_string(t->touched) + std::to_string(t->ended);
    bool same_task = diff_key.starts_with(t->id + t->state.substr(0, 1));
    if (key == diff_key || (same_task && t->active() && now() - diff_at < 2)) return; // live diffs: every 2 s
    diff_key = key;
    diff_at = now();
    diff_lines.clear();
    std::string selected = file_sel < int(files.size()) ? files[size_t(file_sel)].path : "";
    files.clear();
    if (t->state != "rejected") {
        try { diff_lines = lines_of(swarm.diff(*t)); }
        catch (const std::exception &) { if (!t->active()) diff_lines = {"(the changes can't be read)"}; } // mid-write: retry soon
    }
    for (size_t i = 0; i < diff_lines.size(); i++) {
        std::string &l = diff_lines[i];
        l = clean(l);
        if (l.starts_with("diff --git ")) {
            if (!files.empty()) files.back().to = i;
            size_t b = l.rfind(" b/");
            files.push_back({b == l.npos ? l.substr(11) : l.substr(b + 3), 'M', 0, 0, i, diff_lines.size()});
        } else if (files.empty()) continue;
        else if (l.starts_with("new file")) files.back().status = 'A';
        else if (l.starts_with("deleted file")) files.back().status = 'D';
        else if (l.starts_with("rename to")) files.back().status = 'R';
        else if (l.starts_with("+") && !l.starts_with("+++ ")) files.back().add++;
        else if (l.starts_with("-") && !l.starts_with("--- ")) files.back().del++;
    }
    file_sel = 0;
    for (size_t i = 0; i < files.size(); i++) if (files[i].path == selected) file_sel = int(i);
}

// --- drawing ---------------------------------------------------------------

void Ui::layout() {
    int H = LINES - 1, W = COLS;
    for (auto &r : rects) r = {};
    if (zoom || W < 80) { // one panel at a time, or the lists stacked when narrow
        if (zoom || focus == MAIN || focus == CHAT) { rects[focus] = {0, 0, H, W}; return; }
    }
    int lw = W < 80 ? W : std::clamp(W / 3, 34, 56);
    int sh = std::min(7, H / 3), rest = H - sh, th = std::max(3, rest * 3 / 5);
    rects[STATUS] = {0, 0, sh, lw};
    rects[TASKS] = {sh, 0, th, lw};
    rects[FILES] = {sh + th, 0, rest - th, lw};
    if (W < 80) return;
    int mh = H / 2;
    rects[MAIN] = {0, lw, mh, W - lw};
    rects[CHAT] = {mh, lw, H - mh, W - lw};
}

void Ui::frame(const Rect &r, const Row &title, const std::string &foot, attr_t a) {
    auto edge = [&](int y, const wchar_t *left, const wchar_t *right) {
        cchar_t c;
        auto set = [&](int x, const wchar_t *s) { setcchar(&c, s, a & ~A_COLOR, short(PAIR_NUMBER(a)), nullptr); mvadd_wch(y, x, &c); };
        for (int x = r.x + 1; x < r.x + r.w - 1; x++) set(x, L"─");
        set(r.x, left);
        set(r.x + r.w - 1, right);
    };
    attron(a);
    for (int y = r.y + 1; y < r.y + r.h - 1; y++) { mvaddstr(y, r.x, "│"); mvaddstr(y, r.x + r.w - 1, "│"); }
    attroff(a);
    edge(r.y, L"╭", L"╮");
    edge(r.y + r.h - 1, L"╰", L"╯");
    draw_row(r.y, r.x + 2, r.w - 4, title);
    Row f = row(foot, a);
    int fw = row_width(f);
    if (fw && fw < r.w - 4) draw_row(r.y + r.h - 1, r.x + r.w - 2 - fw, fw, f);
}

Row Ui::panel_title(int number, const std::string &name) const {
    return row("[" + std::to_string(number) + "]─" + name, focus == number ? color(GREEN) | A_BOLD : A_NORMAL);
}

void Ui::box(Panel p, const Row &title, const std::string &foot) {
    frame(rects[p], title, foot, focus == p ? color(GREEN) | A_BOLD : A_NORMAL);
}

void Ui::draw_status() {
    const Rect &r = rects[STATUS];
    if (r.h < 3) return;
    box(STATUS, panel_title(STATUS, "Status · quota left"), "");
    std::vector<Row> rows;
    Row top = row(swarm.root.filename().string(), A_BOLD);
    put(top, " → ", A_DIM);
    put(top, branch.empty() ? "(detached)" : branch, color(GREEN));
    rows.push_back(top);
    Row a = row(lead.name() + std::string(7 - lead.name().size(), ' '), color(BLUE) | A_BOLD);
    if (lead.busy()) put(a, "● orchestrating", color(CYAN)); else put(a, "○ orchestrator", A_DIM);
    rows.push_back(a);
    for (const std::string name : {"claude", "codex", "local"}) {
        Row w = row(name + std::string(7 - name.size(), ' '), agent_color(name) | A_BOLD);
        std::string run;
        int queued = 0;
        for (auto &t : tasks) if (t.agent == name) { if (t.state == "running") run += " " + t.id; queued += t.state == "queued"; }
        if (run.empty() && !queued) put(w, "○ idle", A_DIM);
        else put(w, run.empty() ? "◌" : "●" + run, color(run.empty() ? YELLOW : CYAN));
        if (queued) put(w, " +" + std::to_string(queued) + " queued", A_DIM);
        const Json &quota = name == "claude" ? claude_limits : codex_limits;
        if (name != "local" && !quota.is_null()) {
            for (auto [k, label] : {std::pair{"five_hour", " 5h "}, std::pair{"seven_day", " week "}}) {
                if (quota[k]["utilization"].type() != Json::Num) continue;
                double u = quota[k]["utilization"].num();
                double reset = quota[k]["resets_at"].num();
                if (u < 0 || u > 1 || (reset > 0 && reset <= now())) continue;
                put(w, label, A_DIM);
                put(w, std::to_string(int((1 - u) * 100 + 0.5)) + "%", u > 0.9 ? color(RED) : u > 0.7 ? color(YELLOW) : A_DIM);
            }
        }
        rows.push_back(w);
    }
    for (int i = 0; i < r.rows() && i < int(rows.size()); i++) draw_row(r.y + 1 + i, r.x + 1, r.cols(), rows[size_t(i)]);
}

int list_top(int sel, int total, int rows) { // keep the selection roughly centred
    return std::clamp(sel - rows / 2, 0, std::max(0, total - rows));
}

void Ui::draw_tasks() {
    const Rect &r = rects[TASKS];
    if (r.h < 3) return;
    int n = int(tasks.size());
    box(TASKS, panel_title(TASKS, "Tasks"), n ? std::to_string(task_sel + 1) + " of " + std::to_string(n) : "");
    if (!n) { draw_row(r.y + 1, r.x + 1, r.cols(), row("No tasks yet", A_DIM)); return; }
    int top = list_top(task_sel, n, r.rows());
    for (int i = 0; i < r.rows() && top + i < n; i++) {
        const Task &t = tasks[size_t(top + i)];
        Look look = state_look(t.state);
        double start = t.started ? t.started : t.created;
        std::string time = t.closed() ? t.state : elapsed((t.ended ? t.ended : now()) - start);
        Row l = row(look.icon, look.attr);
        put(l, " " + t.id + std::string(t.id.size() < 4 ? 4 - t.id.size() : 1, ' '), A_DIM);
        put(l, t.agent + (t.agent.size() < 6 ? "  " : " "), t.closed() ? A_DIM : agent_color(t.agent));
        int room = r.cols() - row_width(l) - int(time.size()) - 1;
        Row title = row(t.title, t.closed() ? A_DIM : A_NORMAL);
        bool cut = row_width(title) > room;
        while (!title.empty() && row_width(title) > room - cut) title.pop_back();
        if (cut) put(title, "…", A_DIM);
        title.resize(title.size() + size_t(std::max(0, room - row_width(title))), {L' ', A_NORMAL});
        l.insert(l.end(), title.begin(), title.end());
        put(l, " " + time, A_DIM);
        bool sel = top + i == task_sel;
        draw_row(r.y + 1 + i, r.x + 1, r.cols(), l, 0, !sel ? A_NORMAL : focus == TASKS ? color(SELECT) | A_BOLD : A_BOLD);
    }
}

void Ui::draw_files() {
    const Rect &r = rects[FILES];
    if (r.h < 3) return;
    int n = int(files.size());
    const Task *t = current();
    box(FILES, panel_title(FILES, t ? "Files of " + t->id : "Files"), n ? std::to_string(file_sel + 1) + " of " + std::to_string(n) : "");
    if (!n) { draw_row(r.y + 1, r.x + 1, r.cols(), row(!t ? "" : t->state == "rejected" ? "Changes discarded" : "No changes", A_DIM)); return; }
    int top = list_top(file_sel, n, r.rows());
    for (int i = 0; i < r.rows() && top + i < n; i++) {
        const FileDiff &f = files[size_t(top + i)];
        Row l = row(std::string(1, f.status) + " ", color(f.status == 'A' ? GREEN : f.status == 'D' ? RED : YELLOW));
        put(l, f.path);
        put(l, " +" + std::to_string(f.add), color(GREEN));
        put(l, " -" + std::to_string(f.del), color(RED));
        bool sel = top + i == file_sel;
        draw_row(r.y + 1 + i, r.x + 1, r.cols(), l, 0, !sel ? A_NORMAL : focus == FILES ? color(SELECT) | A_BOLD : A_BOLD);
    }
}

void Ui::build_log(const Task &t, int width) {
    for (auto &line : lines_of(read_file(swarm.task_dir(t.id) / "log.jsonl"))) {
        Json j;
        try { j = Json::parse(line); } catch (const std::exception &) { continue; }
        std::string k = j["k"].str(), x = j["x"].str();
        Row head = row(hhmmss(j["t"].num()) + " ", A_DIM);
        if (k == "say" || k == "in") {
            put(head, k == "in" ? (body.empty() ? "brief" : "message") : t.agent, (k == "in" ? color(BLUE) : agent_color(t.agent)) | A_BOLD);
            body.push_back(head);
            markdown(body, x, width, A_NORMAL, color(CYAN));
        } else {
            put(head, (k == "do" ? "$ " : k == "bad" ? "✗ " : "■ ") + x, k == "do" ? A_DIM : k == "bad" ? color(RED) : state_look(x).attr);
            wrap(body, head, width, 11);
        }
    }
}

void Ui::build_diff(size_t from, size_t to) {
    size_t end = std::min(to, from + DIFF_LIMIT);
    for (size_t i = from; i < end; i++) {
        const std::string &l = diff_lines[i];
        attr_t a = l.starts_with("diff --git") || l.starts_with("+++ ") || l.starts_with("--- ") || l.starts_with("index ") ? A_BOLD
                 : l.starts_with("@@") ? color(CYAN) : l.starts_with("+") ? color(GREEN) : l.starts_with("-") ? color(RED) : A_NORMAL;
        body.push_back(row(l, a));
    }
    if (end < to) body.push_back(row("… " + std::to_string(to - end) + " more lines (cli-swarm diff shows all)", color(YELLOW)));
}

void Ui::build_overview(int width) {
    markdown(body,
        "# cli-swarm\n"
        "Tell **" + lead.name() + "** what you want in the chat. It splits the work, briefs workers, reviews what comes back and reports to you.\n\n"
        "- Each task runs in its own git worktree, starting from your files as they are now.\n"
        "- Accepted work lands in your project uncommitted.\n"
        "- You can take over any task: read its log and diff, message the worker, stop it, accept it or reject it.\n"
        "- Workers keep running if you quit, and are here when you come back.\n\n"
        "Press `?` for keys.\n\n", width, A_NORMAL, color(CYAN));
    wrap(body, row("project  " + swarm.root.string(), A_DIM), width, 9);
    wrap(body, row("state    " + swarm.dir.string(), A_DIM), width, 9);
}

void Ui::build_body(int width) {
    const Task *t = current();
    std::string view, stamp;
    if (side == STATUS || !t) view = "overview";
    else if (side == FILES) {
        view = t->id + " file " + (file_sel < int(files.size()) ? files[size_t(file_sel)].path : "");
        stamp = diff_key;
    } else {
        view = t->id + " " + TAB_NAMES[tab];
        std::error_code ec;
        stamp = tab == LOG ? std::to_string(fs::file_size(swarm.task_dir(t->id) / "log.jsonl", ec)) : tab == DIFF ? diff_key : t->state + t->last;
    }
    std::string key = view + "\n" + stamp + "\n" + std::to_string(width);
    if (key == body_key) return;
    if (!body_key.starts_with(view + "\n")) { // a different view starts at its natural end
        body_scroll = {};
        body_scroll.follow = side == TASKS && t && tab == LOG;
        body_skip = 0;
    }
    body_key = key;
    body.clear();
    if (view == "overview") build_overview(width);
    else if (side == FILES) {
        if (file_sel < int(files.size())) build_diff(files[size_t(file_sel)].from, files[size_t(file_sel)].to);
    } else if (tab == LOG) build_log(*t, width);
    else if (tab == DIFF) build_diff(0, diff_lines.size());
    else if (tab == BRIEF) markdown(body, clean(read_file(swarm.task_dir(t->id) / "brief.md")), width, A_NORMAL, color(CYAN));
    else if (t->active()) body.push_back(row("Still " + t->state + ". The report appears when it finishes.", A_DIM));
    else markdown(body, clean(t->result), width, A_NORMAL, color(CYAN));
    if (body.empty()) body.push_back(row(side == FILES || tab == DIFF ? "No changes" : "Nothing here yet", A_DIM));
}

void Ui::draw_main() {
    const Rect &r = rects[MAIN];
    if (r.h < 3) return;
    build_body(r.cols());
    const Task *t = current();
    Row title = panel_title(MAIN, "");
    attr_t on = focus == MAIN ? color(GREEN) | A_BOLD : A_BOLD;
    if (side == STATUS || !t) put(title, "Overview", on);
    else if (side == FILES) put(title, file_sel < int(files.size()) ? files[size_t(file_sel)].path : "Diff", on);
    else {
        put(title, t->id + " ", on);
        for (int i = 0; i < TABS; i++) {
            if (i) put(title, " - ", A_DIM);
            put(title, TAB_NAMES[i], i == tab ? on | A_UNDERLINE : A_DIM);
        }
    }
    int total = int(body.size());
    body_scroll.clamp(total, r.rows());
    box(MAIN, title, total > r.rows() ? std::to_string(std::min(total, body_scroll.top + r.rows())) + " of " + std::to_string(total) : "");
    for (int i = 0; i < r.rows() && body_scroll.top + i < total; i++)
        draw_row(r.y + 1 + i, r.x + 1, r.cols(), body[size_t(body_scroll.top + i)], body_skip);
}

void Ui::build_chat(int width) {
    std::string key = std::to_string(lead.version()) + " " + std::to_string(width);
    if (key == chat_key) return;
    chat_key = key;
    chat_rows.clear();
    ChatItem::Kind last = ChatItem::Info;
    for (auto &c : lead.chat()) {
        bool talk = c.kind == ChatItem::You || c.kind == ChatItem::Assistant;
        if (!chat_rows.empty() && (talk || last == ChatItem::You || last == ChatItem::Assistant)) chat_rows.emplace_back();
        last = c.kind;
        if (c.kind == ChatItem::You) {
            auto ls = lines_of(c.text);
            for (size_t i = 0; i < ls.size(); i++) {
                Row l = row(i ? "  " : "› ", color(GREEN) | A_BOLD);
                wrap(chat_rows, put(l, ls[i], A_BOLD), width, 2);
            }
        } else if (c.kind == ChatItem::Assistant) markdown(chat_rows, c.text, width, A_NORMAL, color(CYAN));
        else if (c.kind == ChatItem::Tool) {
            Row l = row(one_line(c.text, size_t(std::max(8, width - 4))), c.failed ? color(RED) : A_DIM);
            l.insert(l.begin(), {{L' ', A_NORMAL}, {L' ', A_NORMAL}});
            chat_rows.push_back(l);
        } else {
            Row l = row(c.kind == ChatItem::Bad ? "✗ " : "• ", color(c.kind == ChatItem::Bad ? RED : YELLOW));
            for (auto &s : lines_of(c.text)) { wrap(chat_rows, put(l, s, color(c.kind == ChatItem::Bad ? RED : YELLOW)), width, 2); l = row("  "); }
        }
    }
    for (auto &m : lead.queued()) {
        if (!m.mine) continue;
        chat_rows.emplace_back();
        Row l = row("› " + one_line(m.text, 400), A_DIM);
        wrap(chat_rows, put(l, "  (queued)", color(YELLOW)), width, 2);
    }
    if (chat_rows.empty())
        markdown(chat_rows, "Tell " + lead.name() + " what you want built. Esc then o changes orchestrator.", width, A_DIM, A_DIM);
}

void Ui::draw_chat() {
    const Rect &r = rects[CHAT];
    if (r.h < 5) return;
    int w = r.cols(), cy, cx;
    std::vector<Row> ed = input.layout(w - 2, cy, cx);
    int eh = std::clamp(int(ed.size()), 1, std::max(1, std::min(8, r.rows() / 2)));
    int etop = std::clamp(cy - eh + 1, 0, int(ed.size()) - eh);
    int view = r.rows() - eh - 1;
    build_chat(w);
    int total = int(chat_rows.size());
    chat_scroll.clamp(total, view);

    Row title = panel_title(CHAT, lead.name());
    if (lead.busy()) {
        static const char *const spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
        put(title, std::string(" ") + spin[(long long)(now() * 8) % 10] + " working", color(CYAN));
    }
    box(CHAT, title, total > view ? std::to_string(std::min(total, chat_scroll.top + view)) + " of " + std::to_string(total) : "");
    for (int i = 0; i < view && chat_scroll.top + i < total; i++)
        draw_row(r.y + 1 + i, r.x + 1, w, chat_rows[size_t(chat_scroll.top + i)]);

    int y = r.y + 1 + view;
    Row rule(size_t(w), {L'─', A_DIM});
    draw_row(y++, r.x + 1, w, rule);
    bool live = typing && focus == CHAT;
    draw_row(y, r.x + 1, 2, row("›", live ? color(GREEN) | A_BOLD : A_DIM));
    if (input.text.empty()) draw_row(y, r.x + 3, w - 2, row((live ? "Message " : "Press i to write to ") + lead.name(), A_DIM));
    for (int i = 0; i < eh; i++) draw_row(y + i, r.x + 3, w - 2, ed[size_t(etop + i)]);
    if (live && modal.kind == Modal::None) { curs_set(1); ::move(y + cy - etop, r.x + 3 + cx); }
}

void Ui::draw_bar() {
    std::string keys;
    if (typing && focus == CHAT) keys = "Enter: send | Ctrl+J: new line | Esc: leave chat | Tab: panels";
    else if (focus == CHAT) keys = "i: write | o: orchestrator | x: interrupt | R: new conversation | +: zoom | ?: keys | q: quit";
    else if (const Task *t = current(); !t || focus == STATUS) keys = "i: chat | o: orchestrator | n: new task | Tab: next panel | ?: keys | q: quit";
    else {
        if (t->state == "done") keys += "a: accept | ";
        if (!t->closed()) keys += t->active() ? "s: stop | " : "m: message | d: reject | ";
        if (side == TASKS) keys += "[ ]: tabs | ";
        keys += "i: chat | n: new | +: zoom | ?: keys | q: quit";
    }
    bool showing = now() < toast_until;
    draw_row(LINES - 1, 0, COLS, row(showing ? toast : keys, !showing ? color(BLUE) : color(toast_bad ? RED : GREEN) | A_BOLD));
}

void Ui::draw_modal() {
    if (modal.kind == Modal::None) return;
    int w = std::min(COLS - 2, 76), inner = w - 4;
    std::vector<Row> rows;
    if (!modal.text.empty()) markdown(rows, modal.text, inner, A_NORMAL, color(CYAN));
    for (auto &[k, label] : modal.choices) put(put(rows.emplace_back(), std::string(1, k) + "  ", color(CYAN) | A_BOLD), label);
    int cy = 0, cx = 0;
    std::vector<Row> ed;
    if (modal.kind == Modal::Input) ed = modal.editor.layout(inner, cy, cx);
    int eh = modal.kind == Modal::Input ? std::clamp(int(ed.size()), 3, std::max(3, LINES / 2)) : 0;
    int gap = eh && !rows.empty() ? 1 : 0;
    int th = std::min(int(rows.size()), std::max(1, LINES - 4 - eh - gap));
    if (rows.empty()) th = 0;
    modal.scroll = std::clamp(modal.scroll, 0, int(rows.size()) - th);
    Rect r{0, (COLS - w) / 2, th + gap + eh + 2, w};
    r.y = std::max(0, (LINES - r.h) / 2);
    for (int y = r.y; y < r.y + r.h && y < LINES; y++) mvhline(y, r.x, ' ', w);
    const char *foot = modal.kind == Modal::Confirm ? "y: yes | n: no" : modal.kind == Modal::Input ? "Enter: ok | Ctrl+J: new line | Esc: cancel" : "Esc: close";
    frame(r, row(modal.title, color(GREEN) | A_BOLD), foot, color(GREEN));
    for (int i = 0; i < th; i++) draw_row(r.y + 1 + i, r.x + 2, inner, rows[size_t(modal.scroll + i)]);
    if (eh) {
        int y = r.y + 1 + th + gap, etop = std::clamp(cy - eh + 1, 0, std::max(0, int(ed.size()) - eh));
        for (int i = 0; i < eh && etop + i < int(ed.size()); i++) draw_row(y + i, r.x + 2, inner, ed[size_t(etop + i)]);
        curs_set(1);
        ::move(y + cy - etop, r.x + 2 + cx);
    }
}

void Ui::draw() {
    erase();
    curs_set(0);
    if (LINES < 14 || COLS < 40) {
        mvaddnstr(0, 0, "Terminal too small", COLS);
    } else {
        layout();
        draw_status();
        draw_tasks();
        draw_files();
        draw_main();
        draw_bar();
        int y, x;
        draw_chat();
        getyx(stdscr, y, x);
        draw_modal();
        if (modal.kind == Modal::None) ::move(y, x);
    }
    refresh();
}

// --- actions ---------------------------------------------------------------

void Ui::act(const std::function<void()> &f) {
    try { f(); } catch (const std::exception &e) { say(e.what(), true); }
    refresh_data();
}

void Ui::confirm(const std::string &title, const std::string &text, std::function<void()> yes) {
    modal = {};
    modal.kind = Modal::Confirm;
    modal.title = title;
    modal.text = text;
    modal.choose = [yes](char) { yes(); };
}

void Ui::prompt(const std::string &title, const std::string &text, std::function<void(const std::string &)> submit) {
    modal = {};
    modal.kind = Modal::Input;
    modal.title = title;
    modal.text = text;
    modal.submit = std::move(submit);
}

void Ui::do_accept() {
    const Task *t = current();
    if (!t) return;
    if (t->state != "done") { say(t->id + " is " + t->state + ", not done", true); return; }
    confirm("Accept " + t->id, "Merge **" + t->title + "** into your project? The changes stay uncommitted.", [this, id = t->id] {
        act([&] {
            try { swarm.accept(id); }
            catch (const std::exception &) { lead.note("The user tried to accept " + id + "; it is now: " + swarm.get(id).state + "."); throw; }
            lead.note("The user accepted " + id + ".");
            say(id + " accepted; the changes are in your project, uncommitted");
        });
    });
}

void Ui::do_reject() {
    const Task *t = current();
    if (!t || t->closed()) return;
    if (t->active()) { say("Stop " + t->id + " first (s)", true); return; }
    confirm("Reject " + t->id, "Throw away the changes from **" + t->title + "**? This can't be undone.", [this, id = t->id] {
        act([&] { swarm.reject(id); lead.note("The user rejected " + id + "."); say(id + " rejected"); });
    });
}

void Ui::do_stop() {
    const Task *t = current();
    if (!t || !t->active()) return;
    confirm("Stop " + t->id, "Interrupt **" + t->title + "**? You can resume it later with a message.", [this, id = t->id] {
        act([&] {
            swarm.stop(id);
            swarm.update(id, [](Task &u) { u.notified = true; }); // your decision: tell the orchestrator, don't wake it
            lead.note("The user stopped " + id + ". Leave it stopped unless they ask.");
            say(id + " stopped");
        });
    });
}

void Ui::do_message() {
    const Task *t = current();
    if (!t || t->closed()) return;
    if (t->active()) { say(t->id + " is busy; stop it first (s) or wait for it to finish", true); return; }
    prompt("Message " + t->agent + " about " + t->id, "", [this, id = t->id, by = t->by](const std::string &text) {
        act([&] { swarm.send(id, text, by); lead.note("The user sent " + id + " this message: " + text); say("Message sent to " + id); });
    });
}

void Ui::do_new() {
    modal = {};
    modal.kind = Modal::Menu;
    modal.title = "New task";
    modal.text = "Brief a worker yourself, without the orchestrator.\n\n";
    modal.choices = {{'c', "Claude"}, {'x', "Codex"}, {'l', "Local (llama.cpp)"}};
    modal.choose = [this](char c) {
        std::string agent = c == 'c' ? "claude" : c == 'l' ? "local" : "codex";
        prompt("New task for " + agent, "The worker sees the project files and this brief, nothing else.", [this, agent](const std::string &text) {
            act([&] { std::string id = swarm.delegate(agent, "", text, "", "", "you"); say(id + " started"); set_focus(TASKS); tab = LOG; });
            select_task(int(tasks.size()) - 1);
        });
    };
}

void Ui::do_quit() {
    int n = busy_workers();
    if (!n && !lead.busy()) { quit = true; return; }
    std::string text;
    if (lead.busy()) text += lead.name() + " is in the middle of a turn, which will be cut off. ";
    if (n) text += std::to_string(n) + (n == 1 ? " worker is" : " workers are") + " active and will keep running. Their orchestrator receives results when selected.";
    confirm("Quit", text, [this] { quit = true; });
}

void Ui::do_help() {
    modal = {};
    modal.kind = Modal::Text;
    modal.title = "Keys";
    modal.text =
        "# Everywhere\n"
        "`i`  write to the orchestrator\n`o`  select orchestrator\n`n`  brief a worker yourself\n`1` `2` `3` `4` `0`  go to a panel\n`Tab` `h` `l`  next or previous panel\n"
        "`+`  zoom the panel\n`PgUp` `PgDn` `J` `K`  scroll the main view\n`q`  quit\n\n"
        "# Tasks and files\n"
        "`j` `k`  move\n`Enter`  go to the main view\n`[` `]`  log, diff, report, brief\n`H` `L`  scroll sideways\n"
        "`a`  accept into your project\n`d`  reject and discard\n`m`  message the worker\n`s`  stop the worker\n\n"
        "# Chat\n"
        "`Enter`  send\n`Ctrl+J`  new line\n`PgUp` `PgDn`  scroll\n`Esc`  stop writing\n`x`  interrupt the orchestrator\n`R`  start a new conversation\n\n"
        "# Mouse\n"
        "Click to focus or select, wheel to scroll. Hold Shift to select text.";
}

// --- input -----------------------------------------------------------------

void Ui::set_focus(Panel p) {
    focus = p;
    if (p != MAIN && p != CHAT) side = p;
    if (p != CHAT) typing = false;
}

void Ui::select_task(int i) {
    int n = std::clamp(i, 0, std::max(0, int(tasks.size()) - 1));
    if (n != task_sel) file_sel = 0;
    task_sel = n;
    load_diff();
}

void Ui::scroll_main(int n) { body_scroll.by(n, int(body.size()), rects[MAIN].rows(), side == TASKS && tab == LOG); }
void Ui::scroll_chat(int n) {
    int cy, cx, w = rects[CHAT].cols();
    int eh = std::clamp(int(input.layout(std::max(4, w - 2), cy, cx).size()), 1, std::max(1, std::min(8, rects[CHAT].rows() / 2)));
    chat_scroll.by(n, int(chat_rows.size()), rects[CHAT].rows() - eh - 1, true);
}

void Ui::move(int n) {
    if (focus == TASKS) select_task(task_sel + n);
    else if (focus == FILES) file_sel = std::clamp(file_sel + n, 0, std::max(0, int(files.size()) - 1));
    else if (focus == MAIN) scroll_main(n);
    else if (focus == CHAT) scroll_chat(n);
}

void Ui::mouse() {
    MEVENT m;
    if (getmouse(&m) != OK || modal.kind != Modal::None) return;
    int wheel = m.bstate & BUTTON4_PRESSED ? -1 : m.bstate & BUTTON5_PRESSED ? 1 : 0;
    for (Panel p : {MAIN, STATUS, TASKS, FILES, CHAT}) {
        const Rect &r = rects[p];
        if (!r.has(m.y, m.x)) continue;
        if (wheel) {
            if (p == MAIN) scroll_main(wheel * 3);
            else if (p == CHAT) scroll_chat(wheel * 3);
            else if (p == TASKS) select_task(task_sel + wheel);
            else if (p == FILES) file_sel = std::clamp(file_sel + wheel, 0, std::max(0, int(files.size()) - 1));
        } else if (m.bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED)) {
            int line = m.y - r.y - 1;
            set_focus(p);
            if (p == TASKS && line >= 0 && line < r.rows()) {
                int i = list_top(task_sel, int(tasks.size()), r.rows()) + line;
                if (i < int(tasks.size())) select_task(i);
            } else if (p == FILES && line >= 0 && line < r.rows()) {
                int i = list_top(file_sel, int(files.size()), r.rows()) + line;
                if (i < int(files.size())) file_sel = i;
            } else if (p == CHAT) typing = true;
        }
        return;
    }
}

void Ui::key_modal(int kind, wint_t ch) {
    bool plain = kind == OK;
    if (plain && (ch == 27 || ch == 3)) { modal = {}; return; }
    // Callbacks may open another modal, so move this one out of the way first.
    if (modal.kind == Modal::Confirm) {
        if (plain && (ch == 'y' || ch == '\r')) { Modal m = std::exchange(modal, {}); m.choose('y'); }
        else if (plain && (ch == 'n' || ch == 'q')) modal = {};
    } else if (modal.kind == Modal::Menu) {
        for (auto &[k, label] : modal.choices)
            if (plain && ch == wint_t(k)) { Modal m = std::exchange(modal, {}); m.choose(k); return; }
    } else if (modal.kind == Modal::Input) {
        if (plain && ch == '\r') {
            std::string text = trim(modal.editor.str());
            if (text.empty()) return;
            Modal m = std::exchange(modal, {});
            m.submit(text);
        } else modal.editor.key(kind, ch);
    } else if (modal.kind == Modal::Text) {
        if ((plain && ch == 'j') || (!plain && ch == KEY_DOWN)) modal.scroll++;
        else if ((plain && ch == 'k') || (!plain && ch == KEY_UP)) modal.scroll--;
        else if (!plain && ch == KEY_NPAGE) modal.scroll += 10;
        else if (!plain && ch == KEY_PPAGE) modal.scroll -= 10;
        else if (plain) modal = {};
    }
}

void Ui::key_typing(int kind, wint_t ch) {
    if (kind == KEY_CODE_YES) {
        if (ch == KEY_PPAGE) scroll_chat(-std::max(1, rects[CHAT].rows() / 2));
        else if (ch == KEY_NPAGE) scroll_chat(std::max(1, rects[CHAT].rows() / 2));
        else if (ch == KEY_UP) scroll_chat(-1);
        else if (ch == KEY_DOWN) scroll_chat(1);
        else if (ch == KEY_BTAB) set_focus(FILES);
        else input.key(kind, ch);
        return;
    }
    switch (ch) {
    case 27: typing = false; return;
    case '\t': set_focus(TASKS); return;
    case 3: if (input.text.empty()) do_quit(); else input.clear(); return;
    case '\r': {
        std::string text = trim(input.str());
        if (text.empty()) return;
        input.clear();
        chat_scroll.follow = true;
        lead.say(text);
        return;
    }
    }
    input.key(kind, ch);
}

void Ui::key(int kind, wint_t ch) {
    if (kind == KEY_CODE_YES && ch == KEY_RESIZE) { body_key.clear(); chat_key.clear(); return; }
    if (kind == KEY_CODE_YES && ch == KEY_MOUSE) { mouse(); return; }
    if (kind == KEY_CODE_YES && int(ch) == KEY_PASTE_ON) { pasting = true; return; }
    if (kind == KEY_CODE_YES && int(ch) == KEY_PASTE_OFF) { pasting = false; return; }
    if (pasting) { // pasted text is only ever text: no newline may send, no letter may act
        Editor *e = modal.kind == Modal::Input ? &modal.editor : modal.kind == Modal::None && typing ? &input : nullptr;
        if (e && kind == OK) {
            if (ch == '\r' || ch == '\n') e->insert(L'\n');
            else if (ch == '\t') for (int i = 0; i < 4; i++) e->insert(L' ');
            else if (ch >= 32 && ch != 127) e->insert(wchar_t(ch));
        }
        return;
    }
    if (modal.kind != Modal::None) { key_modal(kind, ch); return; }
    if (typing && focus == CHAT) { key_typing(kind, ch); return; }

    static const Panel order[] = {STATUS, TASKS, FILES, MAIN, CHAT};
    auto cycle = [&](int n) {
        int i = int(std::find(order, order + 5, focus) - order);
        set_focus(order[(i + n + 5) % 5]);
    };
    auto page = [&](int dir) {
        int n = dir * std::max(1, rects[focus == CHAT ? CHAT : MAIN].rows() / 2);
        if (focus == CHAT) scroll_chat(n); else scroll_main(n);
    };
    if (kind == KEY_CODE_YES) {
        switch (ch) {
        case KEY_UP: move(-1); break;
        case KEY_DOWN: move(1); break;
        case KEY_LEFT: case KEY_BTAB: cycle(-1); break;
        case KEY_RIGHT: cycle(1); break;
        case KEY_PPAGE: page(-1); break;
        case KEY_NPAGE: page(1); break;
        case KEY_HOME: move(-1000000); break;
        case KEY_END: move(1000000); break;
        }
        return;
    }
    switch (ch) {
    case 'q': case 3: do_quit(); break;
    case '?': do_help(); break;
    case '0': set_focus(MAIN); break;
    case '1': case '2': case '3': case '4': set_focus(Panel(ch - '0')); break;
    case '\t': case 'l': cycle(1); break;
    case 'h': cycle(-1); break;
    case 'j': move(1); break;
    case 'k': move(-1); break;
    case 'g': case '<': move(-1000000); break;
    case 'G': case '>': move(1000000); break;
    case 'J': scroll_main(3); break;
    case 'K': scroll_main(-3); break;
    case 'H': body_skip = std::max(0, body_skip - 8); break;
    case 'L': body_skip = std::min(body_skip + 8, 2000); break;
    case 'i': set_focus(CHAT); typing = true; break;
    case '+': case '=': case '_': zoom = !zoom; break;
    case '[': case ']': if (current()) { if (focus != MAIN || side != TASKS) set_focus(TASKS); tab = Tab((tab + (ch == ']' ? 1 : TABS - 1)) % TABS); } break;
    case '\r': if (focus == CHAT) typing = true; else if (focus != MAIN) focus = MAIN; break;
    case 27: if (zoom) zoom = false; else if (focus == MAIN) set_focus(side); break;
    case 'o':
        modal = {};
        modal.kind = Modal::Menu;
        modal.title = "Select orchestrator";
        modal.text = "Current: " + lead.name() + ". Each keeps its own chat and task notifications.\n\n";
        modal.choices = {{'a', "agy"}, {'c', "Claude"}, {'x', "Codex"}, {'l', "Local (llama.cpp)"}};
        modal.choose = [this](char c) {
            act([&] {
                lead.select(c == 'a' ? "agy" : c == 'c' ? "claude" : c == 'x' ? "codex" : "local");
                body_key.clear();
                chat_scroll.follow = true;
                set_focus(CHAT);
            });
        };
        break;
    case 'n': do_new(); break;
    case 'x': if (focus == CHAT) lead.interrupt(); break;
    case 'R':
        if (focus == CHAT) confirm("New conversation", "Forget this conversation with " + lead.name() + " and start over? Tasks are kept.", [this] { lead.forget(); });
        break;
    case 'a': if (focus != CHAT && focus != STATUS) do_accept(); break;
    case 'd': if (focus != CHAT && focus != STATUS) do_reject(); break;
    case 'm': if (focus != CHAT && focus != STATUS) do_message(); break;
    case 's': if (focus != CHAT && focus != STATUS) do_stop(); break;
    }
}

void Ui::read_keys() {
    wint_t ch;
    for (int kind; !quit && (kind = get_wch(&ch)) != ERR;) key(kind, ch);
}

volatile sig_atomic_t terminated = 0;

int Ui::loop() {
    refresh_data();
    double last = now();
    while (!quit && !terminated) {
        draw();
        pollfd p[2] = {{0, POLLIN, 0}, {lead.fd(), POLLIN, 0}};
        poll(p, 2, lead.busy() ? 125 : 400);
        if (p[0].revents & (POLLHUP | POLLERR)) break; // the terminal went away
        read_keys();
        if (p[1].revents) lead.pump();
        if (now() - last > 0.4) { refresh_data(); last = now(); }
    }
    return 0;
}

struct Terminal {
    Terminal() {
        setlocale(LC_ALL, "");
        if (!initscr()) throw Error("cannot start the terminal interface");
        raw();
        noecho();
        nonl(); // keep Enter and Ctrl+J apart
        keypad(stdscr, TRUE);
        nodelay(stdscr, TRUE);
        set_escdelay(25);
        mouseinterval(0);
        mousemask(BUTTON1_PRESSED | BUTTON1_CLICKED | BUTTON4_PRESSED | BUTTON5_PRESSED, nullptr);
        define_key("\033[200~", KEY_PASTE_ON);
        define_key("\033[201~", KEY_PASTE_OFF);
        putp("\033[?2004h");
        start_color();
        use_default_colors();
        bool many = COLORS >= 256;
        init_pair(GREEN, COLOR_GREEN, -1);
        init_pair(RED, COLOR_RED, -1);
        init_pair(CYAN, COLOR_CYAN, -1);
        init_pair(YELLOW, COLOR_YELLOW, -1);
        init_pair(MAGENTA, COLOR_MAGENTA, -1);
        init_pair(BLUE, COLOR_BLUE, -1);
        init_pair(SELECT, COLOR_WHITE, COLOR_BLUE);
        init_pair(CLAUDE, short(many ? 209 : COLOR_YELLOW), -1);
        init_pair(CODEX, short(many ? 79 : COLOR_CYAN), -1);
    }
    ~Terminal() {
        putp("\033[?2004l");
        fflush(stdout);
        endwin();
    }
};

}

int run_ui(Swarm &swarm, const std::string &orchestrator) {
    FileLock only(swarm.dir / "ui.lock", false);
    if (!only) throw Error("cli-swarm is already open for " + swarm.root.string());
    signal(SIGTERM, [](int) { terminated = 1; });
    signal(SIGHUP, [](int) { terminated = 1; });
    Ui ui(swarm, orchestrator);
    Terminal term;
    return ui.loop();
}
