// headroom · config.cpp — see config.h. A TOML subset, no dependency: tables, arrays of tables,
// strings (basic and literal), integers, floats, booleans, arrays and inline tables. Not
// supported, and refused with the line number: multi-line strings, dotted keys, dates.
#include "config.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace headroom {

namespace {

// ---- the parser

struct TomlValue {
    enum class T { String, Int, Float, Bool, Array, TomlTable };
    T t = T::String;
    std::string str;
    int64_t i = 0;
    double f = 0;
    bool b = false;
    std::vector<TomlValue> items;
    std::vector<std::pair<std::string, TomlValue>> fields;
    int line = 0;
};

struct TomlTable {
    std::string name;
    bool array = false;
    int line = 0;
    std::vector<std::pair<std::string, TomlValue>> kv;
};

bool key_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
}

class Parser {
public:
    explicit Parser(std::string_view text) : t_(text) {
        if (t_.size() >= 3 && static_cast<unsigned char>(t_[0]) == 0xEF && static_cast<unsigned char>(t_[1]) == 0xBB &&
            static_cast<unsigned char>(t_[2]) == 0xBF)
            p_ = 3;  // a byte-order mark, as Notepad writes
    }

    bool run(std::vector<TomlTable>& out, std::string& err) {
        const bool ok = document(out);
        if (!ok) err = err_;
        return ok;
    }

private:
    bool eof() const { return p_ >= t_.size(); }
    char peek() const { return eof() ? '\0' : t_[p_]; }
    bool fail(const std::string& what) {
        if (err_.empty()) err_ = "line " + std::to_string(line_) + ": " + what;
        return false;
    }
    void skip_space() {
        while (!eof() && (peek() == ' ' || peek() == '\t')) ++p_;
    }
    void skip_comment() {
        while (!eof() && peek() != '\n') ++p_;
    }
    // Spaces, comments and line ends.
    void skip_blank() {
        for (;;) {
            skip_space();
            if (eof()) return;
            const char c = peek();
            if (c == '#') {
                skip_comment();
            } else if (c == '\n') {
                ++line_;
                ++p_;
            } else if (c == '\r') {
                ++p_;
            } else {
                return;
            }
        }
    }
    // What may follow a header or a value on its line: spaces, a comment, the line end.
    bool end_of_line() {
        skip_space();
        if (peek() == '#') skip_comment();
        if (peek() == '\r') ++p_;
        if (eof()) return true;
        if (peek() != '\n') return false;
        ++line_;
        ++p_;
        return true;
    }

    bool document(std::vector<TomlTable>& out) {
        for (;;) {
            skip_blank();
            if (eof()) return true;
            if (peek() == '[') {
                ++p_;
                TomlTable t;
                t.line = line_;
                if (peek() == '[') {
                    t.array = true;
                    ++p_;
                }
                skip_space();
                while (!eof() && key_char(peek())) t.name += t_[p_++];
                if (t.name.empty()) return fail("a table name is expected after '['");
                skip_space();
                if (peek() == '.') return fail("dotted table names are not supported");
                if (peek() != ']') return fail("']' is expected after the table name");
                ++p_;
                if (t.array) {
                    if (peek() != ']') return fail("']]' is expected after the table name");
                    ++p_;
                }
                if (!end_of_line()) return fail("only a comment may follow a table header on its line");
                out.push_back(std::move(t));
                continue;
            }
            if (out.empty()) return fail("a key must come after a table header such as [general]");
            std::string k;
            const int at = line_;
            if (!key(k)) return false;
            skip_space();
            if (peek() == '.') return fail("dotted keys are not supported");
            if (peek() != '=') return fail("'=' is expected after the key \"" + k + "\"");
            ++p_;
            skip_space();
            TomlValue v;
            if (!value(v)) return false;
            v.line = at;
            if (!end_of_line()) return fail("only a comment may follow a value on its line");
            out.back().kv.emplace_back(std::move(k), std::move(v));
        }
    }

    bool key(std::string& out) {
        if (peek() == '"' || peek() == '\'') return string(out);
        while (!eof() && key_char(peek())) out += t_[p_++];
        if (out.empty()) return fail("a key is expected");
        return true;
    }

    bool string(std::string& out) {
        const char quote = t_[p_++];
        if (p_ + 1 < t_.size() && t_[p_] == quote && t_[p_ + 1] == quote) return fail("multi-line strings are not supported");
        for (;;) {
            if (eof() || peek() == '\n' || peek() == '\r') return fail("a string must end on the line it starts on");
            const char c = t_[p_++];
            if (c == quote) return true;
            if (c != '\\' || quote == '\'') {
                out += c;
                continue;
            }
            if (eof()) return fail("a string must end on the line it starts on");
            const char e = t_[p_++];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case '\\': out += '\\'; break;
                case '"': out += '"'; break;
                case '/': out += '/'; break;
                case 'u': {
                    unsigned code = 0;
                    for (int n = 0; n < 4; ++n) {
                        if (eof() || std::isxdigit(static_cast<unsigned char>(peek())) == 0) return fail("\\u needs four hex digits");
                        const char h = t_[p_++];
                        code = code * 16 + static_cast<unsigned>(h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                    }
                    const wchar_t w[1] = {static_cast<wchar_t>(code)};
                    out += utf8(std::wstring_view(w, 1));
                    break;
                }
                default:
                    return fail(std::string("\\") + e + " is not an escape; in a path use single quotes, or \\\\");
            }
        }
    }

    bool value(TomlValue& v) {
        // Lists and inline tables nest by recursion. Without a limit, a line of a few thousand '['
        // ran the stack out: the daemon died at its next reload, and with no daemon `headroom run`
        // died reading the config before it started its command (the review of the suspend and config code, finding 4).
        struct Deeper {
            int& d;
            explicit Deeper(int& x) : d(x) { ++d; }
            ~Deeper() { --d; }
        } deeper(depth_);
        if (depth_ > 16) return fail("values are nested more than 16 deep");
        v.line = line_;
        const char c = peek();
        if (c == '"' || c == '\'') {
            v.t = TomlValue::T::String;
            return string(v.str);
        }
        if (c == '[') {
            ++p_;
            v.t = TomlValue::T::Array;
            for (;;) {
                skip_blank();
                if (eof()) return fail("an array is not closed");
                if (peek() == ']') {
                    ++p_;
                    return true;
                }
                TomlValue item;
                if (!value(item)) return false;
                v.items.push_back(std::move(item));
                skip_blank();
                if (peek() == ',') {
                    ++p_;
                } else if (peek() != ']') {
                    return fail("',' or ']' is expected in an array");
                }
            }
        }
        if (c == '{') {
            ++p_;
            v.t = TomlValue::T::TomlTable;
            for (;;) {
                skip_blank();
                if (eof()) return fail("an inline table is not closed");
                if (peek() == '}') {
                    ++p_;
                    return true;
                }
                std::string k;
                if (!key(k)) return false;
                skip_space();
                if (peek() != '=') return fail("'=' is expected after the key \"" + k + "\"");
                ++p_;
                skip_space();
                TomlValue field;
                if (!value(field)) return false;
                v.fields.emplace_back(std::move(k), std::move(field));
                skip_blank();
                if (peek() == ',') {
                    ++p_;
                } else if (peek() != '}') {
                    return fail("',' or '}' is expected in an inline table");
                }
            }
        }
        std::string tok;
        while (!eof() && (std::isalnum(static_cast<unsigned char>(peek())) != 0 || peek() == '+' || peek() == '-' ||
                          peek() == '.' || peek() == '_'))
            tok += t_[p_++];
        if (tok.empty()) return fail("a value is expected");
        if (tok == "true" || tok == "false") {
            v.t = TomlValue::T::Bool;
            v.b = tok == "true";
            return true;
        }
        std::string digits;
        for (const char ch : tok)
            if (ch != '_') digits += ch;
        char* end = nullptr;
        if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
            v.t = TomlValue::T::Int;
            v.i = static_cast<int64_t>(std::strtoull(digits.c_str() + 2, &end, 16));
            v.f = static_cast<double>(v.i);
        } else if (digits.find_first_of(".eE") != std::string::npos) {
            v.t = TomlValue::T::Float;
            v.f = std::strtod(digits.c_str(), &end);
        } else {
            v.t = TomlValue::T::Int;
            v.i = std::strtoll(digits.c_str(), &end, 10);
            v.f = static_cast<double>(v.i);
        }
        if (end == nullptr || end == digits.c_str() || *end != '\0')
            return fail("\"" + tok + "\" is not a value; text needs quotes");
        return true;
    }

    std::string_view t_;
    size_t p_ = 0;
    int line_ = 1;
    int depth_ = 0;
    std::string err_;
};

// ---- from the parsed tables to Settings

std::string lower(std::string_view in) {
    std::string o(in);
    for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

std::string trimmed(std::string_view in) {
    size_t a = 0, b = in.size();
    while (a < b && std::isspace(static_cast<unsigned char>(in[a])) != 0) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(in[b - 1])) != 0) --b;
    return std::string(in.substr(a, b - a));
}

class Applier {
public:
    Applier(Settings& s, std::vector<std::string>& warnings, std::string& err, bool rules_only)
        : s_(s), warn_(warnings), err_(err), rules_only_(rules_only) {}

    bool run(const std::vector<TomlTable>& tables) {
        for (const TomlTable& t : tables) {
            if (t.name == "rule") {
                if (!t.array) return fail(t.line, "rules are written [[rule]], with two brackets");
                if (!rule(t)) return false;
                continue;
            }
            if (rules_only_) {
                warn_.push_back("line " + std::to_string(t.line) + ": [" + t.name + "] is ignored here; this file holds [[rule]] tables only");
                continue;
            }
            if (t.array) return fail(t.line, "[[" + t.name + "]] is not a list; write [" + t.name + "]");
            if (!table(t)) return false;
        }
        return true;
    }

private:
    bool fail(int line, const std::string& what) {
        if (err_.empty()) err_ = "line " + std::to_string(line) + ": " + what;
        return false;
    }
    void unknown(const TomlTable& t, const std::string& k, int line) {
        warn_.push_back("line " + std::to_string(line) + ": [" + t.name + "] has no key \"" + k + "\"; it is ignored");
    }
    bool boolean(const TomlValue& v, const std::string& k, bool& out) {
        if (v.t != TomlValue::T::Bool) return fail(v.line, k + " must be true or false");
        out = v.b;
        return true;
    }
    bool number(const TomlValue& v, const std::string& k, double lo, double hi, double& out) {
        if (v.t != TomlValue::T::Int && v.t != TomlValue::T::Float) return fail(v.line, k + " must be a number");
        if (!(v.f >= lo && v.f <= hi)) {
            char b[96];
            std::snprintf(b, sizeof(b), " must be from %g to %g", lo, hi);
            return fail(v.line, k + b);
        }
        out = v.f;
        return true;
    }
    bool integer(const TomlValue& v, const std::string& k, int lo, int hi, int& out) {
        if (v.t != TomlValue::T::Int) return fail(v.line, k + " must be a whole number");
        if (v.i < lo || v.i > hi)
            return fail(v.line, k + " must be from " + std::to_string(lo) + " to " + std::to_string(hi));
        out = static_cast<int>(v.i);
        return true;
    }
    bool text(const TomlValue& v, const std::string& k, std::string& out) {
        if (v.t != TomlValue::T::String) return fail(v.line, k + " must be text in quotes");
        out = v.str;
        return true;
    }
    // An array of strings, or one string.
    bool texts(const TomlValue& v, const std::string& k, std::vector<std::wstring>& out) {
        out.clear();
        if (v.t == TomlValue::T::String) {
            out.push_back(wide(v.str));
            return true;
        }
        if (v.t != TomlValue::T::Array) return fail(v.line, k + " must be a list of quoted names: [\"a\", \"b\"]");
        for (const TomlValue& item : v.items) {
            if (item.t != TomlValue::T::String) return fail(item.line, k + " must hold quoted text only");
            out.push_back(wide(item.str));
        }
        return true;
    }
    bool size_text(const TomlValue& v, const std::string& k, std::string& out) {
        uint64_t bytes = 0;
        if (v.t != TomlValue::T::String || !parse_size(v.str, 64ull << 30, bytes))
            return fail(v.line, k + " must be a size in quotes, such as \"15GiB\", \"10%\" or \"max(4GiB, 12.5%)\"");
        out = v.str;
        return true;
    }

    bool table(const TomlTable& t) {
        for (const auto& [k, v] : t.kv) {
            bool known = true, ok = true;
            std::string word;
            if (t.name == "general") {
                if (k == "enabled") ok = boolean(v, k, s_.enabled);
                else if (k == "act") ok = boolean(v, k, s_.act);
                else if (k == "tick_ms") ok = integer(v, k, 100, 5000, s_.tick_ms);
                else if (k == "snapshot_ms") ok = integer(v, k, 200, 60000, s_.snapshot_ms);
                else if (k == "level") ok = integer(v, k, 0, 64, s_.level);
                else if (k == "max_level") ok = integer(v, k, 0, 64, s_.max_level);
                else if (k == "bucket_may_control") ok = boolean(v, k, s_.bucket_may_control);
                else if (k == "reserve") {
                    ok = text(v, k, word);
                    if (ok && word != "first" && word != "last") ok = fail(v.line, "reserve must be \"first\" or \"last\"");
                    if (ok) s_.reserve_last = word == "last";
                } else known = false;
            } else if (t.name == "hotkeys") {
                std::string* slot = k == "up"       ? &s_.hotkey_up
                                    : k == "down"   ? &s_.hotkey_down
                                    : k == "toggle" ? &s_.hotkey_toggle
                                    : k == "blow"   ? &s_.hotkey_blow
                                                    : nullptr;
                if (slot == nullptr) {
                    known = false;
                } else {
                    Hotkey hk;
                    ok = text(v, k, word);
                    if (ok && !parse_hotkey(word, hk))
                        ok = fail(v.line, "\"" + word + "\" is not a hotkey; write it like \"Ctrl+Alt+VolumeUp\" or \"F22\", or \"none\"");
                    if (ok) *slot = word;
                }
            } else if (t.name == "ui") {
                if (k == "tray") ok = boolean(v, k, s_.tray);
                else if (k == "flyout") ok = boolean(v, k, s_.flyout);
                else if (k == "flyout_ms") ok = integer(v, k, 200, 30000, s_.flyout_ms);
                else known = false;
            } else if (t.name == "protect") {
                if (k == "foreground_grace_s") ok = number(v, k, 0, 3600, s_.foreground_grace_s);
                else if (k == "audio_grace_s") ok = number(v, k, 0, 3600, s_.audio_grace_s);
                else if (k == "games") ok = texts(v, k, s_.games);
                else if (k == "never_touch") ok = texts(v, k, s_.never_touch);
                else known = false;
            } else if (t.name == "bucket") {
                if (k == "priority") {
                    ok = text(v, k, word);
                    if (ok && word == "below_normal") s_.bucket.cls = BELOW_NORMAL_PRIORITY_CLASS;
                    else if (ok && word == "idle") s_.bucket.cls = IDLE_PRIORITY_CLASS;
                    else if (ok) ok = fail(v.line, "priority must be \"below_normal\" or \"idle\"");
                } else if (k == "io_priority") {
                    ok = text(v, k, word);
                    if (ok && word == "very_low") s_.bucket.io = 0;
                    else if (ok && word == "low") s_.bucket.io = 1;
                    else if (ok && word == "normal") s_.bucket.io = 2;
                    else if (ok) ok = fail(v.line, "io_priority must be \"very_low\", \"low\" or \"normal\"");
                } else if (k == "memory_priority") {
                    ok = text(v, k, word);
                    static const char* const names[] = {"very_low", "low", "medium", "below_normal", "normal"};
                    int found = -1;
                    for (int n = 0; ok && n < 5; ++n)
                        if (word == names[n]) found = n;
                    if (ok && found < 0) ok = fail(v.line, "memory_priority must be \"very_low\", \"low\", \"medium\", \"below_normal\" or \"normal\"");
                    if (ok) s_.bucket.mem = static_cast<ULONG>(found + 1);
                } else known = false;
            } else if (t.name == "behavior") {
                if (k == "enter_cores") ok = number(v, k, 0.1, 1024, s_.enter_cores);
                else if (k == "enter_seconds") ok = number(v, k, 1, 600, s_.enter_seconds);
                else if (k == "system_cpu_min") ok = number(v, k, 0, 1, s_.system_cpu_min);
                else if (k == "exit_cores") ok = number(v, k, 0, 1024, s_.exit_cores);
                else if (k == "exit_seconds") ok = number(v, k, 1, 3600, s_.exit_seconds);
                else known = false;
            } else if (t.name == "blow") {
                if (k == "keep") ok = texts(v, k, s_.blow_keep);
                else if (k == "restart") ok = texts(v, k, s_.blow_restart);
                else if (k == "wsl") ok = boolean(v, k, s_.blow_wsl);
                else if (k == "button") ok = boolean(v, k, s_.blow_button);
                else if (k == "confirm") ok = boolean(v, k, s_.blow_confirm);
                else known = false;
            } else if (t.name == "away") {
                if (k == "idle_seconds") ok = number(v, k, 1, 86400, s_.away_idle_s);
                else known = false;
            } else if (t.name == "ram") {
                if (k == "margin") ok = size_text(v, k, s_.ram_margin);
                else if (k == "commit_headroom") ok = size_text(v, k, s_.ram_commit_headroom);
                else if (k == "allow_kill") ok = boolean(v, k, s_.ram_allow_kill);
                else if (k == "gate_wait_s") ok = integer(v, k, 0, 86400, s_.ram_gate_wait_s);
                else known = false;
            } else if (t.name == "vram") {
                if (k == "margin") ok = size_text(v, k, s_.vram_margin);
                else known = false;
            } else if (t.name == "disk") {
                if (k == "warn_free") ok = size_text(v, k, s_.disk_warn_free);
                else if (k == "critical_free") ok = size_text(v, k, s_.disk_critical_free);
                else if (k == "volumes") ok = texts(v, k, s_.disk_volumes);
                else known = false;
            } else {
                warn_.push_back("line " + std::to_string(t.line) + ": there is no table [" + t.name + "]; it is ignored");
                return true;
            }
            if (!ok) return false;
            if (!known) unknown(t, k, v.line);
        }
        if (t.name == "behavior" && s_.exit_cores >= s_.enter_cores)
            return fail(t.line, "exit_cores must be below enter_cores, or a tree would flap (invariant 9)");
        if (t.name == "general" && s_.snapshot_ms < s_.tick_ms)
            return fail(t.line, "snapshot_ms cannot be shorter than tick_ms");
        return true;
    }

    bool rule(const TomlTable& t) {
        const TomlValue* match = nullptr;
        std::string cls = "heavy", name;
        for (const auto& [k, v] : t.kv) {
            if (k == "match") {
                if (v.t != TomlValue::T::TomlTable) return fail(v.line, "match must be written match = { image = \"name.exe\" }");
                match = &v;
            } else if (k == "class") {
                if (!text(v, k, cls)) return false;
                if (cls != "heavy" && cls != "protect") return fail(v.line, "class must be \"heavy\" or \"protect\"");
            } else if (k == "name") {
                if (!text(v, k, name)) return false;
            } else {
                unknown(t, k, v.line);
            }
        }
        if (match == nullptr || match->fields.empty()) return fail(t.line, "a [[rule]] needs match = { image | path | ancestor_path | command_line = ... }");
        if (!rules_only_ && !replaced_) {
            s_.rules.clear();  // the first rule in the config replaces the built-in ones
            replaced_ = true;
        }
        for (const auto& [k, v] : match->fields) {
            Rule::Kind kind = Rule::Kind::Image;
            if (k == "image") kind = Rule::Kind::Image;
            else if (k == "path") kind = Rule::Kind::Path;
            else if (k == "ancestor_path") kind = Rule::Kind::AncestorPath;
            else if (k == "command_line") kind = Rule::Kind::CommandLine;
            else return fail(v.line, "match takes image, path, ancestor_path or command_line, not \"" + k + "\"");
            std::vector<std::wstring> patterns;
            if (!texts(v, k, patterns)) return false;
            for (const std::wstring& pat : patterns) {
                if (pat.empty()) return fail(v.line, "a rule cannot match an empty pattern");
                if (cls == "heavy") {
                    s_.rules.push_back(Rule{name.empty() ? utf8(pat) : name, kind, pat});
                } else if (kind == Rule::Kind::Image) {
                    s_.protect_images.push_back(pat);
                } else if (kind == Rule::Kind::Path) {
                    s_.protect_paths.push_back(pat);
                } else {
                    return fail(v.line, "class = \"protect\" matches by image or path");
                }
            }
        }
        return true;
    }

    Settings& s_;
    std::vector<std::string>& warn_;
    std::string& err_;
    bool rules_only_;
    bool replaced_ = false;
};

bool read_file(const std::wstring& path, std::string& out) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != FALSE && size.QuadPart <= (4 << 20);  // a config is not megabytes
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = out.empty() || (ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
    }
    CloseHandle(h);
    return ok;
}

bool file_exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// A value as config text: single quotes when they can hold it (no escapes, so a path stays a path).
std::string quoted(const std::string& v) {
    bool plain = v.find('\'') == std::string::npos;
    for (const char c : v)
        if (static_cast<unsigned char>(c) < 0x20) plain = false;
    if (plain) return "'" + v + "'";
    return "\"" + json_escape(v) + "\"";
}

std::string list_text(const std::vector<std::wstring>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += (i ? ", " : "") + quoted(utf8(v[i]));
    return o + "]";
}

std::string num(double v) {
    char b[48];
    std::snprintf(b, sizeof(b), "%g", v);
    return b;
}

const char* yes_no(bool v) { return v ? "true" : "false"; }

const char* kind_key(Rule::Kind k) {
    switch (k) {
        case Rule::Kind::Image: return "image";
        case Rule::Kind::Path: return "path";
        case Rule::Kind::AncestorPath: return "ancestor_path";
        case Rule::Kind::CommandLine: return "command_line";
    }
    return "image";
}

}  // namespace

Settings default_settings() {
    Settings s;
    const Config c = default_config();
    s.never_touch = c.never_touch;
    s.rules = c.rules;
    // The exemption list of the emergency blow, as it starts out: the Claude desktop app and its
    // sessions (what those sessions started is ended either way). The user may clear it (D52).
    s.blow_keep = {L"*\\WindowsApps\\Claude_*\\app\\Claude.exe", L"*\\claude-code\\*\\claude.exe"};
    return s;
}

std::wstring config_path() {
    wchar_t b[1024];
    const DWORD n = GetEnvironmentVariableW(L"HEADROOM_CONFIG", b, 1024);
    if (n > 0 && n < 1024) return std::wstring(b, n);
    return state_dir() + L"\\headroom.toml";
}

std::wstring remembered_path() { return state_dir() + L"\\remembered.toml"; }

uint64_t config_stamp() {
    uint64_t h = 1469598103934665603ull;
    for (const std::wstring& path : {config_path(), remembered_path()}) {
        WIN32_FILE_ATTRIBUTE_DATA d{};
        uint64_t a = 0, b = 0;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) {
            a = ft64(d.ftLastWriteTime);
            b = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
            b += 1;  // an empty file is not a missing file
        }
        h = (h ^ a) * 1099511628211ull;
        h = (h ^ b) * 1099511628211ull;
    }
    return h;
}

bool parse_settings(std::string_view text, Settings& s, std::vector<std::string>& warnings, std::string& err, bool rules_only) {
    std::vector<TomlTable> tables;
    Parser p(text);
    if (!p.run(tables, err)) return false;
    Applier a(s, warnings, err, rules_only);
    if (!a.run(tables)) return false;
    if (s.level > s.max_level) {
        err = "level " + std::to_string(s.level) + " is above max_level " + std::to_string(s.max_level);
        return false;
    }
    return true;
}

bool load_settings(Settings& s, std::vector<std::string>& warnings, std::string& err) {
    s = default_settings();
    bool ok = true;
    std::string text;
    const std::wstring path = config_path();
    if (file_exists(path)) {
        Settings loaded = default_settings();
        std::string why;
        if (!read_file(path, text)) {
            err = utf8(path) + ": cannot be read";
            ok = false;
        } else if (!parse_settings(text, loaded, warnings, why)) {
            err = utf8(path) + ", " + why;
            ok = false;
        } else {
            s = std::move(loaded);
        }
    }
    // The remembered rules are added whether or not the config was taken.
    const std::wstring more = remembered_path();
    if (file_exists(more)) {
        Settings with = s;
        std::string why;
        std::vector<std::string> w;
        if (read_file(more, text) && parse_settings(text, with, w, why, true)) {
            s = std::move(with);
            for (const std::string& line : w) warnings.push_back("remembered.toml, " + line);
        } else {
            warnings.push_back("remembered.toml is ignored: " + (why.empty() ? std::string("it cannot be read") : why));
        }
    }
    return ok;
}

Config classifier_config(const Settings& s) {
    Config c;
    c.enter_cores = s.enter_cores;
    c.enter_window_s = s.enter_seconds;
    c.system_busy_min = s.system_cpu_min;
    c.exit_cores = s.exit_cores;
    c.exit_calm_s = s.exit_seconds;
    c.foreground_grace_s = s.foreground_grace_s;
    c.audio_grace_s = s.audio_grace_s;
    c.never_touch = s.never_touch;
    c.never_touch.insert(c.never_touch.end(), s.games.begin(), s.games.end());
    c.never_touch.insert(c.never_touch.end(), s.protect_images.begin(), s.protect_images.end());
    c.protect_paths = s.protect_paths;
    c.rules = s.rules;
    return c;
}

bool parse_hotkey(std::string_view text_in, Hotkey& out) {
    out = Hotkey{};
    const std::string all = lower(trimmed(text_in));
    if (all.empty() || all == "none") return true;
    size_t at = 0;
    bool have_key = false;
    while (at <= all.size()) {
        const size_t plus = all.find('+', at);
        const std::string tok = trimmed(std::string_view(all).substr(at, plus == std::string::npos ? std::string::npos : plus - at));
        at = plus == std::string::npos ? all.size() + 1 : plus + 1;
        if (tok.empty()) return false;
        if (tok == "ctrl" || tok == "control") {
            out.mods |= MOD_CONTROL;
            continue;
        }
        if (tok == "alt") {
            out.mods |= MOD_ALT;
            continue;
        }
        if (tok == "shift") {
            out.mods |= MOD_SHIFT;
            continue;
        }
        if (tok == "win" || tok == "windows") {
            out.mods |= MOD_WIN;
            continue;
        }
        if (have_key) return false;  // two keys
        static const struct {
            const char* name;
            UINT vk;
        } named[] = {
            {"volumeup", VK_VOLUME_UP},     {"volumedown", VK_VOLUME_DOWN}, {"volumemute", VK_VOLUME_MUTE},
            {"medianext", VK_MEDIA_NEXT_TRACK}, {"mediaprev", VK_MEDIA_PREV_TRACK}, {"mediaplaypause", VK_MEDIA_PLAY_PAUSE},
            {"mediastop", VK_MEDIA_STOP},   {"space", VK_SPACE},            {"pause", VK_PAUSE},
            {"scrolllock", VK_SCROLL},      {"insert", VK_INSERT},          {"home", VK_HOME},
            {"end", VK_END},                {"pageup", VK_PRIOR},           {"pagedown", VK_NEXT},
            {"up", VK_UP},                  {"down", VK_DOWN},              {"left", VK_LEFT},
            {"right", VK_RIGHT},            {"backspace", VK_BACK},         {"delete", VK_DELETE},
            {"escape", VK_ESCAPE},          {"esc", VK_ESCAPE},             {"tab", VK_TAB},
            {"enter", VK_RETURN},
        };
        for (const auto& n : named)
            if (tok == n.name) out.vk = n.vk;
        if (out.vk == 0 && tok.size() == 1 && tok[0] >= 'a' && tok[0] <= 'z') out.vk = static_cast<UINT>('A' + (tok[0] - 'a'));
        if (out.vk == 0 && tok.size() == 1 && tok[0] >= '0' && tok[0] <= '9') out.vk = static_cast<UINT>(tok[0]);
        if (out.vk == 0 && tok.size() >= 2 && tok[0] == 'f') {
            char* end = nullptr;
            const long n = std::strtol(tok.c_str() + 1, &end, 10);
            if (end != nullptr && *end == '\0' && n >= 1 && n <= 24) out.vk = static_cast<UINT>(VK_F1 + n - 1);
        }
        if (out.vk == 0) return false;
        have_key = true;
    }
    return have_key;
}

// A nesting of max( and min( deeper than 8 is refused, not followed: the text is the user's, and
// each level is a call.
static bool size_at(std::string_view text_in, uint64_t total, uint64_t& out, int nesting) {
    if (nesting > 8) return false;
    const std::string t = trimmed(text_in);
    const std::string low = lower(t);
    if (low.size() > 5 && (low.rfind("max(", 0) == 0 || low.rfind("min(", 0) == 0) && low.back() == ')') {
        const std::string inner = t.substr(4, t.size() - 5);
        int depth = 0;
        size_t comma = std::string::npos;
        for (size_t i = 0; i < inner.size(); ++i) {
            if (inner[i] == '(') ++depth;
            if (inner[i] == ')') --depth;
            if (inner[i] == ',' && depth == 0 && comma == std::string::npos) comma = i;
        }
        if (comma == std::string::npos) return false;
        uint64_t a = 0, b = 0;
        if (!size_at(std::string_view(inner).substr(0, comma), total, a, nesting + 1) ||
            !size_at(std::string_view(inner).substr(comma + 1), total, b, nesting + 1))
            return false;
        out = low[1] == 'a' ? std::max(a, b) : std::min(a, b);
        return true;
    }
    char* end = nullptr;
    const double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || !std::isfinite(v) || v < 0) return false;  // strtod reads "inf" and "nan" as numbers
    const std::string unit = lower(trimmed(end));
    double mul = 0;
    if (unit == "%" && v > 100.0) return false;  // a share of the total is at most all of it
    if (unit == "%") mul = static_cast<double>(total) / 100.0;
    else if (unit.empty() || unit == "b") mul = 1;
    else if (unit == "kib") mul = 1024.0;
    else if (unit == "mib") mul = 1024.0 * 1024;
    else if (unit == "gib") mul = 1024.0 * 1024 * 1024;
    else if (unit == "tib") mul = 1024.0 * 1024 * 1024 * 1024;
    else if (unit == "kb") mul = 1e3;
    else if (unit == "mb") mul = 1e6;
    else if (unit == "gb") mul = 1e9;
    else if (unit == "tb") mul = 1e12;
    else return false;
    const double bytes = v * mul;
    if (!(bytes < 18446744073709551616.0)) return false;  // 2^64 and past it: the cast below would be undefined
    out = static_cast<uint64_t>(bytes + 0.5);
    return true;
}

bool parse_size(std::string_view text, uint64_t total, uint64_t& out) { return size_at(text, total, out, 0); }

std::string remembered_rule_text(Rule::Kind kind, const std::wstring& pattern, bool protect) {
    return std::string("\n[[rule]]\nname = \"tag\"\nmatch = { ") + kind_key(kind) + " = " + quoted(utf8(pattern)) + " }\nclass = \"" +
           (protect ? "protect" : "heavy") + "\"\n";
}

namespace {
const char* const kRememberedHeader =
    "# remembered.toml - rules added with `headroom tag ... --remember`. Written by headroom:\n"
    "# `headroom tag <target> neutral --remember` takes one out again. Read after headroom.toml.\n";

bool write_whole(const std::wstring& path, const std::string& text, DWORD disposition, DWORD access) {
    const HANDLE h = CreateFileW(path.c_str(), access, FILE_SHARE_READ, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &put, nullptr) && put == text.size();
    CloseHandle(h);
    return ok;
}
}  // namespace

bool remember_rule(Rule::Kind kind, const std::wstring& pattern, bool protect, std::string& err) {
    const std::wstring path = remembered_path();
    std::string text = file_exists(path) ? std::string() : std::string(kRememberedHeader);
    text += remembered_rule_text(kind, pattern, protect);
    if (write_whole(path, text, OPEN_ALWAYS, FILE_APPEND_DATA)) return true;
    err = utf8(path) + " cannot be written";
    return false;
}

int forget_rule(const std::wstring& pattern) {
    const std::wstring path = remembered_path();
    std::string text, why;
    if (!read_file(path, text)) return 0;
    Settings held;  // empty: only what the file holds
    std::vector<std::string> warnings;
    if (!parse_settings(text, held, warnings, why, true)) return -1;
    std::string out = kRememberedHeader;
    int removed = 0;
    for (const Rule& r : held.rules) {
        if (iequals(r.pattern, pattern))
            ++removed;
        else
            out += remembered_rule_text(r.kind, r.pattern, false);
    }
    for (const std::wstring& p : held.protect_images) {
        if (iequals(p, pattern))
            ++removed;
        else
            out += remembered_rule_text(Rule::Kind::Image, p, true);
    }
    for (const std::wstring& p : held.protect_paths) {
        if (iequals(p, pattern))
            ++removed;
        else
            out += remembered_rule_text(Rule::Kind::Path, p, true);
    }
    if (removed == 0) return 0;
    return write_whole(path, out, CREATE_ALWAYS, GENERIC_WRITE) ? removed : -1;
}

std::wstring ensure_config_file() {
    const std::wstring path = config_path();
    if (!file_exists(path)) write_whole(path, default_config_text(), CREATE_NEW, GENERIC_WRITE);
    return path;
}

std::string settings_text(const Settings& s) {
    static const char* const io_names[] = {"very_low", "low", "normal"};
    static const char* const mem_names[] = {"very_low", "low", "medium", "below_normal", "normal"};
    std::string o;
    o += "[general]\n";
    o += std::string("enabled = ") + yes_no(s.enabled) + "\n";
    o += std::string("act = ") + yes_no(s.act) + "\n";
    o += "tick_ms = " + std::to_string(s.tick_ms) + "\n";
    o += "snapshot_ms = " + std::to_string(s.snapshot_ms) + "\n";
    o += "level = " + std::to_string(s.level) + "\n";
    o += "max_level = " + std::to_string(s.max_level) + "\n";
    o += std::string("reserve = ") + (s.reserve_last ? "\"last\"" : "\"first\"") + "\n";
    o += std::string("bucket_may_control = ") + yes_no(s.bucket_may_control) + "\n";
    o += "\n[hotkeys]\n";
    o += "up = " + quoted(s.hotkey_up) + "\n";
    o += "down = " + quoted(s.hotkey_down) + "\n";
    o += "toggle = " + quoted(s.hotkey_toggle) + "\n";
    o += "blow = " + quoted(s.hotkey_blow) + "\n";
    o += "\n[ui]\n";
    o += std::string("tray = ") + yes_no(s.tray) + "\n";
    o += std::string("flyout = ") + yes_no(s.flyout) + "\n";
    o += "flyout_ms = " + std::to_string(s.flyout_ms) + "\n";
    o += "\n[protect]\n";
    o += "foreground_grace_s = " + num(s.foreground_grace_s) + "\n";
    o += "audio_grace_s = " + num(s.audio_grace_s) + "\n";
    o += "games = " + list_text(s.games) + "\n";
    o += "never_touch = " + list_text(s.never_touch) + "\n";
    o += "\n[bucket]\n";
    o += std::string("priority = \"") + (s.bucket.cls == IDLE_PRIORITY_CLASS ? "idle" : "below_normal") + "\"\n";
    o += std::string("io_priority = \"") + io_names[std::min<ULONG>(s.bucket.io, 2)] + "\"\n";
    o += std::string("memory_priority = \"") + mem_names[std::clamp<ULONG>(s.bucket.mem, 1, 5) - 1] + "\"\n";
    o += "\n[behavior]\n";
    o += "enter_cores = " + num(s.enter_cores) + "\n";
    o += "enter_seconds = " + num(s.enter_seconds) + "\n";
    o += "system_cpu_min = " + num(s.system_cpu_min) + "\n";
    o += "exit_cores = " + num(s.exit_cores) + "\n";
    o += "exit_seconds = " + num(s.exit_seconds) + "\n";
    o += "\n[away]\n";
    o += "idle_seconds = " + num(s.away_idle_s) + "\n";
    o += "\n[blow]\n";
    o += "keep = " + list_text(s.blow_keep) + "\n";
    o += "restart = " + list_text(s.blow_restart) + "\n";
    o += std::string("wsl = ") + yes_no(s.blow_wsl) + "\n";
    o += std::string("button = ") + yes_no(s.blow_button) + "\n";
    o += std::string("confirm = ") + yes_no(s.blow_confirm) + "\n";
    o += "\n[ram]\n";
    o += "margin = " + quoted(s.ram_margin) + "\n";
    o += "commit_headroom = " + quoted(s.ram_commit_headroom) + "\n";
    o += std::string("allow_kill = ") + yes_no(s.ram_allow_kill) + "\n";
    o += "gate_wait_s = " + std::to_string(s.ram_gate_wait_s) + "\n";
    o += "\n[vram]\n";
    o += "margin = " + quoted(s.vram_margin) + "\n";
    o += "\n[disk]\n";
    o += "warn_free = " + quoted(s.disk_warn_free) + "\n";
    o += "critical_free = " + quoted(s.disk_critical_free) + "\n";
    o += "volumes = " + list_text(s.disk_volumes) + "\n";
    for (const Rule& r : s.rules) {
        o += "\n[[rule]]\n";
        o += "name = " + quoted(r.name) + "\n";
        o += std::string("match = { ") + kind_key(r.kind) + " = " + quoted(utf8(r.pattern)) + " }\n";
        o += "class = \"heavy\"\n";
    }
    for (const std::wstring& p : s.protect_images) o += "\n[[rule]]\nmatch = { image = " + quoted(utf8(p)) + " }\nclass = \"protect\"\n";
    for (const std::wstring& p : s.protect_paths) o += "\n[[rule]]\nmatch = { path = " + quoted(utf8(p)) + " }\nclass = \"protect\"\n";
    return o;
}

std::string default_config_text() {
    return R"cfg(# headroom.toml - the config for headroom, the foreground-first resource governor.
#
# Everything here is optional: a missing key keeps the value shown. The daemon reads this file
# when it starts and again whenever it changes. A file it cannot parse is refused as a whole,
# with the line number in `headroom log`, and the daemon keeps the settings it had.
# `headroom config` prints the settings in force; `headroom config --check` validates this file.

[general]
enabled   = true         # the governor on or off at first start; `headroom toggle` changes it after that
act       = false        # also demote what headroom did not start: harness tool trees and heavy
                         # background work (D42). The same as starting the daemon with --act.
tick_ms   = 500
snapshot_ms = 1000       # the full process snapshot (D25)
level     = 2            # physical cores kept for you, at first start; the knob changes it after that
max_level = 4
reserve   = "first"      # which cores are kept away from the bucket: "first" or "last" (D38)
bucket_may_control = false   # may a process inside the bucket turn the knob or the governor off (D45)

[hotkeys]                # "none" leaves one unbound. The keyboard's software maps the knob onto these.
up     = "Ctrl+Alt+VolumeUp"
down   = "Ctrl+Alt+VolumeDown"
toggle = "Ctrl+Alt+VolumeMute"
blow   = "none"          # the emergency blow. Bind it yourself, for example "Ctrl+Alt+Shift+Backspace":
                         # modifiers (Ctrl, Alt, Shift, Win) and one key (a letter, a digit, F1 to F24,
                         # Backspace, Delete, Escape, Tab, Enter, Space, Pause, Insert, Home, End, the arrows).

[ui]
tray      = true
flyout    = true
flyout_ms = 1500

[protect]
foreground_grace_s = 3
audio_grace_s      = 5
games       = []         # images that are never demoted
# Processes of other users and other sessions are never touched in any case (D16): System, csrss,
# lsass, services, dwm, audiodg, MsMpEng, vmmem* and the rest need no entry. This list is for what
# runs as you, in your session.
never_touch = [
  "explorer.exe", "sihost.exe", "ctfmon.exe", "ShellHost.exe", "ShellExperienceHost.exe",
  "StartMenuExperienceHost.exe", "SearchHost.exe", "TextInputHost.exe", "RuntimeBroker.exe",
  "ApplicationFrameHost.exe", "svchost.exe", "dllhost.exe", "taskhostw.exe",
  "backgroundTaskHost.exe", "SecurityHealthHost.exe", "WindowsTerminal.exe", "Taskmgr.exe",
  "OpenConsole.exe", "conhost.exe",   # except as a member of a tree job (D27)
  "headroom.exe",
]

[bucket]                 # set per process and only ever lowered (D23)
priority        = "below_normal"   # or "idle"
io_priority     = "low"            # "very_low", "low", "normal"
memory_priority = "low"            # "very_low", "low", "medium", "below_normal", "normal"

[behavior]               # the catch-all: a tree nobody named that works hard while the machine is busy
enter_cores    = 2.0     # core-equivalents, averaged over enter_seconds
enter_seconds  = 3
system_cpu_min = 0.70
exit_cores     = 0.5
exit_seconds   = 15

[away]
idle_seconds = 180       # no input for this long, and no audio: the fence drops to level 0

[blow]                   # the emergency blow: everything in your session ended at once (D52).
                         # `headroom blow --list` shows what would go; it ends nothing.
keep = [                 # your exemption list: programs that survive it. Empty it to keep nothing.
  '*\WindowsApps\Claude_*\app\Claude.exe',   # the Claude desktop app ...
  '*\claude-code\*\claude.exe',              # ... and its sessions; what they started is ended either way
]                        # The desktop itself and headroom always survive: that list is not yours to clear.
restart = []             # what is opened again afterwards, as a double-click would: programs or shortcuts,
                         # by full path. Empty: nothing, you get a bare desktop.
wsl     = true           # WSL is shut down with it
button  = true           # show the EMERGENCY BLOW button in the tray's panel and menu
confirm = true           # ask once before it fires

# Rules. Any [[rule]] in this file replaces the built-in ones, which are the three below.
# match takes image, path, ancestor_path or command_line, each a name or a pattern with * and ?,
# or a list of them. class is "heavy" (into the bucket) or "protect" (never demoted; image or path).

[[rule]]                 # long-lived build drivers
name  = "build driver"
match = { image = ["msbuild.exe", "ninja.exe", "cargo.exe", "make.exe"] }
class = "heavy"

[[rule]]
name  = "encoder"
match = { image = "ffmpeg.exe" }
class = "heavy"

[[rule]]                 # everything a coding-harness session launches (D40)
name  = "claude code session"
match = { ancestor_path = '*\claude-code\*\claude.exe' }   # a path pattern, never a bare name (D18)
class = "heavy"

[ram]                    # stage 2
margin          = "max(4GiB, 12.5%)"
commit_headroom = "10%"
allow_kill      = false
gate_wait_s     = 600    # while memory is short a `headroom run` waits this long, then starts anyway; 0: it never waits

[vram]                   # stage 3
margin = "1.5GiB"

[disk]                   # stage 2
warn_free     = "15GiB"  # absolute: every volume on the first machine was under 7% free (D29)
critical_free = "5GiB"
volumes       = []       # empty: the system volume and the volume TEMP is on (D58)
)cfg";
}

int cmd_config(int argc, char** argv) {
    const std::string a = argc >= 3 ? argv[2] : "";
    if (a == "--path") {
        std::printf("%s\n", utf8(config_path()).c_str());
        return 0;
    }
    if (a == "--defaults") {
        std::fputs(default_config_text().c_str(), stdout);
        return 0;
    }
    if (a == "--init") {
        const std::wstring path = config_path();
        const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "headroom config: %s %s\n", utf8(path).c_str(),
                         GetLastError() == ERROR_FILE_EXISTS ? "already exists; it is left as it is" : "cannot be created");
            return 1;
        }
        const std::string text = default_config_text();
        DWORD put = 0;
        const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &put, nullptr) && put == text.size();
        CloseHandle(h);
        std::printf("%s %s\n", ok ? "wrote" : "could not write", utf8(path).c_str());
        return ok ? 0 : 1;
    }
    if (a == "--check") {
        const std::wstring path = argc >= 4 ? wide(argv[3]) : config_path();
        std::string text, err;
        std::vector<std::string> warnings;
        Settings s = default_settings();
        if (!read_file(path, text)) {
            std::fprintf(stderr, "headroom config: %s cannot be read\n", utf8(path).c_str());
            return 1;
        }
        const bool ok = parse_settings(text, s, warnings, err);
        for (const std::string& w : warnings) std::printf("warning: %s\n", w.c_str());
        if (!ok) {
            std::printf("refused: %s\n", err.c_str());
            return 1;
        }
        std::printf("ok: %s, %zu rule(s), %zu warning(s)\n", utf8(path).c_str(), s.rules.size(), warnings.size());
        return 0;
    }
    if (!a.empty()) {
        std::fputs("usage: headroom config [--path | --defaults | --init | --check [FILE]]\n"
                   "  With no argument: the settings in force, as config text.\n", stderr);
        return 1;
    }
    Settings s;
    std::vector<std::string> warnings;
    std::string err;
    const bool ok = load_settings(s, warnings, err);
    const std::wstring path = config_path();
    std::printf("# %s%s\n", utf8(path).c_str(), file_exists(path) ? "" : " (not there: these are the defaults)");
    if (file_exists(remembered_path())) std::printf("# and the remembered rules in %s\n", utf8(remembered_path()).c_str());
    if (!ok) std::printf("# REFUSED: %s\n# the defaults are shown\n", err.c_str());
    for (const std::string& w : warnings) std::printf("# warning: %s\n", w.c_str());
    std::printf("\n%s", settings_text(s).c_str());
    return ok ? 0 : 1;
}

void selftest_config(Checks& c) {
    std::vector<std::string> warnings;
    std::string err;

    Settings from_text = default_settings();
    from_text.rules.clear();  // the text must supply them
    const bool parsed = parse_settings(default_config_text(), from_text, warnings, err);
    check(c, parsed && warnings.empty() && settings_text(from_text) == settings_text(default_settings()),
          "config: the default config text parses, without a warning, to exactly the built-in defaults");

    Settings round = default_settings();
    round.rules.clear();
    check(c, parse_settings(settings_text(default_settings()), round, warnings, err) &&
                 settings_text(round) == settings_text(default_settings()),
          "config: the settings printed as text read back the same");

    const char* changed =
        "[general]\nlevel = 3   # a comment\nreserve = \"last\"\nact = true\n"
        "[hotkeys]\nup = \"F22\"\ndown = 'Ctrl+Shift+F23'\ntoggle = \"none\"\n"
        "[protect]\ngames = [\n  \"game.exe\",   # one\n  'other.exe',\n]\n"
        "[behavior]\nenter_cores = 4\nexit_cores = 1.5\n"
        "[[rule]]\nname = \"mine\"\nmatch = { image = [\"a.exe\", \"b.exe\"] }\n"
        "[[rule]]\nmatch = { path = 'C:\\tools\\*\\keep.exe' }\nclass = \"protect\"\n";
    Settings s = default_settings();
    warnings.clear();
    const bool ok = parse_settings(changed, s, warnings, err);
    check(c, ok && s.level == 3 && s.reserve_last && s.act && s.hotkey_up == "F22" && s.hotkey_toggle == "none" &&
                 s.games.size() == 2 && s.enter_cores == 4.0 && s.exit_cores == 1.5,
          "config: keys, comments, both kinds of quotes and a list over several lines are read");
    check(c, ok && s.rules.size() == 2 && s.rules[0].name == "mine" && s.rules[1].pattern == L"b.exe" &&
                 s.protect_paths.size() == 1 && s.protect_paths[0] == L"C:\\tools\\*\\keep.exe",
          "config: a [[rule]] in the file replaces the built-in rules; a protect rule keeps its path as written");
    const Config cc = classifier_config(s);
    check(c, std::find(cc.never_touch.begin(), cc.never_touch.end(), L"game.exe") != cc.never_touch.end() &&
                 cc.protect_paths.size() == 1 && cc.enter_cores == 4.0 && cc.rules.size() == 2,
          "config: the classifier gets the thresholds, the rules, and games among the never-touch names");

    Settings bad = default_settings();
    err.clear();
    const bool syntax = parse_settings("[general]\nlevel = 2\nreserve = first\n", bad, warnings, err);
    check(c, !syntax && err.rfind("line 3:", 0) == 0, "config: text without quotes is refused, with its line number");
    err.clear();
    bad = default_settings();
    check(c, !parse_settings("[general]\ntick_ms = 50\n", bad, warnings, err) && err.find("from 100 to 5000") != std::string::npos,
          "config: a value out of range is refused, with the range");
    err.clear();
    bad = default_settings();
    check(c, !parse_settings("[behavior]\nenter_cores = 1\nexit_cores = 2\n", bad, warnings, err),
          "config: exit_cores at or above enter_cores is refused (no flapping)");
    err.clear();
    bad = default_settings();
    const std::string brackets = "[protect]\ngames = " + std::string(20000, '[') + "\n";
    check(c, !parse_settings(brackets, bad, warnings, err) && err.find("nested") != std::string::npos,
          "config: a value nested twenty thousand deep is refused with its line, not followed down the stack");
    warnings.clear();
    err.clear();
    Settings typo = default_settings();
    check(c, parse_settings("[general]\nlevl = 3\n[nonsense]\nx = 1\n", typo, warnings, err) && warnings.size() == 2 && typo.level == 2,
          "config: an unknown key or table is a warning, and nothing changes");

    Settings rem = default_settings();
    const size_t before = rem.rules.size();
    warnings.clear();
    const std::string remembered = remembered_rule_text(Rule::Kind::Path, L"C:\\x\\it's.exe", false) +
                                   remembered_rule_text(Rule::Kind::Image, L"quiet.exe", true) + "[general]\nlevel = 4\n";
    check(c, parse_settings(remembered, rem, warnings, err, true) && rem.rules.size() == before + 1 &&
                 rem.rules.back().pattern == L"C:\\x\\it's.exe" && rem.protect_images.size() == 1 && rem.level == 2 &&
                 warnings.size() == 1,
          "config: remembered rules are added to the others, and nothing else in that file is taken");

    uint64_t v = 0;
    const uint64_t gib = 1ull << 30;
    check(c, parse_size("max(4GiB, 12.5%)", 64 * gib, v) && v == 8 * gib && parse_size("max(4GiB, 12.5%)", 16 * gib, v) &&
                 v == 4 * gib && parse_size("15GiB", 0, v) && v == 15 * gib && parse_size("10%", 1000, v) && v == 100 &&
                 parse_size(" 1.5 gib ", 0, v) && v == 3 * gib / 2 && !parse_size("lots", 0, v) && !parse_size("max(1GiB)", 0, v),
          "config: sizes: GiB, a share of the total, max(a, b); nonsense is refused");
    std::string deep;
    for (int i = 0; i < 20; ++i) deep += "max(";
    deep += "1GiB";
    for (int i = 0; i < 20; ++i) deep += ",1GiB)";
    check(c, !parse_size("inf", 0, v) && !parse_size("nan", 0, v) && !parse_size("infinity%", 100, v) && !parse_size("1e400", 0, v) &&
                 !parse_size("-1GiB", 0, v) && !parse_size("101%", 1000, v) && parse_size("100%", 1000, v) && v == 1000 &&
                 !parse_size("1e30GiB", 0, v) && !parse_size("17179869184GiB", 0, v) && !parse_size("16777216TiB", 0, v) &&
                 parse_size("max(max(1GiB, 2GiB), 3GiB)", 0, v) && v == 3 * gib && !parse_size(deep, 0, v),
          "config: sizes: inf, nan, a negative, more than 100%, 2^64 bytes or more, and deep nesting are refused");

    Hotkey hk;
    check(c, parse_hotkey("Ctrl+Alt+VolumeUp", hk) && hk.mods == (MOD_CONTROL | MOD_ALT) && hk.vk == VK_VOLUME_UP &&
                 parse_hotkey("f22", hk) && hk.mods == 0 && hk.vk == VK_F22 && parse_hotkey("none", hk) && hk.vk == 0 &&
                 parse_hotkey("Win+Shift+H", hk) && hk.vk == 'H' && !parse_hotkey("Ctrl+", hk) && !parse_hotkey("Ctrl+Alt", hk) &&
                 !parse_hotkey("Ctrl+Bogus", hk) && !parse_hotkey("A+B", hk),
          "config: hotkeys: modifiers and a key, a bare key, none; a missing or unknown key is refused");

    Settings blow_cfg = default_settings();
    warnings.clear();
    err.clear();
    check(c, parse_settings("[hotkeys]\nblow = \"Ctrl+Alt+Shift+Backspace\"\n[blow]\nkeep = []\nrestart = ['C:\\tools\\notes.lnk']\nbutton = false\n",
                            blow_cfg, warnings, err) &&
                 warnings.empty() && parse_hotkey(blow_cfg.hotkey_blow, hk) && hk.vk == VK_BACK &&
                 hk.mods == (MOD_CONTROL | MOD_ALT | MOD_SHIFT) && blow_cfg.blow_keep.empty() && blow_cfg.blow_restart.size() == 1 &&
                 !blow_cfg.blow_button && blow_cfg.blow_confirm && default_settings().hotkey_blow == "none",
          "config: the emergency blow's settings: a hotkey the user binds (unbound to begin with), a keep list that can be emptied, "
          "a restart list, the button");
}

}  // namespace headroom
