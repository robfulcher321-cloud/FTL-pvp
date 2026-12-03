// FTL PvP - the in-game updater (Robert, 2026-12-04: "start FTL normally -> PvP or Solo? -> PvP checks GitHub ->
// update available, download? -> it downloads, checks it and restarts FTL"). It replaces the launcher script's update
// step; the first-time installer stays as it is.
//
// When: right after "PvP or Solo?" (PvpModeDialog.cpp) says PvP, still before FTL opens its window (PvpHooks.cpp,
// CApp::OnInit). Never in a Solo run, never in a copy a test harness drives (test_api=1), never when
// pvp_channel.txt says "latest" (a tester following the unsigned builds of every push) or FTL_PVP_NO_UPDATE is set.
//
// What it trusts: exactly what the launcher trusts (pvp/release/pvp_common.ps1). The GitHub release "pvp-stable"
// holds manifest.json, manifest.sig (RSA-3072 PKCS#1 v1.5 over SHA-256 of manifest.json's exact bytes, big-endian,
// base64) and Hyperspace.dll. The private key only exists on Robert's PC; the public half is built in below. Nothing
// is installed unless the manifest's signature verifies and the downloaded DLL has the SHA-256 the manifest names.
// A manifest with a lower serial than the last one installed here (pvp_stable_serial.txt) is refused.
//
// Installing: Windows lets a running DLL be renamed but not overwritten, so Hyperspace.dll (this DLL, loaded) is
// renamed to Hyperspace.dll.previous, the new one is moved into its place, and FTL is started again with the same
// command line (FTL_PVP_MODE=pvp, so "PvP or Solo?" isn't asked twice) and this process ends. If the second move
// fails, the first is undone.
//
// Nothing here is fatal: no network, a GitHub hiccup, a bad signature - the game starts with the build it has
// (a bad signature is also said in a message box, since it means someone tampered with the release).
//
// Test hook, test_api=1 only: a file pvp_update_test.txt saying "check" runs the check without asking and logs the
// result; "download" also downloads and verifies the DLL (to pvp_update_test.dll), but installs nothing.

#include "PvpUpdater.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#endif

void hs_log_file(const char *str...);

namespace pvpupd
{
    // ---------------------------------------------------------------- a small JSON reader (the GitHub API's
    // answer and manifest.json, written by PowerShell's ConvertTo-Json: objects, arrays, strings, numbers, literals)
    struct Json
    {
        enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
        bool b = false;
        double n = 0.0;
        std::string s;
        std::vector<Json> a;
        std::vector<std::pair<std::string, Json>> o;

        const Json *Get(const std::string &key) const
        {
            if (kind != Obj) return nullptr;
            for (const auto &kv : o) if (kv.first == key) return &kv.second;
            return nullptr;
        }
        std::string StrOr(const std::string &key, const std::string &def = "") const
        {
            const Json *j = Get(key);
            return j && j->kind == Str ? j->s : def;
        }
        double NumOr(const std::string &key, double def = 0.0) const
        {
            const Json *j = Get(key);
            return j && j->kind == Num ? j->n : def;
        }
    };

    class JsonParser
    {
    public:
        explicit JsonParser(const std::string &t) : t_(t) {}
        bool Parse(Json &out)
        {
            if (!Value(out, 0)) return false;
            Ws();
            return p_ == t_.size();
        }

    private:
        const std::string &t_;
        size_t p_ = 0;

        void Ws() { while (p_ < t_.size() && (t_[p_] == ' ' || t_[p_] == '\t' || t_[p_] == '\r' || t_[p_] == '\n')) ++p_; }
        bool Lit(const char *w)
        {
            size_t n = std::strlen(w);
            if (t_.compare(p_, n, w) != 0) return false;
            p_ += n;
            return true;
        }
        static void Utf8(std::string &s, unsigned c)
        {
            if (c < 0x80) s += (char)c;
            else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 0x3F)); }
            else { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
        }
        bool String(std::string &s)
        {
            if (p_ >= t_.size() || t_[p_] != '"') return false;
            ++p_;
            while (p_ < t_.size())
            {
                char c = t_[p_++];
                if (c == '"') return true;
                if (c != '\\') { s += c; continue; }
                if (p_ >= t_.size()) return false;
                char e = t_[p_++];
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
                    if (p_ + 4 > t_.size()) return false;
                    unsigned c4 = (unsigned)std::strtoul(t_.substr(p_, 4).c_str(), nullptr, 16);
                    p_ += 4;
                    Utf8(s, c4); // (surrogate pairs come out as two 3-byte sequences: only ever text we don't use)
                    break;
                }
                default: return false;
                }
            }
            return false;
        }
        bool Value(Json &v, int depth)
        {
            if (depth > 64) return false;
            Ws();
            if (p_ >= t_.size()) return false;
            char c = t_[p_];
            if (c == '{')
            {
                v.kind = Json::Obj;
                ++p_;
                Ws();
                if (p_ < t_.size() && t_[p_] == '}') { ++p_; return true; }
                for (;;)
                {
                    Ws();
                    std::string key;
                    if (!String(key)) return false;
                    Ws();
                    if (p_ >= t_.size() || t_[p_] != ':') return false;
                    ++p_;
                    v.o.emplace_back(key, Json());
                    if (!Value(v.o.back().second, depth + 1)) return false;
                    Ws();
                    if (p_ < t_.size() && t_[p_] == ',') { ++p_; continue; }
                    if (p_ < t_.size() && t_[p_] == '}') { ++p_; return true; }
                    return false;
                }
            }
            if (c == '[')
            {
                v.kind = Json::Arr;
                ++p_;
                Ws();
                if (p_ < t_.size() && t_[p_] == ']') { ++p_; return true; }
                for (;;)
                {
                    v.a.emplace_back();
                    if (!Value(v.a.back(), depth + 1)) return false;
                    Ws();
                    if (p_ < t_.size() && t_[p_] == ',') { ++p_; continue; }
                    if (p_ < t_.size() && t_[p_] == ']') { ++p_; return true; }
                    return false;
                }
            }
            if (c == '"') { v.kind = Json::Str; return String(v.s); }
            if (Lit("true")) { v.kind = Json::Bool; v.b = true; return true; }
            if (Lit("false")) { v.kind = Json::Bool; v.b = false; return true; }
            if (Lit("null")) { v.kind = Json::Null; return true; }
            if (c == '-' || (c >= '0' && c <= '9'))
            {
                const char *start = t_.c_str() + p_;
                char *end = nullptr;
                v.kind = Json::Num;
                v.n = std::strtod(start, &end);
                if (end == start) return false;
                p_ += (size_t)(end - start);
                return true;
            }
            return false;
        }
    };

    bool ParseJson(const std::string &text, Json &out)
    {
        std::string t = text;
        if (t.size() >= 3 && (uint8_t)t[0] == 0xEF && (uint8_t)t[1] == 0xBB && (uint8_t)t[2] == 0xBF) t.erase(0, 3); // a UTF-8 BOM
        JsonParser p(t);
        return p.Parse(out);
    }

    std::vector<uint8_t> Base64(const std::string &in)
    {
        std::vector<uint8_t> out;
        uint32_t acc = 0;
        int bits = 0;
        for (char c : in)
        {
            int v;
            if (c >= 'A' && c <= 'Z') v = c - 'A';
            else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
            else if (c >= '0' && c <= '9') v = c - '0' + 52;
            else if (c == '+') v = 62;
            else if (c == '/') v = 63;
            else continue; // '=', whitespace
            acc = (acc << 6) | (uint32_t)v;
            bits += 6;
            if (bits >= 8)
            {
                bits -= 8;
                out.push_back((uint8_t)((acc >> bits) & 0xFF));
            }
        }
        return out;
    }

    std::string Lower(std::string s)
    {
        for (auto &c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }

    std::string FirstWord(const std::string &path)
    {
        std::ifstream in(path);
        std::string w;
        if (in) in >> w;
        return Lower(w);
    }

    std::string ReadTrimmed(const std::string &path)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) return "";
        std::stringstream ss;
        ss << in.rdbuf();
        std::string s = ss.str();
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
        size_t i = 0;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || (uint8_t)s[i] == 0xEF || (uint8_t)s[i] == 0xBB || (uint8_t)s[i] == 0xBF)) ++i;
        return s.substr(i);
    }

    void WriteText(const std::string &path, const std::string &text)
    {
        if (FILE *f = std::fopen(path.c_str(), "wb"))
        {
            std::fputs(text.c_str(), f);
            std::fclose(f);
        }
    }

    // What the signed manifest says (only the parts used here).
    struct Manifest
    {
        std::string build;
        int64_t serial = 0;
        std::string dllSha;   // lower-case hex
        int64_t dllSize = 0;
        int64_t datSize = -1; // ftl.dat's size, when listed
    };

    bool ReadManifest(const std::string &text, Manifest &m, std::string &why)
    {
        Json j;
        if (!ParseJson(text, j) || j.kind != Json::Obj) { why = "manifest.json is not JSON"; return false; }
        m.build = j.StrOr("build");
        m.serial = (int64_t)j.NumOr("serial", 0);
        const Json *files = j.Get("files");
        const Json *dll = files ? files->Get("Hyperspace.dll") : nullptr;
        if (!dll) { why = "manifest.json lists no Hyperspace.dll"; return false; }
        m.dllSha = Lower(dll->StrOr("sha256"));
        m.dllSize = (int64_t)dll->NumOr("size", 0);
        if (const Json *dat = files->Get("ftl.dat")) m.datSize = (int64_t)dat->NumOr("size", -1);
        if (m.dllSha.size() != 64 || m.build.empty()) { why = "manifest.json is missing the build or the DLL's hash"; return false; }
        return true;
    }

    // The public half of Robert's release key (pvp/release/pvp_common.ps1, $PvpStablePublicKey).
    const char *KEY_MODULUS =
        "v5CnsxeFf4JLhIcHab6Tk4M8sMVEgucdV/+A4EB/khQMACmXZ792S1Nza11U7KrvL5wf0Llbu3D53XecGzWQOd22imUUfSoCd9vS9Pdh/Yi2TyyVZHNt"
        "xzespp413DfJ64V2UKRrQHdS/1mnK3H/UIzS6mudbj+QkFNv0pgw06JMWlHWHmLg9Adtv6q5+n5WQKLKawOFG5rCFujt68MnSWTLndtJf3mnTQ1dUVsa"
        "351EesAFFqTQUyO5kYHNFB95d6+HgIAb05ibv/blZJapKP2alGb4sNV8TxQH7/yxyC3Qpi/bKq6O9MJpce264ipi7eS+TbGSzXabImE5V2/gtMr3HTP8"
        "A2U1ejv+NtfZQKMJ5zt8IXbkRDztek9UOqGr955oS7lvxGcLsgalT86uNZ9ZuKXgRoL/VLepw1PcrBeTw8oQlJTFhVT63WBcpdAsHgzD+s1AK8GNPRWF"
        "ZgL1op7SVt7V9wLpZoAKAoWMKmiwBZ1ZY30+RY6SoowySmuV";
    const char *KEY_EXPONENT = "AQAB";

    const char *REPO = "robfulcher321-cloud/FTL-pvp";
    const char *TAG = "pvp-stable";
}

#ifdef _WIN32
namespace
{
    using namespace pvpupd;

    void Log(const std::string &s) { hs_log_file("PvP updater: %s\n", s.c_str()); }

    std::wstring Wide(const std::string &s)
    {
        if (s.empty()) return std::wstring();
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
        return w;
    }

    // ---------------------------------------------------------------- a little "Downloading..." window
    // (no FTL window exists yet; the message queue is pumped from the download loop)
    struct Progress
    {
        HWND wnd = nullptr, text = nullptr;
        void Open(const std::wstring &title)
        {
            int w = 380, h = 90;
            int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2, y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
            wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", title.c_str(), WS_POPUP | WS_CAPTION | WS_VISIBLE,
                                  x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!wnd) return;
            RECT r;
            GetClientRect(wnd, &r);
            text = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_CENTER, 8, (r.bottom - 20) / 2, r.right - 16, 20, wnd, nullptr,
                                   GetModuleHandleW(nullptr), nullptr);
            if (text) SendMessageW(text, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
            Pump();
        }
        void Set(const std::wstring &s)
        {
            if (text) SetWindowTextW(text, s.c_str());
            Pump();
        }
        void Pump()
        {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        }
        ~Progress() { if (wnd) DestroyWindow(wnd); }
    };

    // ---------------------------------------------------------------- HTTPS GET (WinHTTP; follows GitHub's redirect
    // from api.github.com to its download host)
    bool Get(const std::string &url, const char *accept, std::string &body, std::string &why, Progress *prog = nullptr, int64_t expect = 0)
    {
        std::wstring wurl = Wide(url);
        URL_COMPONENTS uc;
        std::memset(&uc, 0, sizeof(uc));
        uc.dwStructSize = sizeof(uc);
        wchar_t host[256] = { 0 }, path[2048] = { 0 };
        uc.lpszHostName = host; uc.dwHostNameLength = 255;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
        wchar_t extra[1024] = { 0 };
        uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 1023;
        if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) { why = "bad URL " + url; return false; }
        std::wstring fullPath = std::wstring(path) + extra;

        HINTERNET ses = WinHttpOpen(L"ftl-pvp", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses) { why = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")"; return false; }
        // (resolve, connect, send, receive): short enough that no network means a short wait
        WinHttpSetTimeouts(ses, 5000, 5000, 10000, 15000);
        HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
        HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", fullPath.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                 uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
        bool ok = false;
        if (req)
        {
            std::wstring headers = L"User-Agent: ftl-pvp\r\nCache-Control: no-cache\r\n";
            if (accept) headers += L"Accept: " + Wide(accept) + L"\r\n";
            if (WinHttpSendRequest(req, headers.c_str(), (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr))
            {
                DWORD status = 0, len = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
                if (status != 200) why = "GitHub answered " + std::to_string(status) + " for " + url;
                else
                {
                    ok = true;
                    uint64_t lastShown = 0;
                    for (;;)
                    {
                        DWORD avail = 0;
                        if (!WinHttpQueryDataAvailable(req, &avail)) { ok = false; why = "the download broke off (" + std::to_string(GetLastError()) + ")"; break; }
                        if (avail == 0) break;
                        size_t at = body.size();
                        body.resize(at + avail);
                        DWORD got = 0;
                        if (!WinHttpReadData(req, &body[at], avail, &got)) { ok = false; why = "the download broke off (" + std::to_string(GetLastError()) + ")"; break; }
                        body.resize(at + got);
                        if (prog && body.size() - lastShown > 256 * 1024)
                        {
                            lastShown = body.size();
                            wchar_t b[128];
                            if (expect > 0) swprintf(b, 128, L"Downloading the update... %d%%", (int)(body.size() * 100 / (uint64_t)expect));
                            else swprintf(b, 128, L"Downloading the update... %d KB", (int)(body.size() / 1024));
                            prog->Set(b);
                        }
                    }
                }
            }
            else why = "couldn't reach GitHub (" + std::to_string(GetLastError()) + ")";
        }
        else why = "couldn't open a connection (" + std::to_string(GetLastError()) + ")";
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        return ok;
    }

    // ---------------------------------------------------------------- SHA-256 and the signature (CNG)
    bool Sha256(const void *data, size_t n, std::vector<uint8_t> &out)
    {
        // (BCryptHash itself is Windows 10 only and not in the build's MinGW headers)
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCRYPT_HASH_HANDLE h = nullptr;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;
        out.assign(32, 0);
        bool ok = BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0 && BCryptHashData(h, (PUCHAR)data, (ULONG)n, 0) == 0 &&
                  BCryptFinishHash(h, out.data(), 32, 0) == 0;
        if (h) BCryptDestroyHash(h);
        BCryptCloseAlgorithmProvider(alg, 0);
        return ok;
    }

    std::string Hex(const std::vector<uint8_t> &v)
    {
        static const char *d = "0123456789abcdef";
        std::string s;
        for (uint8_t b : v) { s += d[b >> 4]; s += d[b & 15]; }
        return s;
    }

    std::string FileSha256(const std::wstring &path)
    {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return "";
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCRYPT_HASH_HANDLE h = nullptr;
        std::string out;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 && BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0)
        {
            std::vector<uint8_t> buf(1 << 16);
            DWORD got = 0;
            bool ok = true;
            while (ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got > 0)
                if (BCryptHashData(h, buf.data(), got, 0) != 0) { ok = false; break; }
            std::vector<uint8_t> d(32);
            if (ok && BCryptFinishHash(h, d.data(), 32, 0) == 0) out = Hex(d);
        }
        if (h) BCryptDestroyHash(h);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        CloseHandle(f);
        return out;
    }

    // RSA PKCS#1 v1.5 / SHA-256, as .NET's RSACryptoServiceProvider.VerifyData(bytes, 'SHA256', sig) makes it
    // (big-endian signature: CNG takes it as it is).
    bool Verify(const std::string &data, const std::string &sigBase64)
    {
        std::vector<uint8_t> mod = Base64(KEY_MODULUS), exp = Base64(KEY_EXPONENT), sig = Base64(sigBase64), digest;
        if (mod.empty() || exp.empty() || sig.size() != mod.size()) return false;
        if (!Sha256(data.data(), data.size(), digest)) return false;
        std::vector<uint8_t> blob(sizeof(BCRYPT_RSAKEY_BLOB) + exp.size() + mod.size());
        BCRYPT_RSAKEY_BLOB *hdr = (BCRYPT_RSAKEY_BLOB*)blob.data();
        hdr->Magic = BCRYPT_RSAPUBLIC_MAGIC;
        hdr->BitLength = (ULONG)(mod.size() * 8);
        hdr->cbPublicExp = (ULONG)exp.size();
        hdr->cbModulus = (ULONG)mod.size();
        hdr->cbPrime1 = hdr->cbPrime2 = 0;
        std::memcpy(blob.data() + sizeof(BCRYPT_RSAKEY_BLOB), exp.data(), exp.size());
        std::memcpy(blob.data() + sizeof(BCRYPT_RSAKEY_BLOB) + exp.size(), mod.data(), mod.size());
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCRYPT_KEY_HANDLE key = nullptr;
        bool ok = false;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, nullptr, 0) == 0 &&
            BCryptImportKeyPair(alg, nullptr, BCRYPT_RSAPUBLIC_BLOB, &key, blob.data(), (ULONG)blob.size(), 0) == 0)
        {
            BCRYPT_PKCS1_PADDING_INFO pad;
            pad.pszAlgId = BCRYPT_SHA256_ALGORITHM;
            ok = BCryptVerifySignature(key, &pad, digest.data(), (ULONG)digest.size(), sig.data(), (ULONG)sig.size(), BCRYPT_PAD_PKCS1) == 0;
        }
        if (key) BCryptDestroyKey(key);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        return ok;
    }

    // ---------------------------------------------------------------- files
    std::wstring ThisDllPath()
    {
        HMODULE me = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&ThisDllPath, &me)) return L"";
        wchar_t p[MAX_PATH * 2];
        DWORD n = GetModuleFileNameW(me, p, MAX_PATH * 2);
        return n ? std::wstring(p, n) : L"";
    }

    std::wstring DirOf(const std::wstring &p)
    {
        size_t i = p.find_last_of(L"\\/");
        return i == std::wstring::npos ? L"." : p.substr(0, i);
    }

    bool WriteFileAll(const std::wstring &path, const std::string &data)
    {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;
        DWORD put = 0;
        bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size();
        ok = FlushFileBuffers(f) && ok;
        CloseHandle(f);
        return ok;
    }

    int64_t FileSize(const std::wstring &path)
    {
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return -1;
        return ((int64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    }

    std::string AssetUrl(const Json &release, const std::string &name)
    {
        const Json *assets = release.Get("assets");
        if (assets && assets->kind == Json::Arr)
            for (const Json &a : assets->a)
                if (a.StrOr("name") == name) return a.StrOr("url");
        return "";
    }

    bool Ask(const std::wstring &text)
    {
        return MessageBoxW(nullptr, text.c_str(), L"FTL PvP update", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
    }
    void Tell(const std::wstring &text, UINT icon)
    {
        MessageBoxW(nullptr, text.c_str(), L"FTL PvP update", MB_OK | icon | MB_TOPMOST | MB_SETFOREGROUND);
    }

    // Starts FTL again exactly as this one was started and ends this process.
    void Restart()
    {
        wchar_t exe[MAX_PATH * 2];
        DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        if (!n) return;
        std::wstring cmd = GetCommandLineW();
        wchar_t cwd[MAX_PATH * 2];
        GetCurrentDirectoryW(MAX_PATH * 2, cwd);
        SetEnvironmentVariableW(L"FTL_PVP_MODE", L"pvp"); // the new copy doesn't ask "PvP or Solo?" again
        STARTUPINFOW si;
        std::memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi;
        std::memset(&pi, 0, sizeof(pi));
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(0);
        if (CreateProcessW(exe, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd, &si, &pi))
        {
            Log("restarting FTL with the new build");
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            ExitProcess(0);
        }
        Log("couldn't start FTL again (" + std::to_string(GetLastError()) + ") - the new build is used next time FTL starts");
        Tell(L"The update is installed, but FTL couldn't restart itself.\n\nClose FTL and start it again to use the new build.", MB_ICONINFORMATION);
    }

    void Run(const std::string &testMode)
    {
        bool test = !testMode.empty();
        std::wstring dllPath = ThisDllPath();
        if (dllPath.empty()) { Log("can't tell where this DLL is - not checking"); return; }
        std::wstring dir = DirOf(dllPath);
        auto at = [&](const wchar_t *name) { return dir + L"\\" + name; };

        std::string why, body;
        unsigned long ticks = (unsigned long)GetTickCount();
        if (!Get(std::string("https://api.github.com/repos/") + REPO + "/releases/tags/" + TAG + "?t=" + std::to_string(ticks), "application/vnd.github+json", body, why))
        {
            Log("no update check: " + why);
            return;
        }
        Json rel;
        if (!ParseJson(body, rel)) { Log("no update check: GitHub's answer isn't JSON"); return; }
        std::string mUrl = AssetUrl(rel, "manifest.json"), sUrl = AssetUrl(rel, "manifest.sig"), dUrl = AssetUrl(rel, "Hyperspace.dll");
        if (mUrl.empty() || sUrl.empty() || dUrl.empty()) { Log("no update check: the stable release is missing manifest.json, manifest.sig or Hyperspace.dll"); return; }
        std::string mText, sText;
        if (!Get(mUrl, "application/octet-stream", mText, why) || !Get(sUrl, "application/octet-stream", sText, why))
        {
            Log("no update check: " + why);
            return;
        }
        if (!Verify(mText, sText))
        {
            Log("THE STABLE RELEASE IS NOT SIGNED WITH THE KEY THIS COPY TRUSTS - nothing from it is installed");
            if (!test) Tell(L"The FTL PvP release on GitHub is NOT signed with Robert's key, so nothing was downloaded from it.\n\n"
                            L"The game starts with the build you have. Tell Robert.", MB_ICONWARNING);
            return;
        }
        Manifest m;
        if (!ReadManifest(mText, m, why)) { Log("no update check: " + why); return; }
        int64_t lastSerial = std::atoll(ReadTrimmed("pvp_stable_serial.txt").c_str());
        std::string have = FileSha256(dllPath);
        std::string haveBuild = ReadTrimmed("pvp_build.txt");
        if (haveBuild.empty()) haveBuild = "unknown";
        Log("signature OK; stable build " + m.build + " (serial " + std::to_string(m.serial) + "), this copy: " + haveBuild +
            (have == m.dllSha ? " - the same DLL" : " - a different DLL"));
        if (m.serial < lastSerial)
        {
            Log("the stable release is OLDER (serial " + std::to_string(m.serial) + ") than the one installed here (" + std::to_string(lastSerial) + ") - not offering it");
            return;
        }
        bool datWrong = m.datSize >= 0 && FileSize(at(L"ftl.dat")) >= 0 && FileSize(at(L"ftl.dat")) != m.datSize;
        if (have == m.dllSha)
        {
            if (!test)
            {
                WriteText("pvp_build.txt", m.build + "\r\n");
                WriteText("pvp_stable_serial.txt", std::to_string(m.serial) + "\r\n");
            }
            if (datWrong) Log("ftl.dat isn't the one the stable release was made with (run the FTL PvP installer again)");
            return;
        }
        if (test && testMode == "check") { Log("test: an update would be offered (build " + m.build + ")"); return; }
        if (!test && !Ask(L"A new FTL PvP update is available (build " + Wide(m.build) + L"; you have " + Wide(haveBuild) + L").\n\n"
                          L"Download it now? FTL restarts by itself when it's done.\n\n"
                          L"(Both players need the same build to play together.)"))
        {
            Log("the player said no - keeping build " + haveBuild);
            return;
        }
        std::string dll;
        {
            Progress prog;
            prog.Open(L"FTL PvP update");
            prog.Set(L"Downloading the update...");
            if (!Get(dUrl, "application/octet-stream", dll, why, &prog, m.dllSize))
            {
                Log("download failed: " + why);
                if (!test) Tell(L"The update couldn't be downloaded (" + Wide(why) + L").\n\nThe game starts with the build you have.", MB_ICONWARNING);
                return;
            }
            prog.Set(L"Checking the download...");
            std::vector<uint8_t> d;
            if (!Sha256(dll.data(), dll.size(), d) || Hex(d) != m.dllSha)
            {
                Log("the downloaded DLL is NOT the one the signed manifest names - not installed");
                if (!test) Tell(L"The downloaded update didn't match the signed release, so it was NOT installed.\n\nThe game starts with the build you have.", MB_ICONWARNING);
                return;
            }
        }
        if (test)
        {
            bool ok = WriteFileAll(at(L"pvp_update_test.dll"), dll);
            Log(std::string("test: downloaded and verified build ") + m.build + " (" + std::to_string(dll.size()) + " bytes)" + (ok ? ", written to pvp_update_test.dll" : ", couldn't write it"));
            return;
        }
        std::wstring fresh = at(L"Hyperspace.dll.download"), previous = at(L"Hyperspace.dll.previous");
        if (!WriteFileAll(fresh, dll))
        {
            Log("couldn't write the new DLL next to the game (" + std::to_string(GetLastError()) + ")");
            Tell(L"The update was downloaded but couldn't be saved in the FTL folder (is it read-only?).\n\nThe game starts with the build you have.", MB_ICONWARNING);
            DeleteFileW(fresh.c_str());
            return;
        }
        // The running DLL can be renamed (not overwritten): move it aside, then the new one into its place.
        if (!MoveFileExW(dllPath.c_str(), previous.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            Log("couldn't move the running DLL aside (" + std::to_string(GetLastError()) + ")");
            Tell(L"The update couldn't be installed (the old build couldn't be moved aside).\n\nThe game starts with the build you have.", MB_ICONWARNING);
            DeleteFileW(fresh.c_str());
            return;
        }
        if (!MoveFileExW(fresh.c_str(), dllPath.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            DWORD e = GetLastError();
            MoveFileExW(previous.c_str(), dllPath.c_str(), MOVEFILE_REPLACE_EXISTING); // undo
            Log("couldn't put the new DLL in place (" + std::to_string(e) + ") - kept the old one");
            Tell(L"The update couldn't be installed.\n\nThe game starts with the build you have.", MB_ICONWARNING);
            DeleteFileW(fresh.c_str());
            return;
        }
        WriteText("pvp_build.txt", m.build + "\r\n");
        WriteText("pvp_stable_serial.txt", std::to_string(m.serial) + "\r\n");
        Log("installed stable build " + m.build + " (the old one is Hyperspace.dll.previous)");
        if (datWrong)
            Tell(L"Updated to build " + Wide(m.build) + L".\n\nNote: your game data (ftl.dat: Multiverse / addons) is not the one this release was made with. "
                 L"If a friend can't connect, run the FTL PvP installer again.", MB_ICONINFORMATION);
        Restart();
    }
}
#endif

void PvpCheckForUpdate(bool testApi)
{
#ifdef _WIN32
    using namespace pvpupd;
    std::string testMode;
    if (testApi)
    {
        // Test copies get their builds from the harness; the check only runs when the test hook file asks for it.
        testMode = FirstWord("pvp_update_test.txt");
        if (testMode != "check" && testMode != "download") return;
        Log("test hook: " + testMode);
    }
    else
    {
        const char *env = std::getenv("FTL_PVP_NO_UPDATE");
        if (env && *env && std::strcmp(env, "0") != 0) { Log("FTL_PVP_NO_UPDATE is set - not checking"); return; }
        if (FirstWord("pvp_channel.txt") == "latest") { Log("pvp_channel.txt says latest - updates come from the launcher's test builds, not checking stable"); return; }
    }
    Run(testMode);
#else
    (void)testApi;
#endif
}
