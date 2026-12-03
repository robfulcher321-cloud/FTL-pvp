# FTL PvP - the UI redesign (branch `pvp-ui`)

Robert, 2026-12-04: the PvP menu and every PvP overlay should look like part of FTL, not "console boxes";
the main menu should offer only HOST GAME, JOIN GAME, OPTIONS, QUIT; no JUMP button.

**Nobody has seen any of this running.** It was written without a Windows toolchain and without the game: every
changed file passes a syntax check against the Win32 headers (`syncheck.sh`), and nothing more. What was checked
against FTL itself is said below, and so is what was not. Presentation only: no rule, timer, message or protocol
changed. The one new action is the menu's HANGAR entry (see "Logic touched").

## How it is drawn now

One small kit, `src/features/pvp/PvpUi.h` / `PvpUi.cpp` (`namespace pvpui`), and every PvP screen goes through it.

| Piece | What it is | FTL part used |
|---|---|---|
| `Window` | the frame of a screen or panel | FTL's `WindowFrame` (constructor `0x578c90`, `Draw(x, y)` `0x579af0`), i.e. `img/window_base.png`, `window_outline.png`, `window_mask.png` - the frame of the event box, the store, the info boxes. One frame is kept per size. |
| `Button` | every button of ours | the look of FTL's `TextButton`: a block with cut corners in Hyperspace's `g_defaultTextButtonColors` (off-white 235,245,229; grey 164,171,160 when it cannot be pressed; yellow 255,230,94 under the mouse; dark label 25,49,51), label in FTL's button font (63, or 62 / 10 when it does not fit). Pressed in (1 px down, darker) while the mouse button is down and for 160 ms after. A button that is "on" (READY given, the side you bet on, OTHER SHIPS open) is green. |
| `Plate` | a thin box (strips, tags) | drawn, in the style of FTL's small boxes: cut corners, a 2 px edge in FTL's off-white (or red / a player's colour), dark inside. Used where a window frame with its glow is too big. |
| `Slot`, `Row` | a cell or a clickable row in a window | drawn: dark, 2 px edge; a `Row` gets FTL's yellow edge under the mouse and moves 1 px on the click |
| `Field` | a text box | drawn: a slot with FTL's yellow edge and a blinking `_` while typed in |
| `Bar` | a health bar | drawn: dark slot, 1 px edge, green / yellow / red fill |
| `PrintTitle` | big words (VICTORY, 3-2-1, the winner) | FTL's outlined font 64 (the font of FTL's buttons and titles), scaled |
| `MenuWord` | HOST GAME, JOIN GAME, HANGAR in the main menu | FTL's menu buttons are pictures (`img/main_menus/start_on.png` ...). FTL has none for these words, so the same lettering is built at start: the letters as 4 px cells (read off FTL's own pictures), the glow as a Gaussian blur of sigma 4.5 px, the three colours of FTL's `_on` / `_off` / `_select2` pictures. |

Fonts are FTL's own through `freetype::easy_print`: 10 (small text), 12 and 13 (text, headings), 24 (window titles),
62 / 63 (button labels), 64 (title lettering). `Mod Files/fonts.png` shows them.

Colours: FTL's off-white for text and frames, grey for quiet text, FTL's yellow for "under the mouse / selected",
green for good, red for bad. Because the button colours are Hyperspace's `g_defaultTextButtonColors`, a mod that
recolours FTL's buttons in `hyperspace.xml` recolours ours too.

Checked against FTL's files (the vanilla `ftl.dat` on the build machine):
- the menu lettering: the letters built for "STATS" are pixel-identical to FTL's `stats_on.png`, and the computed
  glow is within 7/255 of the picture's everywhere (mean 1.5/255);
- the menu column: x 1200 right edge, y 275 + 58 n, hit box 2 px inside (read from `MainMenu::Open` and
  `MainMenu::UpdateButtonLanguage` in FTLGame.exe 1.6.9);
- `WindowFrame` puts its art 7 px outside the rectangle it is given (read from its constructor).

## Screen by screen

### Main menu (PvP run)
- **Before:** FTL's whole menu (Continue, New Game, Tutorial, Stats, Options, Credits, Quit) plus a flat blue box at
  the top left with "FTL PVP x.y", HOST GAME and JOIN GAME.
- **Now:** FTL's own menu column reads **HOST GAME, JOIN GAME, OPTIONS, QUIT** and nothing else. No box.
  OPTIONS and QUIT are FTL's own buttons (OPTIONS in its usual place, QUIT moved up under it). HOST GAME and JOIN
  GAME are FTL `Button` objects in the menu's own list, so FTL's own code puts the mouse on them (same hover, same
  cursor); their picture is `pvpui::MenuWord`. They do what the old HOST / JOIN did (same `DoAct`).
  The build ("FTL PVP 0.15.1") is a small grey line above the column; a problem ("still checking the game data",
  a failed host or join) is a red-edged plate under the column.
- Between runs of a round the column reads **HANGAR, OPTIONS, QUIT**; with a direct 1v1 link up (mode=auto / host /
  join) too. While a screen of ours is up (join, lobby, draft, game over) the column is empty.
- **How:** `MenuLayout` in `PvpOrgGame.cpp` rebuilds `MainMenu::buttons` every frame; FTL draws, hovers and clicks
  only what is in that list, so the hidden entries cannot be clicked either. Hooks: `MainMenu::OnRender`,
  `MouseMove`, `MouseClick` (to keep the list right), `Button::OnRender` (to draw our three words).
- **Unsure:**
  - **Multiverse's menu art.** The lettering copies vanilla FTL's pictures. If Multiverse ships its own
    `img/main_menus/*` in another style, HOST GAME / JOIN GAME will not match OPTIONS / QUIT. I had only
    Multiverse's Data zip, not its Assets, so I could not look.
  - Whether Multiverse's title screen has art where the column or the plates now are.
  - `Button::OnRender` is hooked for every image button in the game (a pointer comparison, then FTL's own code).
  - The colour tint FTL puts over the menu while Options is open should dim our words too (FTL's
    `GL_RenderPrimitiveWithColor` multiplies by the tint); not seen.
  - Two FTL `Button` objects are made without pictures and only ever drawn by our hook.

### JUMP button
- **Before:** FTL's FTL-drive button was on screen (the jump map behind it was already locked).
- **Now:** not drawn, no hover, no click, wherever the jump map is locked (in a fight, in the shop).
  `FTLButton::OnRender / MouseMove / MouseClick` hooks in `PvpArena.cpp`, innermost (priority 9999), so what
  other hooks draw from there (Hyperspace's event buttons, which Multiverse uses) stays.
- **Unsure:** what the top bar looks like with the button gone (a gap between the hull bar and SHIP / STORE).
  The pilot / engines pull-out goes with it (`RenderPullout` is called from `FTLButton::OnRender` in the exe).

### Join game
- **Before:** flat panel, the games as flat buttons, the address in a flat button.
- **Now:** FTL window titled JOIN GAME; your name in a text box; each game a row (yellow edge under the mouse,
  grey when it cannot be joined); the address in a text box with JOIN beside it; BACK. Window 800 x 588 at 240, 66.

### Lobby
- **Before:** flat panel with flat boxes for the slots and flat +/- buttons.
- **Now:** FTL window "PVP LOBBY - name" (940 x 640 at 170, 40); slots as cells (yours with the bright edge); the
  colour squares get a yellow edge under the mouse; settings with small FTL buttons; START GAME / READY / LEAVE as
  FTL buttons (START GAME grey until it can start; READY green once given, label "READY (UNDO)").
- **Unsure:** the small "-50" / "+10" buttons are 36 px wide; their labels fall back to the small font if the
  button font does not fit - how they read needs a look.

### Ship draft and its hangar preview
- **Now:** FTL window; the three ships as cells (yellow edge under the mouse, your pick in your colour); INFO /
  TAKE THIS SHIP as FTL buttons; the description in a cell. The preview's bar at the top of the hangar is a plate
  (the gap there is too low for a window frame).

### Round screen (menu, between runs) and Game over
- **Now:** FTL windows; the table with a divider under its headings and your line in faint yellow; WATCH / LEAVE /
  BACK TO LOBBY as FTL buttons; the winner in FTL's title lettering in the winner's colour.
  The round screen's text says HANGAR where it said NEW GAME.

### Shop panel (left of the store)
- **Before:** flat box at 8, 296.
- **Now:** FTL window at 10, 296 (316 x 272; 234 in a direct 1v1); the timer right-aligned in the title line, red
  under 10 s; OPEN SHOP / READY / OTHER SHIPS as FTL buttons; READY green when given.
- **REROLL** in the store window: same place (left of the store's own close button), now an FTL button.
- **Unsure:** the frame's glow reaches 7 px further out than the old box - check it against the crew list above
  and the bottom bar below.

### Round strip, timers, "ready n of m"
- **Now:** a plate (cut corners, off-white edge) in the same place as before (top centre; under FTL's top bar in
  the shop), same text. WATCH A FIGHT beside it is an FTL button.

### 3-2-1
- **Before:** black rectangle, "GET READY", a scaled number in font 24.
- **Now:** a small FTL window (240 x 184, centre), GET READY in the button font, the number in the title lettering,
  yellow, shrinking and fading through its second as before.

### VICTORY / DEFEAT
- **Now:** FTL window (440 x 128 at 420, 108), the word in the title lettering at twice its size, green or red;
  "waiting for n more fights" under it. "BOTH SHIPS LOST" is drawn at single size (it would not fit).

### Health-bar stack
- **Now:** a plate at the same place (left edge under the crew list; right edge in the shop); for each player the
  NAME above a bar, the number at the right. You: name and bar edge in your colour, faint tint behind. The player
  you are facing: red name, red outline. Eliminated: grey, "OUT". No title, no AI row. A row that can be clicked to
  watch lights up yellow under the mouse and moves on the click.
- **Unsure:** rows are 28 px (were 24), so eight players are 232 px tall.

### Betting, sudden-death banner, ghost tag, OTHER SHIPS, name tags
- Betting: FTL window, FTL buttons, the side you bet on green.
- Sudden death: a red-edged plate across the middle, red text.
- Ghost tag: a plate edged in the ghost's colour.
- OTHER SHIPS: FTL window over the store, PREV / NEXT / CLOSE as FTL buttons.
- Name tags over the ships: see-through tag with a thin edge in the player's colour.

## Not restyled
- **The spectating bar** (`PvpSpectate.cpp`): left alone on purpose, the picture stream is being replaced.
  It still uses the old flat `PvpUiButtonState`.
- **The status lines** `PvpHooks.cpp` prints (top right; under the enemy window in a fight): FTL's font, no box.
- `PvpModeDialog.cpp`, the `CApp::OnInit` hook, the updater: not touched, as asked.

## Logic touched
- **HANGAR** (`A_HANGAR` in `PvpOrgGame.cpp`): with New Game gone, a round without a drafted ship and the direct
  1v1 modes need another way into FTL's hangar. HANGAR calls `MainMenu::OpenShipBuilder()` - what
  `StepRunStart` already calls for a drafted ship, and what New Game ends in. Difference from New Game: no
  "overwrite your saved run?" question when the PvP copy has a saved run. The on-screen hints say HANGAR.
- Button labels: "READY  (click to undo)" became "READY (UNDO)" to fit the button font.
- Nothing else. The test interface's actions go through the same `DoAct` / `SetReady` / `DoReroll` as before, and
  `state.org.buttons` now also lists HOST GAME / JOIN GAME / HANGAR with their place in the menu column.

## What most needs a look on screen
1. The main menu with Multiverse loaded: do HOST GAME / JOIN GAME match OPTIONS / QUIT; hover (yellow), click;
   OPTIONS opens and returns; QUIT quits; the menu in Solo is FTL's untouched.
2. That the game starts at all: new hooks on `Button::OnRender`, `MainMenu::OnRender / MouseMove / MouseClick`,
   `FTLButton::OnRender / MouseMove / MouseClick`.
3. Text on the FTL buttons: the button fonts 62 / 63 in the dark label colour, and whether labels sit in the
   middle (the line heights are estimates from `fonts.png`).
4. FTL window frames drawn from `MouseControl::OnRender` (they use the stencil buffer): the lobby, the shop
   panel, VICTORY, the 3-2-1.
5. mode=auto (Robert's test config): once the two copies are linked the menu reads HANGAR / OPTIONS / QUIT and
   the lobby panel is an FTL window at the left (40, 250).
6. The top bar without JUMP.
7. Positions: shop panel against the crew list; health-bar stack; the strip in the shop.
