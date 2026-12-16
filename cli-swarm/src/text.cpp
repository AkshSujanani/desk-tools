#include "text.hpp"

#include <algorithm>
#include <cwchar>
#include <cwctype>

int cell_width(wchar_t c) { int w = wcwidth(c); return w < 0 ? 1 : w; }

int row_width(const Row &r) {
    int w = 0;
    for (auto &c : r) w += cell_width(c.c);
    return w;
}

Row &put(Row &r, std::string_view s, attr_t a) {
    for (wchar_t c : widen(s)) if (c != L'\n') r.push_back({c, a});
    return r;
}

Row row(std::string_view s, attr_t a) { Row r; put(r, s, a); return r; }

void wrap(std::vector<Row> &out, const Row &r, int width, int hang) {
    width = std::max(width, 4);
    hang = std::min(hang, width / 2);
    Row line;
    int w = 0;
    size_t brk = 0, start = 0; // break opportunity; first cell after the indent
    bool fresh = false, word = false; // on a continuation line; line has more than spaces
    for (auto &c : r) {
        int cw = cell_width(c.c);
        bool space = c.c == L' ';
        while (w + cw > width) { // twice when the moved word plus the indent is still too long
            Row rest;
            if (!space && brk > start) rest.assign(line.begin() + long(brk), line.end());
            if (hang + row_width(rest) > width) rest.clear(); // too long to move: break the word here
            line.resize(line.size() - rest.size());
            while (line.size() > start && line.back().c == L' ') line.pop_back();
            out.push_back(std::move(line));
            line.assign(size_t(hang), Cell{L' ', A_NORMAL});
            start = brk = line.size();
            line.insert(line.end(), rest.begin(), rest.end());
            w = row_width(line);
            fresh = true;
            word = !rest.empty();
            if (space) break;
        }
        if (space && fresh && line.size() == start) continue; // the break itself, or more spaces after it
        line.push_back(c);
        w += cw;
        if (space && word) brk = line.size();
        word = word || !space;
    }
    if (!fresh || line.size() > start) out.push_back(std::move(line));
}

void markdown(std::vector<Row> &out, std::string_view text, int width, attr_t base, attr_t code) {
    bool fence = false;
    for (auto &l : lines_of(text)) {
        std::string t = trim(l);
        if (t.starts_with("```")) { fence = !fence; continue; }
        if (fence) { wrap(out, row("  " + l, code), width, 2); continue; }
        size_t indent = std::min(l.find_first_not_of(' '), l.size());
        attr_t a = base;
        size_t hashes = t.find_first_not_of('#');
        if (hashes != t.npos && hashes > 0 && hashes < 7 && t[hashes] == ' ') { t = t.substr(hashes + 1); a |= A_BOLD; indent = 0; }
        int hang = int(indent);
        Row r = row(std::string(indent, ' '));
        if (t.starts_with("- ") || t.starts_with("* ")) { put(r, "• ", base); t = t.substr(2); hang += 2; }
        bool bold = false, mono = false;
        for (size_t i = 0; i < t.size();) {
            if (t[i] == '`') { mono = !mono; i++; continue; }
            if (!mono && t.compare(i, 2, "**") == 0) { bold = !bold; i += 2; continue; }
            if (!mono && t[i] == '[') { // [text](url): the text is enough here
                size_t mid = t.find("](", i), end = mid == t.npos ? mid : t.find(')', mid);
                if (end != t.npos && t.find('[', i + 1) > mid) {
                    put(r, std::string_view(t).substr(i + 1, mid - i - 1), a | A_UNDERLINE);
                    i = end + 1;
                    continue;
                }
            }
            size_t n = std::max<size_t>(1, std::min(t.find_first_of("`*[", i + (t[i] == '[')), t.size()) - i);
            put(r, std::string_view(t).substr(i, n), mono ? code : a | (bold ? A_BOLD : A_NORMAL));
            i += n;
        }
        wrap(out, r, width, hang);
    }
}

void draw_row(int y, int x, int width, const Row &r, int skip, attr_t extra) {
    int col = -skip;
    for (auto &c : r) {
        int w = cell_width(c.c);
        if (col >= 0 && w > 0) {
            if (col + w > width) break;
            wchar_t s[2] = {c.c, 0};
            cchar_t cc;
            attr_t a = extra ? (c.a & (A_BOLD | A_DIM)) | extra : c.a;
            setcchar(&cc, s, a & ~A_COLOR, short(PAIR_NUMBER(a)), nullptr);
            mvadd_wch(y, x + col, &cc);
        }
        col += w;
    }
}

bool Editor::key(int kind, wint_t ch) {
    auto word_left = [&] {
        size_t p = at;
        while (p > 0 && iswspace(wint_t(text[p - 1]))) p--;
        while (p > 0 && !iswspace(wint_t(text[p - 1]))) p--;
        return p;
    };
    auto line_start = [&] { return at == 0 ? 0 : text.rfind(L'\n', at - 1) + 1; }; // npos + 1 == 0
    auto line_end = [&] { return std::min(text.find(L'\n', at), text.size()); };
    if (kind == KEY_CODE_YES) {
        switch (ch) {
        case KEY_LEFT: if (at) at--; return true;
        case KEY_RIGHT: if (at < text.size()) at++; return true;
        case KEY_HOME: at = line_start(); return true;
        case KEY_END: at = line_end(); return true;
        case KEY_BACKSPACE: if (at) text.erase(--at, 1); return true;
        case KEY_DC: if (at < text.size()) text.erase(at, 1); return true;
        }
        return false;
    }
    switch (ch) {
    case 1: at = line_start(); return true;
    case 5: at = line_end(); return true;
    case 8: case 127: if (at) text.erase(--at, 1); return true;
    case 10: insert(L'\n'); return true;
    case 21: { size_t s = line_start(); text.erase(s, at - s); at = s; return true; }
    case 23: { size_t s = word_left(); text.erase(s, at - s); at = s; return true; }
    }
    if (ch < 32) return false;
    insert(wchar_t(ch));
    return true;
}

std::vector<Row> Editor::layout(int width, int &cy, int &cx) const {
    std::vector<Row> out(1);
    int w = 0;
    cy = cx = 0;
    for (size_t i = 0; i <= text.size(); i++) {
        int cw = i < text.size() && text[i] != L'\n' ? cell_width(text[i]) : 0;
        if (w + std::max(cw, 1) > width) { out.emplace_back(); w = 0; }
        if (i == at) { cy = int(out.size()) - 1; cx = w; }
        if (i == text.size()) break;
        if (text[i] == L'\n') { out.emplace_back(); w = 0; continue; }
        out.back().push_back({text[i], A_NORMAL});
        w += cw;
    }
    return out;
}
