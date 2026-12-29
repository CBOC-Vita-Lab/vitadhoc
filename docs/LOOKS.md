# Looks: what every console offers

Everything below is in the in-app menus; nothing needs a file edit. The wording is the
same everywhere: **Ambient glow**, **LCD colours**, **LCD ghosting**, **Scanlines**,
**LCD grid**. Every strength is a 0..10 scale (0 is off, 10 is the strongest) and the
same number looks the same in the main app and in both players (the scales are built the
same way; nothing here has run on a Vita).

| Look | Main app (GBA, GB, GBC, NES, WonderSwan) | Players (SNES, Genesis / Mega Drive, Master System, Game Gear, SG-1000) |
|---|---|---|
| Ambient glow | 0..10 (0 black bars, 5 default) | 0..10 (5 default) |
| LCD colours | GBA: vivid / GBA screen / GBA screen, dark; GBC: vivid / GBC screen; GB: its own palette choice; WonderSwan: vivid / WonderSwan screen; NES: "NTSC colours" (vivid / NTSC) | Game Gear: On/Off; the others show their console's colours unchanged |
| LCD ghosting | 0..10 on GBA, GB, GBC and WonderSwan | Game Gear 0..10 |
| Scanlines | 0..10, independent of the grid | 0..10 |
| LCD grid | 0..10, independent of the scanlines | 0..10 |
| CRT mask | 0..10 | 0..10 |
| CRT curve | 0..10 (0 off, default) | 0..10 (0 off, default) |
| Custom bezels | PNGs per console and per game | the same files and choices |

Defaults (improvements on, tastes off): Ambient glow 5, LCD colours "GBA screen" for the GBA
and "GBC screen" for the GBC (the other consoles raw), LCD ghosting 0, Scanlines 0, LCD grid 0.

Scanlines and LCD grid used to be one exclusive Video filter in the main app with one
strength. They are two rows now. Old settings are carried over once: filter LCD grid became
LCD grid at the old strength (the old 1..10 scale kept, so the look is the same), filter
Scanlines became Scanlines the same way, and the filter became Sharp bilinear. The old
ambient modes became glow 5 (art or game picture) or 0 (off); the old ghosting On
became 5. Per-game files carry over the same way. The art-only / art-else-game choice of the glow
is no longer a menu row (it stays a config key).

## CRT curve

Display > **CRT curve** bends the finished picture like a tube, with rounded, darkened corners.
The default is 0 (off): it is a matter of taste. It is drawn as a mesh of about 1,900 points for
each layer (picture, LCD/scanline pattern, CRT mask) and a 234-point rim; there is no extra
shader or full-screen pass. The Zapper's aim is corrected for the bend. Screenshots and
save-state pictures stay flat. With the CRT mask on, its stripes stay straight and only the
outline bends.

## Custom bezels

Copy PNGs to `ux0:data/GBAdhoc/overlays/`, then choose one under Display (in the players: Picture) >
**Bezel**. A preview is shown in the menu. The first of these that exists
is used:

1. the choice made for the game,
2. `<game name>.png` (the ROM's file name without its extension),
3. the choice made for the console,
4. `<console>.png`: `gba`, `gb`, `gbc`, `nes`, `ws`, `snes`, `md`, `sms`, `gg`, `sg` or `scd`.

Choosing Off shows none. Choices are kept in `overlays/choice.ini`.

Any size is scaled to 960x544. A file over 8 MB, over 4096 pixels on a side or over about
2.4 million pixels (2048x1200; half of that at 16 bits a channel) is refused, as is a broken one;
the log says why. It is loaded on
its own thread. The list holds 64 files, with names up to 63 characters.

**Fit picture to bezel**: if the PNG has a see-through window (alpha), the picture is sized to
fit inside it. The window must be at least 200x140 and shut on two facing sides by solid art (a
soft vignette or reflection is not a window). A two-screen
link view does not use the window. To have the window match, design the PNG at 960x544.

## GBA colours default (decision)

The GBA's own screen was unlit and dim, so its games were drawn with saturated colours that look
washed out and too bright on a modern screen. The GBA colour setting "GBA screen" mutes
and shifts them back. gpSP's own default is off, but its libretro option is a taste choice; the Vita's
screen is a small OLED/LCD held close, where raw GBA colours are noticeably harsh. On
the twin renders of the test game (host x86, not a Vita) the raw picture is the more
glaring one, so the default is "GBA screen". Changing it is one row (Settings > Display >
LCD colours). The decision rests on those renders and on what was found about the
frontends; no number from a Vita backs it.

## Screenshots

Pictures for the owner are produced off-repo. The main app's shots come from the app's host
twin (host x86), whose software backend really draws the grid, scanlines, ghosting, colours
and glow with the same formulas. Player shots are SIMULATED (the same formulas applied to a test
frame) and marked in the file name; they show the intended look, not a Vita capture.
