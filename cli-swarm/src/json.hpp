// json.hpp - the small part of JSON this program needs: parse, read, build, dump.
#pragma once
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class Json {
public:
    enum Type { Null, Bool, Num, Str, Arr, Obj };

    Json() = default;
    Json(bool v) : type_(Bool), num_(v) {}
    Json(double v) : type_(Num), num_(v) {}
    Json(int v) : type_(Num), num_(v) {}
    Json(std::string v) : type_(Str), str_(std::move(v)) {}
    Json(const char *v) : type_(Str), str_(v) {}
    static Json array(std::vector<Json> items) { Json j; j.type_ = Arr; j.arr_ = std::move(items); return j; }
    static Json object() { Json j; j.type_ = Obj; return j; }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Null; }
    // Readers never throw: a missing or mistyped value yields the fallback, so
    // an unexpected event from an agent degrades instead of crashing.
    std::string str(std::string fallback = "") const { return type_ == Str ? str_ : fallback; }
    double num(double fallback = 0) const { return type_ == Num ? num_ : fallback; }
    bool truthy() const { return type_ == Bool && num_ != 0; }
    const std::vector<Json> &items() const { return arr_; }
    const std::vector<std::pair<std::string, Json>> &fields() const { return obj_; }

    const Json &operator[](std::string_view key) const {
        static const Json none;
        for (auto &[k, v] : obj_)
            if (k == key) return v;
        return none;
    }
    Json &set(std::string_view key, Json v) {
        type_ = Obj;
        for (auto &[k, old] : obj_)
            if (k == key) { old = std::move(v); return *this; }
        obj_.emplace_back(key, std::move(v));
        return *this;
    }

    std::string dump() const { std::string s; write(s); return s; }

    static Json parse(std::string_view text) {
        Parser p{text};
        Json j = p.value(0);
        p.space();
        if (p.at != text.size()) p.fail();
        return j;
    }

private:
    Type type_ = Null;
    double num_ = 0;
    std::string str_;
    std::vector<Json> arr_;
    std::vector<std::pair<std::string, Json>> obj_;

    static void quote(std::string &out, const std::string &s) {
        out += '"';
        for (unsigned char c : s) {
            if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
            else if (c == '\n') out += "\\n";
            else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
            else out += char(c);
        }
        out += '"';
    }

    void write(std::string &out) const {
        switch (type_) {
        case Null: out += "null"; break;
        case Bool: out += num_ != 0 ? "true" : "false"; break;
        case Num: {
            char b[40];
            if (!std::isfinite(num_)) { out += "null"; break; }
            std::snprintf(b, sizeof b, num_ == std::floor(num_) && std::fabs(num_) < 1e15 ? "%.0f" : "%.17g", num_);
            out += b;
            break;
        }
        case Str: quote(out, str_); break;
        case Arr:
            out += '[';
            for (size_t i = 0; i < arr_.size(); i++) { if (i) out += ','; arr_[i].write(out); }
            out += ']';
            break;
        case Obj:
            out += '{';
            for (size_t i = 0; i < obj_.size(); i++) {
                if (i) out += ',';
                quote(out, obj_[i].first);
                out += ':';
                obj_[i].second.write(out);
            }
            out += '}';
            break;
        }
    }

    struct Parser {
        std::string_view s;
        size_t at = 0;

        [[noreturn]] void fail() const { throw std::runtime_error("invalid JSON at byte " + std::to_string(at)); }
        void space() { while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\n' || s[at] == '\r')) at++; }
        char peek() { space(); if (at >= s.size()) fail(); return s[at]; }
        bool eat(char c) { if (peek() != c) return false; at++; return true; }
        void need(char c) { if (!eat(c)) fail(); }
        void word(std::string_view w) { if (s.substr(at, w.size()) != w) fail(); at += w.size(); }

        unsigned hex4() {
            if (at + 4 > s.size()) fail();
            unsigned v = 0;
            for (int i = 0; i < 4; i++) {
                char c = s[at++];
                v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : (fail(), 0));
            }
            return v;
        }

        static void utf8(std::string &o, unsigned c) {
            if (c < 0x80) o += char(c);
            else if (c < 0x800) { o += char(0xC0 | c >> 6); o += char(0x80 | (c & 63)); }
            else if (c < 0x10000) { o += char(0xE0 | c >> 12); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
            else { o += char(0xF0 | c >> 18); o += char(0x80 | (c >> 12 & 63)); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
        }

        std::string string() {
            need('"');
            std::string o;
            while (true) {
                if (at >= s.size()) fail();
                char c = s[at++];
                if (c == '"') return o;
                if (c != '\\') { o += c; continue; }
                if (at >= s.size()) fail();
                switch (c = s[at++]) {
                case 'n': o += '\n'; break;
                case 't': o += '\t'; break;
                case 'r': o += '\r'; break;
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'u': {
                    unsigned u = hex4();
                    if (u >= 0xD800 && u < 0xDC00 && s.substr(at, 2) == "\\u") {
                        size_t back = at;
                        at += 2;
                        unsigned lo = hex4();
                        if (lo >= 0xDC00 && lo < 0xE000) u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                        else at = back;
                    }
                    utf8(o, u >= 0xD800 && u < 0xE000 ? 0xFFFD : u);
                    break;
                }
                case '"': case '\\': case '/': o += c; break;
                default: fail();
                }
            }
        }

        Json value(int depth) {
            if (depth > 200) fail();
            Json j;
            char c = peek();
            if (c == '{') {
                at++;
                j.type_ = Obj;
                if (eat('}')) return j;
                do {
                    space();
                    std::string key = string();
                    need(':');
                    j.obj_.emplace_back(std::move(key), value(depth + 1));
                } while (eat(','));
                need('}');
            } else if (c == '[') {
                at++;
                j.type_ = Arr;
                if (eat(']')) return j;
                do j.arr_.push_back(value(depth + 1)); while (eat(','));
                need(']');
            } else if (c == '"') j = Json(string());
            else if (c == 't') { word("true"); j = Json(true); }
            else if (c == 'f') { word("false"); j = Json(false); }
            else if (c == 'n') word("null");
            else {
                size_t end = at;
                while (end < s.size() && std::string_view("+-.0123456789eE").find(s[end]) != s.npos) end++;
                std::string n(s.substr(at, end - at));
                char *stop = nullptr;
                double d = std::strtod(n.c_str(), &stop);
                if (n.empty() || *stop) fail();
                at = end;
                j = Json(d);
            }
            return j;
        }
    };
};
