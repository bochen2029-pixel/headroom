// headroom · flatjson.h — flat JSON objects: headroom's own pipe messages and journal lines.
//
// Flat means one object of string keys to string, number or boolean values, never nested. That is
// all headroom's own formats need, and it keeps the parser small enough to read in one sitting.
// Values are kept as text, so integers of any size (FILETIME creation times are about 1.3e17,
// beyond a double's exact range) come back exactly.
#pragma once
#include "util.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>

namespace headroom {

class Flat {
public:
    // False on anything that is not one flat object.
    static bool parse(std::string_view text, Flat& out) {
        out.v_.clear();
        size_t i = 0;
        const auto ws = [&] {
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) ++i;
        };
        const auto str = [&](std::string& o) -> bool {
            if (i >= text.size() || text[i] != '"') return false;
            ++i;
            while (i < text.size() && text[i] != '"') {
                const char c = text[i++];
                if (c != '\\') {
                    o += c;
                    continue;
                }
                if (i >= text.size()) return false;
                const char e = text[i++];
                switch (e) {
                    case '"': o += '"'; break;
                    case '\\': o += '\\'; break;
                    case '/': o += '/'; break;
                    case 'n': o += '\n'; break;
                    case 'r': o += '\r'; break;
                    case 't': o += '\t'; break;
                    case 'b': o += '\b'; break;
                    case 'f': o += '\f'; break;
                    case 'u': {
                        if (i + 4 > text.size()) return false;
                        const unsigned cp =
                            static_cast<unsigned>(std::strtoul(std::string(text.substr(i, 4)).c_str(), nullptr, 16));
                        i += 4;
                        if (cp < 0x80) {
                            o += static_cast<char>(cp);
                        } else if (cp < 0x800) {
                            o += static_cast<char>(0xC0 | (cp >> 6));
                            o += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            o += static_cast<char>(0xE0 | (cp >> 12));
                            o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            o += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default: return false;
                }
            }
            if (i >= text.size()) return false;
            ++i;
            return true;
        };
        ws();
        if (i >= text.size() || text[i] != '{') return false;
        ++i;
        ws();
        if (i < text.size() && text[i] == '}') return true;
        for (;;) {
            ws();
            std::string k, v;
            if (!str(k)) return false;
            ws();
            if (i >= text.size() || text[i] != ':') return false;
            ++i;
            ws();
            if (i < text.size() && text[i] == '"') {
                if (!str(v)) return false;
            } else {
                const size_t from = i;
                while (i < text.size() && text[i] != ',' && text[i] != '}' && text[i] != ' ' && text[i] != '\t' &&
                       text[i] != '\r' && text[i] != '\n')
                    ++i;
                v = std::string(text.substr(from, i - from));
                if (v.empty() || v[0] == '{' || v[0] == '[') return false;  // flat only
            }
            out.v_[k] = v;
            ws();
            if (i < text.size() && text[i] == ',') {
                ++i;
                continue;
            }
            if (i < text.size() && text[i] == '}') return true;
            return false;
        }
    }

    bool has(const char* k) const { return v_.count(k) != 0; }
    std::string str(const char* k) const {
        const auto it = v_.find(k);
        return it == v_.end() ? std::string() : it->second;
    }
    long long i64(const char* k, long long def = 0) const {
        const auto it = v_.find(k);
        return it == v_.end() ? def : std::strtoll(it->second.c_str(), nullptr, 0);
    }
    uint64_t u64(const char* k, uint64_t def = 0) const {
        const auto it = v_.find(k);
        return it == v_.end() ? def : std::strtoull(it->second.c_str(), nullptr, 0);
    }
    bool boolean(const char* k, bool def = false) const {
        const auto it = v_.find(k);
        return it == v_.end() ? def : it->second == "true";
    }
    const std::unordered_map<std::string, std::string>& all() const { return v_; }

private:
    std::unordered_map<std::string, std::string> v_;
};

// Builds one flat object, one key at a time.
class Line {
public:
    Line& s(const char* k, std::string_view v) {
        key(k);
        body_ += '"';
        body_ += json_escape(v);
        body_ += '"';
        return *this;
    }
    Line& i(const char* k, long long v) {
        key(k);
        body_ += std::to_string(v);
        return *this;
    }
    Line& u(const char* k, uint64_t v) {
        key(k);
        body_ += std::to_string(v);
        return *this;
    }
    Line& b(const char* k, bool v) {
        key(k);
        body_ += v ? "true" : "false";
        return *this;
    }
    std::string str() const { return "{" + body_ + "}"; }

private:
    void key(const char* k) {
        if (!body_.empty()) body_ += ',';
        body_ += '"';
        body_ += json_escape(k);
        body_ += "\":";
    }
    std::string body_;
};

inline void selftest_flatjson(Checks& c) {
    const std::string line = Line()
                                 .s("op", "run")
                                 .u("created", 133981234567890123ull)
                                 .i("level", -2)
                                 .b("ok", true)
                                 .s("job", "Local\\headroom-tree \"x\"")
                                 .str();
    Flat f;
    check(c, Flat::parse(line, f), "flatjson: a line it built parses");
    check(c, f.str("op") == "run" && f.i64("level") == -2 && f.boolean("ok"), "flatjson: strings, integers, booleans");
    check(c, f.u64("created") == 133981234567890123ull, "flatjson: a FILETIME-sized integer comes back exactly");
    check(c, f.str("job") == "Local\\headroom-tree \"x\"", "flatjson: escapes round-trip");
    Flat g;
    check(c, !Flat::parse("{\"a\":{\"b\":1}}", g) && !Flat::parse("{\"a\":[1]}", g) && !Flat::parse("{\"a\":1", g),
          "flatjson: nesting and truncation are refused");
    check(c, Flat::parse(" { } ", g) && !g.has("a"), "flatjson: an empty object parses");
}

}  // namespace headroom
