// FTL PvP - the look of our own screens (see PvpUi.h, pvp/UI_REDESIGN.md).
//
// What of FTL is used, and why:
//
//   WindowFrame (FTLGame.exe 0x578c90 constructor, 0x579af0 Draw(x, y)): the
//     frame FTL draws its event box, store and info boxes with, made of
//     img/window_base.png, window_outline.png and window_mask.png. The
//     constructor puts the art 7 px outside the rectangle it is given (the
//     glow), so the rectangle is the outside of the light edge. A frame is
//     made once per size and kept (the static WindowFrame::Draw makes and
//     frees three primitives on every call).
//   g_defaultTextButtonColors (Hyperspace, CustomColors.cpp): the colours FTL's
//     TextButton has - inactive, active, under the mouse, text - with whatever
//     a mod's hyperspace.xml <colors> made of them.
//   TextButton's shape (TextButton::InitPrimitives, 0x577040): a block whose
//     corners are cut by `cornerInset`, built of rectangles. Drawn here
//     directly, because our screens are drawn fresh every frame.
//   Fonts: FTL's own, through freetype::easy_print (10, 12, 13, 24: the text
//     fonts; 62, 63, 64: the outlined font of FTL's buttons and titles).
//   The main-menu lettering: FTL's menu buttons are pictures
//     (img/main_menus/start_on.png ...: 4 px block letters 32 px high, a
//     Gaussian glow of sigma 4.5 px around them, 7 px of margin; "on" is
//     (248, 248, 255), "off" (153, 153, 160), "select2" (255, 230, 94) - all
//     measured from FTL's own pictures). FTL has no picture that says HOST
//     GAME, so the same lettering is built here: the letters as 4 px cells,
//     the glow computed the same way, both kept as rectangle primitives
//     (CSurface::GL_CreateMultiRectPrimitive, as Hyperspace's crew boxes).

#include "features/pvp/PvpUi.h"
#include "features/pvp/PvpGame.h"
#include "CustomColors.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <vector>

namespace pvpui
{
    GL_Color White() { return g_defaultTextButtonColors[1]; }
    GL_Color Grey() { return g_defaultTextButtonColors[0]; }
    GL_Color Yellow() { return g_defaultTextButtonColors[2]; }
    GL_Color Ink() { return g_defaultTextButtonColors[3]; }
    GL_Color Green() { return GL_Color(120.f / 255.f, 1.f, 120.f / 255.f, 1.f); }
    GL_Color Red() { return GL_Color(1.f, 80.f / 255.f, 70.f / 255.f, 1.f); }
    GL_Color Dim() { return GL_Color(150.f / 255.f, 165.f / 255.f, 160.f / 255.f, 1.f); }
    GL_Color Dark(float alpha) { return GL_Color(14.f / 255.f, 24.f / 255.f, 28.f / 255.f, alpha); }

    void Print(int font, int x, int y, const std::string &t, GL_Color c)
    {
        CSurface::GL_SetColor(c);
        freetype::easy_print(font, (float)x, (float)y, t);
    }
    void PrintCentre(int font, int x, int y, const std::string &t, GL_Color c)
    {
        CSurface::GL_SetColor(c);
        freetype::easy_printCenter(font, (float)x, (float)y, t);
    }
    void PrintRight(int font, int x, int y, const std::string &t, GL_Color c)
    {
        CSurface::GL_SetColor(c);
        freetype::easy_printRightAlign(font, (float)x, (float)y, t);
    }
    void PrintWrapped(int font, int x, int y, int width, const std::string &t, GL_Color c)
    {
        CSurface::GL_SetColor(c);
        freetype::easy_printAutoNewlines(font, (float)x, (float)y, width, t);
    }
    void PrintTitle(int x, int y, float scale, const std::string &t, GL_Color c)
    {
        CSurface::GL_PushMatrix();
        CSurface::GL_Translate((float)x, (float)y);
        CSurface::GL_Scale(scale, scale, 1.f);
        CSurface::GL_SetColor(c);
        freetype::easy_printCenter(F_TITLE, 0.f, 0.f, t);
        CSurface::GL_PopMatrix();
    }

    void Shade(float alpha)
    {
        CSurface::GL_DrawRect(0.f, 0.f, 1280.f, 720.f, GL_Color(0.f, 0.f, 0.f, alpha));
    }

    void Window(int x, int y, int w, int h)
    {
        // One frame per size, at the origin; drawn where it is wanted (WindowFrame::Draw(x, y) translates).
        static std::map<std::pair<int, int>, WindowFrame*> frames;
        w = std::max(w, 60);
        h = std::max(h, 60); // (the frame's corners need the room)
        auto key = std::make_pair(w, h);
        auto it = frames.find(key);
        if (it == frames.end())
        {
            if (frames.size() > 48) // (a size that keeps changing must not pile frames up)
            {
                for (auto &f : frames) delete f.second;
                frames.clear();
            }
            it = frames.emplace(key, new WindowFrame(0, 0, w, h)).first;
        }
        CSurface::GL_SetColor(COLOR_WHITE);
        it->second->Draw(x, y);
    }

    namespace
    {
        // A block with its corners cut, as TextButton's: `cut` rows, each a pixel wider than the one before.
        void CutBlock(int x, int y, int w, int h, int cut, GL_Color c)
        {
            cut = std::max(0, std::min(cut, std::min(w, h) / 2 - 1));
            for (int i = 0; i < cut; ++i)
            {
                int in = cut - i;
                CSurface::GL_DrawRect((float)(x + in), (float)(y + i), (float)(w - 2 * in), 1.f, c);
                CSurface::GL_DrawRect((float)(x + in), (float)(y + h - 1 - i), (float)(w - 2 * in), 1.f, c);
            }
            CSurface::GL_DrawRect((float)x, (float)(y + cut), (float)w, (float)(h - 2 * cut), c);
        }
        // How high a line of a font stands, for centring a label in a box (measured on Mod Files/fonts.png).
        int LineHeight(int font)
        {
            switch (font)
            {
            case F_SMALL: return 11;
            case F_BTN_SMALL: return 17;
            case F_BTN: return 21;
            case F_TITLE: return 32;
            case F_BIG: return 24;
            default: return 14;
            }
        }
    }

    void Plate(int x, int y, int w, int h, GL_Color edge)
    {
        CutBlock(x, y, w, h, 4, edge);
        CutBlock(x + 2, y + 2, w - 4, h - 4, 3, Dark());
    }

    void Slot(int x, int y, int w, int h, GL_Color edge, float fillAlpha)
    {
        CSurface::GL_DrawRect((float)x, (float)y, (float)w, (float)h, Dark(fillAlpha));
        CSurface::GL_DrawRectOutline(x, y, w, h, edge, 2.f);
    }

    void Divider(int x, int y, int w)
    {
        GL_Color c = White();
        c.a = 0.5f;
        CSurface::GL_DrawRect((float)x, (float)y, (float)w, 2.f, c);
    }

    int Hot(int x, int y, int w, int h)
    {
        MouseControl *mc = G_ ? G_->GetMouseControl() : nullptr;
        Point m = mc ? mc->position : Point(-1, -1);
        auto inside = [&](int px, int py) { return px >= x && px < x + w && py >= y && py < y + h; };
        const PvpUiMouse &ms = PvpUiMouseState();
        if (inside(ms.downX, ms.downY) && (ms.held || pvp::NowMs() - ms.downAt < 160)) return 2;
        return inside(m.x, m.y) ? 1 : 0;
    }

    void Button(int x, int y, int w, int h, const std::string &label, int style)
    {
        int hot = style == 2 ? 0 : Hot(x, y, w, h);
        // FTL's button: grey when it cannot be pressed, off-white, yellow under the mouse. One that is "on" is
        // green (FTL's own toggles are yellow when on, which a button under the mouse already is).
        GL_Color face = style == 2 ? Grey() : style == 1 ? Green() : White();
        if (hot == 1) face = style == 1 ? GL_Color(190.f / 255.f, 1.f, 170.f / 255.f, 1.f) : Yellow();
        int dy = 0;
        if (hot == 2)
        {
            // Pressed in: a pixel down, darker (FTL's buttons act on the click and have no pressed look of their
            // own; Robert asked for one on ours).
            face = style == 1 ? Green() : Yellow();
            face = GL_Color(face.r * 0.72f, face.g * 0.72f, face.b * 0.72f, 1.f);
            dy = 1;
        }
        CutBlock(x, y + dy, w, h, h >= 30 ? 5 : 4, face);
        // The label in FTL's button font where it fits (the big one on a tall button), else in the small text font.
        int font = h >= 30 ? F_BTN : F_BTN_SMALL;
        if (freetype::easy_measureWidth(font, label) > w - 10) font = F_BTN_SMALL;
        if (freetype::easy_measureWidth(font, label) > w - 8) font = F_SMALL;
        PrintCentre(font, x + w / 2, y + dy + (h - LineHeight(font)) / 2, label, Ink());
    }

    void Row(int x, int y, int w, int h, bool enabled)
    {
        int hot = enabled ? Hot(x, y, w, h) : 0;
        GL_Color edge = !enabled ? GL_Color(Grey().r, Grey().g, Grey().b, 0.5f) : hot ? Yellow() : White();
        Slot(x, y + (hot == 2 ? 1 : 0), w, h, edge, hot == 2 ? 0.85f : 0.55f);
        if (hot == 1) CSurface::GL_DrawRect((float)(x + 2), (float)(y + 2), (float)(w - 4), (float)(h - 4), GL_Color(Yellow().r, Yellow().g, Yellow().b, 0.12f));
    }

    void Field(int x, int y, int w, int h, const std::string &text, const std::string &placeholder, bool editing)
    {
        int hot = Hot(x, y, w, h);
        Slot(x, y, w, h, editing || hot ? Yellow() : White(), 0.8f);
        int ty = y + (h - LineHeight(F_TEXT)) / 2;
        if (editing)
        {
            // (the cursor blinks twice a second, as in FTL's ship-name box)
            bool on = (pvp::NowMs() / 400) % 2 == 0;
            Print(F_TEXT, x + 8, ty, text + (on ? "_" : ""), White());
        }
        else if (text.empty()) Print(F_TEXT, x + 8, ty, placeholder, Dim());
        else Print(F_TEXT, x + 8, ty, text, White());
    }

    void Bar(int x, int y, int w, int h, float fraction, GL_Color fill, GL_Color edge)
    {
        fraction = std::max(0.f, std::min(1.f, fraction));
        CSurface::GL_DrawRect((float)x, (float)y, (float)w, (float)h, GL_Color(0.f, 0.f, 0.f, 0.7f));
        if (fraction > 0.f) CSurface::GL_DrawRect((float)(x + 1), (float)(y + 1), std::max(1.f, (float)(w - 2) * fraction), (float)(h - 2), fill);
        CSurface::GL_DrawRectOutline(x, y, w, h, edge, 1.f);
    }

    // ------------------------------------------------------------ the main-menu lettering

    namespace
    {
        // The letters of FTL's menu buttons, 8 rows of 4 px cells ('#' = the letter's line). Read off FTL's own
        // pictures (start, options, tutorial, and the German and Portuguese ones for H and J).
        struct Glyph { char c; const char *rows[8]; };
        const Glyph GLYPHS[] = {
            { 'A', { "..###..", ".##.##.", ".#.#.#.", ".#.#.#.", "##.#.##", "#.....#", "#.###.#", "###.###" } },
            { 'E', { "######", "#....#", "#.####", "#...#.", "#.###.", "#.####", "#....#", "######" } },
            { 'G', { ".######", "##....#", "#.#####", "#.##..#", "#.###.#", "#.###.#", "##....#", ".######" } },
            { 'H', { "###.###", "#.#.#.#", "#.###.#", "#.....#", "#.###.#", "#.#.#.#", "#.#.#.#", "###.###" } },
            { 'I', { "###", "#.#", "#.#", "#.#", "#.#", "#.#", "#.#", "###" } },
            { 'J', { "..###", "..#.#", "..#.#", "..#.#", "..#.#", "###.#", "#..##", "####." } },
            { 'M', { ".###.###.", ".#.#.#.#.", "##.###.##", "#...#...#", "#.#.#.#.#", "#.#.#.#.#", "#.##.##.#", "#########" } },
            { 'N', { "######", "#.##.#", "#..#.#", "#..#.#", "#.#..#", "#.#..#", "#.##.#", "######" } },
            { 'O', { ".#####.", "##...##", "#.###.#", "#.#.#.#", "#.#.#.#", "#.###.#", "##...##", ".#####." } },
            { 'R', { "#####.", "#...##", "#.##.#", "#.##.#", "#...##", "#.#.##", "#.##.#", "######" } },
            { 'S', { ".####", "##..#", "#.###", "##.##", ".##.#", "###.#", "#..##", "####." } },
            { 'T', { "#######", "#.....#", "###.###", "..#.#..", "..#.#..", "..#.#..", "..#.#..", "..###.." } },
        };
        const int CELL = 4, MARGIN = 7, TOP = 15, ART_H = 62, LETTER_GAP = 2, WORD_GAP = 16; // (a space: 2 + 16 + 2 = FTL's 20 px)
        const float GLOW_SIGMA = 4.5f;
        const int GLOW_STEP = 8; // the glow is drawn in steps of 8 / 255 of opacity

        const Glyph *FindGlyph(char c)
        {
            for (const Glyph &g : GLYPHS) if (g.c == c) return &g;
            return nullptr;
        }
        int TextWidth(const std::string &word)
        {
            int w = 0;
            bool first = true;
            for (char c : word)
            {
                if (c == ' ') { w += WORD_GAP; continue; }
                const Glyph *g = FindGlyph(c);
                if (!g) continue;
                if (!first) w += LETTER_GAP;
                first = false;
                w += (int)std::char_traits<char>::length(g->rows[0]) * CELL;
            }
            return w;
        }

        struct Art
        {
            int w = 0;
            GL_Primitive *line = nullptr;                          // the letters
            std::vector<std::pair<float, GL_Primitive*>> glow;     // the glow, one primitive per step of opacity
        };

        // The pixels of `want` as rectangles: runs along each row, a run that repeats on the next row made taller.
        template <class Pred>
        std::vector<Globals::Rect> Rects(int w, int h, Pred want)
        {
            std::vector<Globals::Rect> out;
            std::map<std::pair<int, int>, size_t> open, next;
            for (int y = 0; y < h; ++y)
            {
                next.clear();
                for (int x = 0; x < w;)
                {
                    if (!want(x, y)) { ++x; continue; }
                    int x2 = x;
                    while (x2 < w && want(x2, y)) ++x2;
                    auto key = std::make_pair(x, x2);
                    auto it = open.find(key);
                    if (it != open.end()) { ++out[it->second].h; next[key] = it->second; }
                    else
                    {
                        Globals::Rect r;
                        r.x = x; r.y = y; r.w = x2 - x; r.h = 1;
                        next[key] = out.size();
                        out.push_back(r);
                    }
                    x = x2;
                }
                open.swap(next);
            }
            return out;
        }

        Art &ArtOf(const std::string &word)
        {
            static std::map<std::string, Art> arts;
            auto found = arts.find(word);
            if (found != arts.end()) return found->second;
            Art &art = arts[word];
            const int W = TextWidth(word) + 2 * MARGIN, H = ART_H;
            art.w = W;
            // The letters.
            std::vector<uint8_t> line((size_t)W * H, 0);
            int penX = MARGIN;
            bool first = true;
            for (char c : word)
            {
                if (c == ' ') { penX += WORD_GAP; continue; }
                const Glyph *g = FindGlyph(c);
                if (!g) continue;
                if (!first) penX += LETTER_GAP;
                first = false;
                int cols = (int)std::char_traits<char>::length(g->rows[0]);
                for (int r = 0; r < 8; ++r)
                    for (int k = 0; k < cols; ++k)
                        if (g->rows[r][k] == '#')
                            for (int py = 0; py < CELL; ++py)
                                for (int px = 0; px < CELL; ++px)
                                    line[(size_t)(TOP + r * CELL + py) * W + penX + k * CELL + px] = 1;
                penX += cols * CELL;
            }
            // The glow: the letters blurred (Gaussian, sigma 4.5 px - what FTL's pictures have), inside the
            // picture's own bounds as in FTL's.
            const int R = 14;
            float kernel[2 * R + 1], sum = 0.f;
            for (int i = -R; i <= R; ++i) sum += kernel[i + R] = std::exp(-(float)(i * i) / (2.f * GLOW_SIGMA * GLOW_SIGMA));
            for (float &k : kernel) k /= sum;
            std::vector<float> pass((size_t)W * H, 0.f), blur((size_t)W * H, 0.f);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                {
                    float v = 0.f;
                    for (int i = -R; i <= R; ++i) { int sx = x + i; if (sx >= 0 && sx < W && line[(size_t)y * W + sx]) v += kernel[i + R]; }
                    pass[(size_t)y * W + x] = v;
                }
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                {
                    float v = 0.f;
                    for (int i = -R; i <= R; ++i) { int sy = y + i; if (sy >= 0 && sy < H) v += kernel[i + R] * pass[(size_t)sy * W + x]; }
                    blur[(size_t)y * W + x] = v;
                }
            std::vector<uint8_t> level((size_t)W * H, 0);
            int top = 0;
            for (size_t i = 0; i < level.size(); ++i)
            {
                if (line[i]) continue;
                int l = (int)(blur[i] * 255.f + 0.5f) / GLOW_STEP; // (0: less than 8 / 255 - not drawn)
                level[i] = (uint8_t)std::min(l, 31);
                top = std::max(top, (int)level[i]);
            }
            for (int l = 1; l <= top; ++l)
            {
                std::vector<Globals::Rect> rects = Rects(W, H, [&](int x, int y) { return level[(size_t)y * W + x] == l; });
                if (rects.empty()) continue;
                float alpha = (float)(l * GLOW_STEP + GLOW_STEP / 2) / 255.f;
                art.glow.push_back(std::make_pair(alpha, CSurface::GL_CreateMultiRectPrimitive(rects, GL_Color(1.f, 1.f, 1.f, 1.f))));
            }
            std::vector<Globals::Rect> rects = Rects(W, H, [&](int x, int y) { return line[(size_t)y * W + x] != 0; });
            if (!rects.empty()) art.line = CSurface::GL_CreateMultiRectPrimitive(rects, GL_Color(1.f, 1.f, 1.f, 1.f));
            return art;
        }
    }

    // Multiverse's own menu entries (the game PvP is played with) are 28 px letters in pale blue-white with a blue glow,
    // ours were 32 px in vanilla's warm white (seen side by side 2026-12-04): drawn at 7/8 size in Multiverse's colours.
    const float MENU_SCALE = 0.875f;
    const int MENU_DY = 7; // (so the letters' top is 20 px into the 58 px row, as Multiverse's)

    int MenuWordWidth(const std::string &word) { return (int)((TextWidth(word) + 2 * MARGIN) * MENU_SCALE + 0.5f); }

    void MenuWord(const std::string &word, int x, int y, int state)
    {
        Art &art = ArtOf(word);
        // The colours of FTL's three pictures: _off, _on, _select2 (the glow is the same warm white for the last two).
        // Multiverse's colours (read off its OPTIONS / QUIT on screen): letters 226,226,255, glow 0,120,200; under the
        // mouse FTL's yellow with a warm glow; inactive greyed.
        GL_Color glow = state == 0 ? GL_Color(90.f / 255.f, 100.f / 255.f, 120.f / 255.f, 1.f)
                      : state == 2 ? GL_Color(1.f, 1.f, 238.f / 255.f, 1.f)
                                   : GL_Color(0.f, 120.f / 255.f, 200.f / 255.f, 1.f);
        GL_Color line = state == 0 ? GL_Color(153.f / 255.f, 153.f / 255.f, 160.f / 255.f, 1.f)
                      : state == 2 ? GL_Color(1.f, 230.f / 255.f, 94.f / 255.f, 1.f)
                                   : GL_Color(226.f / 255.f, 226.f / 255.f, 1.f, 1.f);
        CSurface::GL_PushMatrix();
        CSurface::GL_Translate((float)x, (float)(y + MENU_DY));
        CSurface::GL_Scale(MENU_SCALE, MENU_SCALE, 1.f);
        for (const auto &g : art.glow) CSurface::GL_RenderPrimitiveWithColor(g.second, GL_Color(glow.r, glow.g, glow.b, g.first));
        if (art.line) CSurface::GL_RenderPrimitiveWithColor(art.line, line);
        CSurface::GL_PopMatrix();
        CSurface::GL_SetColor(COLOR_WHITE);
    }
}
