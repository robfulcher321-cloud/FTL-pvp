#pragma once

// FTL PvP: what our own screens are drawn with, so that they look like FTL's
// (Robert, 2026-12-04: "all of it should be UI that fits FTL", not "console
// boxes"). Everything the PvP screens draw goes through pvpui:
//
//   Window   FTL's own window frame (WindowFrame: img/window_base, _outline,
//            _mask - the frame of the event box, the store, the info boxes)
//   Plate    a thin box in the style of FTL's small boxes (cut corners, a 2 px
//            light edge) where a window frame is too big for the job
//   Slot     a row or a cell inside a window
//   Button   FTL's TextButton look: the cut-corner block in FTL's button
//            colours (Hyperspace's g_defaultTextButtonColors, so a mod's own
//            <colors> apply), dark label in FTL's button font; yellow under
//            the mouse, pressed in while the mouse button is down on it
//   Field    a text box
//   Bar      a health bar
//   MenuWord a word drawn as FTL's main-menu buttons are (img/main_menus/*:
//            the block letters with their glow), for the menu entries FTL has
//            no picture of: HOST GAME, JOIN GAME, HANGAR
//
// Nothing here decides anything: it draws, and says whether the mouse is on a
// rectangle. See pvp/UI_REDESIGN.md.

#include "Global.h"
#include <cstdint>
#include <string>

struct PvpUiMouse { int downX = -1, downY = -1; uint64_t downAt = 0; bool held = false; };
PvpUiMouse &PvpUiMouseState(); // PvpHooks.cpp keeps it from CApp::OnLButtonDown / OnLButtonUp

// The first version of the buttons' look (a flat box, lighter under the mouse); PvpSpectate.cpp's bar still uses it.
// fill: the button's normal colour, changed in place; returns how far down to draw the label (0 or 1).
int PvpUiButtonState(int x, int y, int w, int h, GL_Color &fill, bool enabled = true);

namespace pvpui
{
    // FTL's colours.
    GL_Color White();     // the off-white of FTL's frames and button faces (235, 245, 229)
    GL_Color Grey();      // an inactive button (164, 171, 160)
    GL_Color Yellow();    // a button under the mouse, a selected thing (255, 230, 94)
    GL_Color Ink();       // the dark text on a button (25, 49, 51)
    GL_Color Green();     // FTL's "good" green (power bars, a full hull)
    GL_Color Red();       // FTL's warning red
    GL_Color Dim();       // quiet text on a window
    GL_Color Dark(float alpha = 1.f); // the dark of FTL's boxes

    // FTL's fonts, by what we use them for (ids as freetype::easy_print takes them; Mod Files/fonts.png shows them).
    enum { F_SMALL = 10, F_TEXT = 12, F_HEAD = 13, F_BIG = 24, F_BTN_SMALL = 62, F_BTN = 63, F_TITLE = 64 };

    void Print(int font, int x, int y, const std::string &t, GL_Color c);
    void PrintCentre(int font, int x, int y, const std::string &t, GL_Color c);
    void PrintRight(int font, int x, int y, const std::string &t, GL_Color c);
    void PrintWrapped(int font, int x, int y, int width, const std::string &t, GL_Color c);
    // A line of FTL's outlined title font, `scale` times its size, centred on x with its top at y.
    void PrintTitle(int x, int y, float scale, const std::string &t, GL_Color c);

    void Shade(float alpha = 0.55f);                  // the game behind a window, darkened (as FTL does behind its own)
    void Window(int x, int y, int w, int h);          // FTL's window frame; x, y, w, h: the outside of its light edge
    void Plate(int x, int y, int w, int h, GL_Color edge);
    void Slot(int x, int y, int w, int h, GL_Color edge, float fillAlpha = 0.55f);
    void Divider(int x, int y, int w);                // a line across a window, in the frame's colour

    // The mouse and a rectangle: 0 not on it, 1 on it, 2 pressed (held on it, or clicked a moment ago).
    int Hot(int x, int y, int w, int h);
    // style: 0 a button, 1 a button that is "on" (READY given, the bet placed ...), 2 one that cannot be pressed.
    void Button(int x, int y, int w, int h, const std::string &label, int style = 0);
    // A row that can be clicked (a game in the join list, a player in the health-bar stack): Slot, lit under the mouse.
    void Row(int x, int y, int w, int h, bool enabled = true);
    // A text box: `editing` shows FTL's yellow edge and a blinking cursor after the text.
    void Field(int x, int y, int w, int h, const std::string &text, const std::string &placeholder, bool editing);
    void Bar(int x, int y, int w, int h, float fraction, GL_Color fill, GL_Color edge);

    // FTL's main-menu lettering. state: 0 off (grey), 1 on (white), 2 under the mouse (yellow).
    // The picture is MenuWordWidth wide and 62 high, as FTL's own (img/main_menus/start_on.png ...).
    int MenuWordWidth(const std::string &word);
    void MenuWord(const std::string &word, int x, int y, int state);
}
