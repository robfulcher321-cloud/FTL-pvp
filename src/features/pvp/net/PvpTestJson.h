#pragma once

// FTL PvP test interface: the JSON it speaks (one object per line).
//
// Small on purpose and without any dependency (no FTL headers, no library),
// so it is compiled and tested outside the game (pvp/tests/testapi_test.sh).
//   pvp::JVal   a parsed value; JVal::Parse(text, out, &err)
//   pvp::JOut   builds one JSON text; commas and escaping are its business

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace pvp
{

struct JVal
{
    enum Type { Null, Bool, Num, Str, Arr, Obj };
    Type t = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<JVal> a;
    std::vector<std::pair<std::string, JVal>> o;

    const JVal *Get(const char *key) const
    {
        if (t != Obj) return nullptr;
        for (const auto &kv : o) if (kv.first == key) return &kv.second;
        return nullptr;
    }
    bool Has(const char *key) const { const JVal *v = Get(key); return v && v->t != Null; }
    // A number, or a string holding one ("3"), or a boolean; anything else is the default.
    double NumOr(const char *key, double def) const
    {
        const JVal *v = Get(key);
        if (!v) return def;
        if (v->t == Num) return v->n;
        if (v->t == Bool) return v->b ? 1.0 : 0.0;
        if (v->t == Str && !v->s.empty())
        {
            char *end = nullptr;
            double d = std::strtod(v->s.c_str(), &end);
            if (end && *end == 0) return d;
        }
        return def;
    }
    int IntOr(const char *key, int def) const
    {
        double d = NumOr(key, (double)def);
        if (!(d > -2.0e9 && d < 2.0e9)) return def;
        return (int)std::lround(d);
    }
    bool BoolOr(const char *key, bool def) const
    {
        const JVal *v = Get(key);
        if (!v) return def;
        if (v->t == Bool) return v->b;
        if (v->t == Num) return v->n != 0.0;
        if (v->t == Str) return v->s == "1" || v->s == "true" || v->s == "on" || v->s == "yes";
        return def;
    }
    std::string StrOr(const char *key, const std::string &def) const
    {
        const JVal *v = Get(key);
        if (!v) return def;
        if (v->t == Str) return v->s;
        if (v->t == Num)
        {
            char buf[40];
            if (v->n == std::floor(v->n) && std::fabs(v->n) < 1e15) std::snprintf(buf, sizeof(buf), "%.0f", v->n);
            else std::snprintf(buf, sizeof(buf), "%.9g", v->n);
            return buf;
        }
        if (v->t == Bool) return v->b ? "true" : "false";
        return def;
    }

    static bool Parse(const std::string &text, JVal &out, std::string *err = nullptr)
    {
        Parser p{text.data(), text.data() + text.size(), text.data(), std::string()};
        p.Ws();
        if (!p.Value(out, 0) || (p.Ws(), p.at != p.end))
        {
            if (err) *err = (p.why.empty() ? std::string("unexpected text") : p.why) + " at character " + std::to_string((int)(p.at - p.begin));
            return false;
        }
        return true;
    }

private:
    struct Parser
    {
        const char *at, *end, *begin;
        std::string why;
        void Ws() { while (at < end && (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n')) ++at; }
        bool Fail(const char *w) { if (why.empty()) why = w; return false; }
        bool Lit(const char *word)
        {
            size_t n = std::strlen(word);
            if ((size_t)(end - at) < n || std::memcmp(at, word, n) != 0) return Fail("unknown word");
            at += n;
            return true;
        }
        static void Utf8(std::string &s, unsigned cp)
        {
            if (cp < 0x80) s += (char)cp;
            else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
            else if (cp < 0x10000) { s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
            else { s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 0x3F)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
        }
        bool Hex4(unsigned &v)
        {
            if (end - at < 4) return Fail("short \\u escape");
            v = 0;
            for (int i = 0; i < 4; ++i)
            {
                char c = *at++;
                v <<= 4;
                if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
                else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
                else return Fail("bad \\u escape");
            }
            return true;
        }
        bool String(std::string &s)
        {
            if (at >= end || *at != '"') return Fail("expected a string");
            ++at;
            while (at < end)
            {
                char c = *at++;
                if (c == '"') return true;
                if ((unsigned char)c < 0x20) return Fail("control character in a string");
                if (c != '\\') { s += c; continue; }
                if (at >= end) break;
                char e = *at++;
                switch (e)
                {
                case '"': s += '"'; break;
                case '\\': s += '\\'; break;
                case '/': s += '/'; break;
                case 'b': s += '\b'; break;
                case 'f': s += '\f'; break;
                case 'n': s += '\n'; break;
                case 'r': s += '\r'; break;
                case 't': s += '\t'; break;
                case 'u':
                {
                    unsigned cp = 0;
                    if (!Hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && end - at >= 6 && at[0] == '\\' && at[1] == 'u')
                    {
                        at += 2;
                        unsigned lo = 0;
                        if (!Hex4(lo)) return false;
                        if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else cp = 0xFFFD;
                    }
                    else if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;
                    Utf8(s, cp);
                    break;
                }
                default: return Fail("bad escape");
                }
            }
            return Fail("string without an end");
        }
        bool Value(JVal &v, int depth)
        {
            if (depth > 32) return Fail("nested too deep");
            if (at >= end) return Fail("unexpected end");
            char c = *at;
            if (c == '{')
            {
                ++at;
                v.t = Obj;
                Ws();
                if (at < end && *at == '}') { ++at; return true; }
                for (;;)
                {
                    Ws();
                    std::string key;
                    if (!String(key)) return false;
                    Ws();
                    if (at >= end || *at != ':') return Fail("expected ':'");
                    ++at;
                    Ws();
                    v.o.emplace_back(key, JVal());
                    if (!Value(v.o.back().second, depth + 1)) return false;
                    Ws();
                    if (at < end && *at == ',') { ++at; continue; }
                    if (at < end && *at == '}') { ++at; return true; }
                    return Fail("expected ',' or '}'");
                }
            }
            if (c == '[')
            {
                ++at;
                v.t = Arr;
                Ws();
                if (at < end && *at == ']') { ++at; return true; }
                for (;;)
                {
                    Ws();
                    v.a.emplace_back();
                    if (!Value(v.a.back(), depth + 1)) return false;
                    Ws();
                    if (at < end && *at == ',') { ++at; continue; }
                    if (at < end && *at == ']') { ++at; return true; }
                    return Fail("expected ',' or ']'");
                }
            }
            if (c == '"') { v.t = Str; return String(v.s); }
            if (c == 't') { v.t = Bool; v.b = true; return Lit("true"); }
            if (c == 'f') { v.t = Bool; v.b = false; return Lit("false"); }
            if (c == 'n') { v.t = Null; return Lit("null"); }
            if (c == '-' || (c >= '0' && c <= '9'))
            {
                const char *start = at;
                if (*at == '-') ++at;
                while (at < end && ((*at >= '0' && *at <= '9') || *at == '.' || *at == 'e' || *at == 'E' || *at == '+' || *at == '-')) ++at;
                std::string num(start, at);
                char *stop = nullptr;
                v.n = std::strtod(num.c_str(), &stop);
                if (!stop || *stop != 0 || num == "-") return Fail("bad number");
                v.t = Num;
                return true;
            }
            return Fail("unexpected character");
        }
    };
};

// Writer. Usage: JOut j; j.Obj(); j.K("a").I(1); j.K("list").Arr(); j.I(2); j.End(); j.End(); j.Text()
class JOut
{
public:
    JOut &Obj() { Sep(); out += '{'; first.push_back(true); return *this; }
    JOut &Arr() { Sep(); out += '['; first.push_back(true); return *this; }
    JOut &End(char close) { out += close; if (!first.empty()) first.pop_back(); return *this; }
    JOut &EndObj() { return End('}'); }
    JOut &EndArr() { return End(']'); }
    JOut &K(const char *key) { Sep(); Quote(key, std::strlen(key)); out += ':'; afterKey = true; return *this; }
    JOut &K(const std::string &key) { Sep(); Quote(key.data(), key.size()); out += ':'; afterKey = true; return *this; }
    JOut &S(const std::string &v) { Sep(); Quote(v.data(), v.size()); return *this; }
    JOut &S(const char *v) { Sep(); Quote(v ? v : "", v ? std::strlen(v) : 0); return *this; }
    JOut &I(long long v) { Sep(); out += std::to_string(v); return *this; }
    JOut &B(bool v) { Sep(); out += v ? "true" : "false"; return *this; }
    JOut &Nul() { Sep(); out += "null"; return *this; }
    // Floats: 3 decimals are plenty for positions, timers and health.
    JOut &F(double v)
    {
        Sep();
        if (!(v == v) || v > 1e15 || v < -1e15) { out += "null"; return *this; }
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%.3f", v);
        // trim trailing zeros
        size_t n = std::strlen(buf);
        while (n > 1 && buf[n - 1] == '0') --n;
        if (n > 1 && buf[n - 1] == '.') --n;
        if (n == 2 && buf[0] == '-' && buf[1] == '0') { buf[0] = '0'; n = 1; }
        out.append(buf, n);
        return *this;
    }
    // Already-encoded JSON (from another JOut).
    JOut &Raw(const std::string &json) { Sep(); out += json; return *this; }
    const std::string &Text() const { return out; }
    bool Balanced() const { return first.empty(); }

private:
    void Sep()
    {
        if (afterKey) { afterKey = false; return; }
        if (!first.empty())
        {
            if (!first.back()) out += ',';
            first.back() = false;
        }
    }
    void Quote(const char *p, size_t n)
    {
        out += '"';
        for (size_t i = 0; i < n; ++i)
        {
            unsigned char c = (unsigned char)p[i];
            switch (c)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c == 0x7f)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                }
                else if (c >= 0x80)
                {
                    // Names in the game data are not always valid UTF-8 (Windows-1252
                    // slips in). A line of the protocol must always be valid JSON, so
                    // a byte that isn't part of a well-formed sequence is written as
                    // the Latin-1 character of that number.
                    size_t len = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
                    bool ok = len != 0 && i + len <= n;
                    for (size_t k = 1; ok && k < len; ++k) ok = ((unsigned char)p[i + k] & 0xC0) == 0x80;
                    if (ok) { out.append(p + i, len); i += len - 1; }
                    else
                    {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    }
                }
                else out += (char)c;
            }
        }
        out += '"';
    }
    std::string out;
    std::vector<bool> first;
    bool afterKey = false;
};

} // namespace pvp
