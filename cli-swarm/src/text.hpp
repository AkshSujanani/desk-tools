// text.hpp - styled, width-aware text rows for the interface.
#pragma once
#include "util.hpp"

#include <ncurses.h>

struct Cell { wchar_t c; attr_t a; };
using Row = std::vector<Cell>;

int cell_width(wchar_t c);
int row_width(const Row &r);
Row &put(Row &r, std::string_view utf8, attr_t a = A_NORMAL);
Row row(std::string_view utf8, attr_t a = A_NORMAL);

// Word-wrap to `width`; continuation lines are indented by `hang` columns.
void wrap(std::vector<Row> &out, const Row &r, int width, int hang = 0);
// The Markdown agents actually write: headings, bullets, **bold**, `code`, fences.
void markdown(std::vector<Row> &out, std::string_view text, int width, attr_t base, attr_t code);

void draw_row(int y, int x, int width, const Row &r, int skip = 0, attr_t extra = A_NORMAL);

// A one-field text editor.
struct Editor {
    std::wstring text;
    size_t at = 0;
    bool key(int kind, wint_t ch); // kind as returned by get_wch; false if unused
    void insert(wchar_t c) { text.insert(at++, 1, c); }
    void clear() { text.clear(); at = 0; }
    std::string str() const { return narrow(text); }
    // Visual lines for `width`, and where the cursor falls in them.
    std::vector<Row> layout(int width, int &cy, int &cx) const;
};
