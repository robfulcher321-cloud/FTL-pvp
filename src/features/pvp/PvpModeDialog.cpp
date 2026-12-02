// FTL PvP - "PvP or Solo?" at the start of the game.
//
// A copy that has a pvp_config.txt asks, before FTL opens its window, whether
// this run is a PvP run or a plain single-player one. The question comes from
// the DLL, so it is asked however the game was started (FTLGame.exe, Steam,
// GOG, the launcher's batch file). It is a Windows dialog of its own (two
// buttons with their own words; a MessageBox only has Yes / No), built from a
// template in memory, so it needs no resource file and no common-controls
// manifest in FTLGame.exe.
//
// Where: PvpHooks.cpp calls PvpAskMode() at the top of its CApp::OnInit hook,
// before FTL's own OnInit, which is what creates the window
// (CApp::SetupWindow, called from CApp::OnInit at FTLGame.exe 0x40354b). That
// is the game's main thread, outside the loader lock (DllMain would not be).
//
// Solo = the caller throws its Config away, which is exactly the state of a
// copy without pvp_config.txt. Nothing is written to pvp_config.txt; the last
// answer is kept in pvp_last_mode.txt and is the default button next time.
//
// Not asked when: there is no pvp_config.txt or it says mode=off; it has
// ask_mode=0 (PvP, as before this dialog existed); it has test_api=1 (a test
// harness is driving the copy and nobody is there to click); the environment
// variable FTL_PVP_MODE is pvp or solo (for shortcuts and scripts).
//
// Test hook, test_api=1 only: a file pvp_mode_test.txt that says pvp, solo or
// close makes the dialog appear anyway, saves a picture of it
// (pvp_mode_dialog_<pid>.bmp), and presses that button by itself.

#include "PvpModeDialog.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cctype>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

void hs_log_file(const char *str...);

namespace
{
    const char *LAST_FILE = "pvp_last_mode.txt";
    const char *TEST_FILE = "pvp_mode_test.txt";

    std::string FirstWord(const std::string &path)
    {
        std::ifstream in(path);
        std::string w;
        if (in) in >> w;
        for (auto &c : w) c = (char)std::tolower((unsigned char)c);
        return w;
    }

    void Remember(PvpModeChoice c)
    {
        if (c != PvpModeChoice::PvP && c != PvpModeChoice::Solo) return;
        if (FILE *f = std::fopen(LAST_FILE, "wb"))
        {
            std::fputs(c == PvpModeChoice::Solo ? "solo\n" : "pvp\n", f);
            std::fclose(f);
        }
    }

#ifdef _WIN32
    enum { ID_PVP = 101, ID_SOLO = 102, ID_TEXT = 103, ID_NOTE = 104, TIMER_SHOT = 1, TIMER_PRESS = 2, TIMER_FALLBACK = 3 };

    struct DlgState
    {
        PvpModeChoice def = PvpModeChoice::PvP;
        std::string test;      // "", "pvp", "solo", "close"
        std::string shotPath;
        bool shotOk = false;
        const char *pressedBy = "the player";
    };

    // ---- the template: DLGTEMPLATE, then per control a DLGITEMTEMPLATE, each on a DWORD boundary.
    void W16(std::vector<uint8_t> &v, unsigned x) { v.push_back((uint8_t)(x & 0xff)); v.push_back((uint8_t)((x >> 8) & 0xff)); }
    void W32(std::vector<uint8_t> &v, unsigned long x) { W16(v, (unsigned)(x & 0xffff)); W16(v, (unsigned)((x >> 16) & 0xffff)); }
    void WStr(std::vector<uint8_t> &v, const wchar_t *s) { for (; *s; ++s) W16(v, (unsigned)*s); W16(v, 0); }
    void Align4(std::vector<uint8_t> &v) { while (v.size() % 4) v.push_back(0); }

    void Item(std::vector<uint8_t> &v, unsigned long style, int x, int y, int w, int h, int id, unsigned cls, const wchar_t *text)
    {
        Align4(v);
        W32(v, style | WS_CHILD | WS_VISIBLE);
        W32(v, 0);
        W16(v, (unsigned)x); W16(v, (unsigned)y); W16(v, (unsigned)w); W16(v, (unsigned)h);
        W16(v, (unsigned)id);
        W16(v, 0xFFFF); W16(v, cls); // a predefined class: 0x0080 button, 0x0082 static
        WStr(v, text);
        W16(v, 0);                   // no creation data
    }

    std::vector<uint8_t> Template(PvpModeChoice def)
    {
        std::vector<uint8_t> v;
        // In dialog units (of the 10 pt font below): 250 wide, 118 high.
        W32(v, DS_SETFONT | DS_MODALFRAME | DS_CENTER | DS_SETFOREGROUND | WS_POPUP | WS_CAPTION | WS_SYSMENU);
        W32(v, WS_EX_TOPMOST);
        W16(v, 4);                       // controls
        W16(v, 0); W16(v, 0); W16(v, 250); W16(v, 118);
        W16(v, 0);                       // no menu
        W16(v, 0);                       // the standard dialog class
        WStr(v, L"FTL: Faster Than Light");
        W16(v, 10);
        WStr(v, L"Segoe UI");
        Item(v, SS_CENTER, 10, 10, 230, 12, ID_TEXT, 0x0082, L"How do you want to play?");
        bool solo = def == PvpModeChoice::Solo;
        Item(v, WS_TABSTOP | BS_MULTILINE | (solo ? BS_PUSHBUTTON : BS_DEFPUSHBUTTON), 14, 30, 106, 46, ID_PVP, 0x0080, L"PvP\nfight another player");
        Item(v, WS_TABSTOP | BS_MULTILINE | (solo ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), 130, 30, 106, 46, ID_SOLO, 0x0080, L"Solo\nnormal game, PvP off");
        Item(v, SS_CENTER, 10, 86, 230, 26, ID_NOTE, 0x0082,
             L"Closing this window quits the game.\nTo stop being asked: ask_mode=0 in pvp_config.txt (always PvP).");
        Align4(v);
        return v;
    }

    // The dialog as Windows draws it, into a .bmp (the test hook's evidence).
    bool SaveWindowPicture(HWND wnd, const std::string &path)
    {
        RECT r;
        if (!GetWindowRect(wnd, &r)) return false;
        int w = r.right - r.left, h = r.bottom - r.top;
        if (w <= 0 || h <= 0 || w > 4000 || h > 4000) return false;
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
        HGDIOBJ old = SelectObject(mem, bmp);
        bool ok = PrintWindow(wnd, mem, 0) != 0;
        SelectObject(mem, old);
        BITMAPINFO bi;
        std::memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = h; // bottom-up, as a .bmp stores it
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 24;
        bi.bmiHeader.biCompression = BI_RGB;
        int stride = (w * 3 + 3) & ~3;
        std::vector<uint8_t> px((size_t)stride * (size_t)h);
        ok = ok && GetDIBits(mem, bmp, 0, (UINT)h, px.data(), &bi, DIB_RGB_COLORS) == h;
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        if (!ok) return false;
        BITMAPFILEHEADER fh;
        std::memset(&fh, 0, sizeof(fh));
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        fh.bfSize = fh.bfOffBits + (DWORD)px.size();
        FILE *f = std::fopen(path.c_str(), "wb");
        if (!f) return false;
        bool wrote = std::fwrite(&fh, sizeof(fh), 1, f) == 1 && std::fwrite(&bi.bmiHeader, sizeof(BITMAPINFOHEADER), 1, f) == 1 &&
                     std::fwrite(px.data(), 1, px.size(), f) == px.size();
        std::fclose(f);
        return wrote;
    }

    INT_PTR CALLBACK DlgProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
    {
        DlgState *st = (DlgState*)GetWindowLongPtrW(dlg, GWLP_USERDATA);
        switch (msg)
        {
        case WM_INITDIALOG:
        {
            st = (DlgState*)lp;
            SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)st);
            SetForegroundWindow(dlg);
            HWND def = GetDlgItem(dlg, st->def == PvpModeChoice::Solo ? ID_SOLO : ID_PVP);
            if (!st->test.empty()) SetTimer(dlg, TIMER_SHOT, 1200, nullptr);
            if (def) { SetFocus(def); return FALSE; } // FALSE: the focus is where we put it
            return TRUE;
        }
        case WM_TIMER:
            if (!st) break;
            KillTimer(dlg, (UINT_PTR)wp);
            if (wp == TIMER_SHOT)
            {
                st->shotOk = SaveWindowPicture(dlg, st->shotPath);
                SetTimer(dlg, TIMER_PRESS, 300, nullptr);
            }
            else if (wp == TIMER_PRESS)
            {
                // The button's own click first (what the mouse sends); Windows may refuse
                // that for a dialog that isn't the active window, so a moment later the
                // message a click ends in.
                SetTimer(dlg, TIMER_FALLBACK, 400, nullptr);
                if (st->test == "close") { st->pressedBy = "the test hook (WM_CLOSE)"; PostMessageW(dlg, WM_CLOSE, 0, 0); }
                else
                {
                    st->pressedBy = "the test hook (BM_CLICK on the button)";
                    SendMessageW(GetDlgItem(dlg, st->test == "solo" ? ID_SOLO : ID_PVP), BM_CLICK, 0, 0);
                }
            }
            else if (wp == TIMER_FALLBACK)
            {
                st->pressedBy = "the test hook (WM_COMMAND; the button's BM_CLICK did nothing)";
                int id = st->test == "solo" ? ID_SOLO : ID_PVP;
                SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)GetDlgItem(dlg, id));
            }
            return TRUE;
        case WM_COMMAND:
            if (HIWORD(wp) != BN_CLICKED) break;
            if (LOWORD(wp) == ID_PVP) { EndDialog(dlg, (INT_PTR)PvpModeChoice::PvP); return TRUE; }
            if (LOWORD(wp) == ID_SOLO) { EndDialog(dlg, (INT_PTR)PvpModeChoice::Solo); return TRUE; }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, (INT_PTR)PvpModeChoice::Quit); return TRUE; } // Esc
            break;
        case WM_CLOSE:
            EndDialog(dlg, (INT_PTR)PvpModeChoice::Quit);
            return TRUE;
        default:
            break;
        }
        return FALSE;
    }
#endif
}

PvpModeChoice PvpAskMode(bool pvpConfigured, bool askMode, bool testApi)
{
    if (!pvpConfigured) return PvpModeChoice::PvP; // nothing to choose: the caller's config already says "off"

    if (const char *env = std::getenv("FTL_PVP_MODE"))
    {
        std::string e = env;
        for (auto &c : e) c = (char)std::tolower((unsigned char)c);
        if (e == "solo") { hs_log_file("PvP mode: Solo (FTL_PVP_MODE) - PvP is off for this run\n"); return PvpModeChoice::Solo; }
        if (e == "pvp") { hs_log_file("PvP mode: PvP (FTL_PVP_MODE)\n"); return PvpModeChoice::PvP; }
    }

    std::string test;
    if (testApi)
    {
        test = FirstWord(TEST_FILE);
        if (test != "pvp" && test != "solo" && test != "close")
        {
            hs_log_file("PvP mode: not asked (test_api=1) - PvP\n");
            return PvpModeChoice::PvP;
        }
    }
    else if (!askMode)
    {
        hs_log_file("PvP mode: not asked (ask_mode=0) - PvP\n");
        return PvpModeChoice::PvP;
    }

#ifdef _WIN32
    DlgState st;
    st.def = FirstWord(LAST_FILE) == "solo" ? PvpModeChoice::Solo : PvpModeChoice::PvP;
    st.test = test;
    st.shotPath = "pvp_mode_dialog_" + std::to_string((unsigned long)GetCurrentProcessId()) + ".bmp";
    std::vector<uint8_t> tpl = Template(st.def);
    DWORD t0 = GetTickCount();
    INT_PTR r = DialogBoxIndirectParamW(GetModuleHandleW(nullptr), (LPCDLGTEMPLATEW)tpl.data(), nullptr, DlgProc, (LPARAM)&st);
    DWORD took = GetTickCount() - t0;
    if (r <= 0)
    {
        // The dialog could not be made: carry on as before it existed.
        hs_log_file("PvP mode: the PvP / Solo window could not be shown (error %lu) - PvP\n", (unsigned long)GetLastError());
        return PvpModeChoice::PvP;
    }
    PvpModeChoice c = (PvpModeChoice)r;
    const char *name = c == PvpModeChoice::Solo ? "Solo" : (c == PvpModeChoice::Quit ? "window closed" : "PvP");
    hs_log_file("PvP mode: asked before FTL's window (default button %s): %s, by %s after %lu ms%s\n", st.def == PvpModeChoice::Solo ? "Solo" : "PvP", name,
                st.pressedBy, (unsigned long)took, c == PvpModeChoice::Solo ? " - PvP is off for this run, as without pvp_config.txt" : "");
    if (!test.empty()) hs_log_file("PvP mode: test hook '%s' (pvp_mode_test.txt), picture %s %s\n", test.c_str(), st.shotPath.c_str(), st.shotOk ? "saved" : "NOT saved");
    if (test.empty()) Remember(c); // (a test run doesn't change the player's default)
    if (c == PvpModeChoice::Quit)
    {
        hs_log_file("PvP mode: quitting (the window was closed)\n");
        ExitProcess(0);
    }
    return c;
#else
    (void)askMode;
    return PvpModeChoice::PvP; // (no dialog off Windows; FTL_PVP_MODE=solo does it there)
#endif
}
