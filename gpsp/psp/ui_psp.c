/* ui_psp.c — native UI v2.
 *
 * v1 was a debug-grade panel menu.  v2 is the release face of the build:
 * a themed full-screen UI (gradient page, header/footer bars, accent
 * selection), a game-gallery ROM browser with box art, and a sectioned
 * settings screen.  The CONTRACT with main_psp.c is unchanged: same
 * ui_action enum, same entry points, same demo hooks — the overhaul is
 * confined to presentation and to one new config bit (osd_wireless).
 *
 * BOX ART: `<appdir>/boxart/<rom-name-minus-extension>.bmp`, uncompressed
 * 24/32-bpp BMP, any size (nearest-resampled to 112x112 at load).  BMP,
 * not PNG, deliberately: this tree carries no inflate/PNG code and the
 * GE eats raw RGB565 directly.  A ROM with no art gets a styled template
 * card, so a mixed folder still looks intentional.  Art is cached in a
 * small malloc'd pool that exists ONLY while the browser is on screen —
 * the in-game UI never touches it, so session RAM is untouched.
 */
#ifdef VITA
/* THE PS VITA (and its Linux host twin, gpsp/vita/host).  This file is the
 * Vita's UI too: the PSP SDK surface it uses comes from vita/pspcompat.h,
 * the drawing from vita/video_vita.c -- the same video_psp.h API, in the
 * same 480x272 coordinates, rasterised at 960x544 -- and what main_psp.c
 * provides on the PSP is listed in vita/ui_host_hooks.h.  Every Vita
 * difference below is an #ifdef VITA; with VITA undefined this file is the
 * PSP's, unchanged. */
/* Include <dirent.h> before pspcompat.h so VitaSDK <psp2/io/dirent.h>
 * (pulled in later by ui_vita_online.h) precedes pspcompat.h's macros. */
#include <dirent.h>
#define PSPCOMPAT_KERNEL_CALLS   /* Share game data's clock and sleeps */
#include "pspcompat.h"
#include <stdlib.h>
#else
#include <pspkernel.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspiofilemgr.h>
#endif

#include <stdio.h>
#include <string.h>
#include <strings.h>
#ifdef __APPLE__
/* macOS (the host twin): no <malloc.h>, no memalign(); the block is freed by free() */
#include <stdlib.h>
static inline void *memalign(size_t al, size_t n)
{
   void *p = NULL;
   return posix_memalign(&p, al, n) == 0 ? p : NULL;
}
#else
#include <malloc.h>
#endif

#include "ui_psp.h"
#ifndef VITA
#include "mgift_net.h"
#endif
#include "video_psp.h"
#include "stb_image.h"
#include "osd_psp.h"
#include "config_psp.h"
#include "rom_paths.h"
#include "state_slots.h"
#include "sidecar.h"
#include "font_8x16.h"
#include "fe_favs.h"
#include "fe_evt.h"
#include "fe_host.h"
#include "../gbcore/gbcore.h"       /* GBCORE_PALETTE_*: Game Boy colours */
#ifdef VITA
#include "video_vita.h"
#include "menu_diag.h"
#include "play_log.h"
#include "../../playerkit/src/pk_m3u.h"   /* .m3u disc lists (Sega CD) */
#include "ra_vita.h"
#include "plat.h"
#include "vback.h"
#include "pk_nfc.h"          /* UTF-8 names (playerkit/src): pk_nfc_lite, pk_u8_* */
/* the byte offset where the character before s[n] starts (a cut never splits one) */
#define UI_PREV_CHAR(s, n) ((int)(pk_u8_prev((s), (s) + (n)) - (s)))
#define UI_DIAG_BEGIN() md_begin()
#define UI_DIAG_END(stage, t) md_end(stage, t)
#include "ui_host_hooks.h"
#include "fe_util.h"         /* fe_crc32: the list's CRC in rom_scan */
#include "i18n.h"            /* tr(): the interface languages */
#else
#define UI_PREV_CHAR(s, n) ((n) - 1)
#define UI_DIAG_BEGIN() 0ull
#define UI_DIAG_END(stage, t) ((void)(t))
#include "transport_adhoc.h"
#endif
#include "ambient_look.h"
#ifndef VITA
#include <psppower.h>   /* the header battery (ov_battery) */
#endif
#include "room_label.h"
#include "link_games.h"
#include "fe_linkmode.h"
#include "fe_gblink.h"      /* FE_GBLINK_FL_*: Fast link, as a session runs it */
#ifdef VITA
#include "artfetch.h"        /* Settings > Covers */
static void art_dir_cache_invalidate(void);
#endif
#ifdef GPSP_CHEATS
#include "fe_cheats.h"
#endif

/* ----- the words and calls that differ by console --------------------------
 * UI_DEV / UI_DEVS name the console in a sentence; UI_DUMP_EXT is what a
 * frame dump is written as (vid_dump_ge picks the format from it). */
#ifdef VITA
#define UI_DEV        "Vita"
#define UI_DEVS       "Vitas"
#define UI_APP        "VitAdhoc"
#define UI_SHELL_NAME "the LiveArea"
#define UI_RADIO_OFF  "Wi-Fi is off"
#define UI_DUMP_EXT   ".png"
/* The few hints the PSP still spells with letters use the symbols here. */
#define UI_KEY_X      VID_GLYPH_X
#define UI_KEY_O      VID_GLYPH_O
/* The PSP's blocking room scan and its Wireless screens are not compiled
 * here (vita/ui_vita_play.h replaces them), and its stored-connection list
 * (Mystery Gift) does not exist. */
#define mgnet_config_count()                0
/* A GPU texture made from a buffer this file owns must be dropped when the
 * buffer is rewritten without a D-cache writeback, or freed. */
#define UI_TEX_GONE(p, bytes) \
   do { if (p) vid_tex_invalidate((p), (size_t)(bytes)); } while (0)
#else
#define UI_DEV        "PSP"
#define UI_DEVS       "PSPs"
#define UI_APP        "GBAdhoc"
#define UI_SHELL_NAME "the XMB"
#define UI_RADIO_OFF  "WLAN switch is OFF"
#define UI_DUMP_EXT   ".bmp"
#define UI_KEY_X      "X"
#define UI_KEY_O      "O"
#define UI_TEX_GONE(p, bytes) do { } while (0)
#endif

/* ----- the front panel (PS Vita) ------------------------------------------
 * vita/ui_vita_touch.h.  The screens below say where their rows and hints
 * are through these; on the PSP they are nothing at all. */
#ifdef VITA
#include "cheats_vita.h"
#include "ui_vita_touch.h"
#include "gbkind.h"           /* which Game Boy a .gb / .gbc file is */
#include "ui_vita_md.h"          /* ui_sega_two_ok (also included again below: guarded) */
#define UI_TCH_ROW(id, x, y, w, h)  tch_row((id), (x), (y), (w), (h))
#define UI_TCH_BTN(b, x, y, w, h)   tch_btn((b), (x), (y), (w), (h))
/* A row of the overlay's 24 px bands, 22 px apart: text y -> its box. */
#define UI_TCH_BAND(id, y, w)       tch_row((id), 0, vid_band_y((y), 24) + 1, \
                                            (w), 22)
#else
#define UI_TCH_ROW(id, x, y, w, h)  ((void)0)
#define UI_TCH_BTN(b, x, y, w, h)   ((void)0)
#define UI_TCH_BAND(id, y, w)       ((void)0)
#endif
#ifdef VITA
#include "ui_vita_style.h"           /* VitAdhoc's look (vstyle.h) */
#define UI_APP_NAME "VitAdhoc"
#else
#define UI_APP_NAME "GBAdhoc"
#endif

/* ----- theme (libretro RGB565) ------------------------------------------- */
/* Themed palette (RGB565, R in the high bits — rgb565_to_abgr converts for
 * the GE).  Every draw call goes through the C_* macros, so pointing g_thm
 * at a different palette reskins the entire UI in one assignment; page()
 * re-reads g_pcfg.theme each frame, which is what makes the Settings toggle
 * apply live.  The harness's black-background override (g_theme_black) sits
 * above this and only claims the page background.
 *
 * `title` is the header-bar text (both themes keep a dark header, so it
 * stays white); `sel` is selected-row/selected-card text, which must flip
 * to near-black on the light page — the one place the two roles diverge. */
typedef struct {
   uint16_t bg_top, bg_bot, hdr_top, hdr_bot, accent, accent_dk,
            title, sel, item, dim, value, warn, card, shadow;
} ui_theme;

/* Backgrounds are FLAT.  A full-screen ramp has only 32 steps of blue to
 * spend at RGB565, so it bands; with the GE dither that used to be on it
 * stippled as well.  Depth comes from translucent surfaces over a solid
 * field instead -- the same call RetroShell PSP makes. */
/* Monochrome by design: greys carry structure, and the ONE saturated
 * thing on screen is the box art.  A coloured chrome competes with it. */
/* GREY MEANS g6 == r5 * 2, ALWAYS.
 *
 * RGB565 gives green SIX bits and red/blue five, so the obvious encoding of a
 * grey -- r=v>>3, g=v>>2, b=v>>3 -- puts green a fraction higher than red and
 * blue once the hardware expands the channels back out.  It is invisible in
 * the midtones and clearly green in the darkest ones: #0E0E0E encoded that way
 * decodes to #080C08, a +4 green cast, and a PSP Go's panel shows it.
 *
 * So the darks are written as exact neutrals (g6 = 2 * r5) rather than as the
 * closest encoding of a hex triple.  Black, dark grey, white accents. */
/* THE VITA'S SECONDARY GREYS ARE READABLE GREYS.  The PSP's #6B6B6B "dim"
 * is 3.9:1 on pure black and under 2:1 on the scrimmed game frame of a
 * bright game -- and on the Vita it carries sentences (the help line under
 * Settings, the Play together explanations, the cheat notes).  So here the
 * two secondary roles are lifted until both clear 4.5:1 (WCAG's figure for
 * body text) on the darkest-allowed backdrop of OV_UNDER_DARK below, and
 * ov_backdrop holds the backdrop to that.  The order of the roles is the
 * design's: selected, value, item, value-at-rest, dim.
 *   dark:   dim #9C9C9C (4.8:1 on #303030), dim accent #ADADAD (5.9:1)
 *   light:  dim #525252 (4.7:1 on #C9C9C9), dim accent #4A4A4A (5.3:1)   */
#ifdef VITA
#define THM_DK_ACCENT_DK 0xAD55
#define THM_DK_DIM       0x9CD3
#define THM_LT_ACCENT_DK 0x4A49
#define THM_LT_DIM       0x528A
#else
#define THM_DK_ACCENT_DK 0x8C51
#define THM_DK_DIM       0x6B4D
#define THM_LT_ACCENT_DK 0x6B4D
#define THM_LT_DIM       0x8C71
#endif
#ifdef VITA
/* VitAdhoc's dark theme is the home screen's navy (vita/ui_vita_style.h),
 * not black: the game's blacks stand out of it, and every page, old and
 * new, is one family. */
static const ui_theme THM_DARK = {
   0x0043, 0x0043,           /* #070B18 navy field                        */
   0x10C6, 0x10C6,           /* #101833 header                            */
   0xFFFF, 0xADB9,           /* white accent / #AEB6CA dim accent         */
   0xFFFF, 0xFFFF,           /* header title / selected text: white       */
   0xCE9C, 0x94D6, 0xEF7E,   /* #CDD3E0 item / #9099B0 dim / #E9EDF6 value*/
   0xFFFF,                   /* warn                                      */
   0x1928, 0x0000            /* #1A2444 card body / black shadow          */
};
#else
static const ui_theme THM_DARK = {
   0x0000, 0x0000,           /* pure black field                          */
   0x1082, 0x1082,           /* #101010 header bar   (r5 2, g6 4, b5 2)   */
   0xFFFF, THM_DK_ACCENT_DK, /* white accent / #8B8B8B dim accent         */
   0xFFFF, 0xFFFF,           /* header title / selected text: white       */
   0xCE59, THM_DK_DIM, 0xEF5D, /* #C9C9C9 item / #6B6B6B dim / #E8E8E8 value*/
   0xFFFF,                   /* warn: white -- the words carry the alarm  */
   0x18C3, 0x0000            /* #181818 card body / black shadow          */
};
#endif

static const ui_theme THM_LIGHT = {
   0xF79E, 0xF79E,           /* #F2F2F0 flat off-white                    */
   0xE71C, 0xE71C,           /* #E3E3E1 header bar                        */
   0x0000, THM_LT_ACCENT_DK, /* black accent / #6B6B6B dim accent         */
   0x0000, 0x0000,           /* header title / selected text: black       */
   0x2945, THM_LT_DIM, 0x1082, /* #2B2B2B item / #8C8C8C dim / #101010 value*/
   0x0000,                   /* warn                                      */
   0xFFFF, 0xAD55            /* white card body / #A8A8A8 shadow (neutral)*/
};

#ifdef VITA
/* HIGH CONTRAST (Settings > Interface > High contrast): the same two themes
 * with a pure black / pure white field, white / black text for every role
 * and the secondary greys lifted to 14:1 or better (#DDDDDD on black,
 * #202020 on white); the glyphs themselves are pushed further in
 * video_vita_text.c vv_text_tint. */
static const ui_theme THM_DARK_HC = {
   0x0000, 0x0000,           /* black field                               */
   0x2104, 0x2104,           /* #202020 header                            */
   0xFFFF, 0xDEFB,           /* white accent / #DDDDDD dim accent         */
   0xFFFF, 0xFFFF,           /* title / selected: white                   */
   0xFFFF, 0xDEFB, 0xFFFF,   /* item white / dim #DDDDDD / value white    */
   0xFFFF,                   /* warn                                      */
   0x1082, 0x0000            /* #101010 card / black shadow               */
};
static const ui_theme THM_LIGHT_HC = {
   0xFFFF, 0xFFFF,           /* white field                               */
   0xDEFB, 0xDEFB,           /* #DDDDDD header                            */
   0x0000, 0x2104,           /* black accent / #202020 dim accent         */
   0x0000, 0x0000,           /* title / selected: black                   */
   0x0000, 0x2104, 0x0000,   /* item black / dim #202020 / value black    */
   0x0000,                   /* warn                                      */
   0xFFFF, 0x8410            /* white card / #808080 shadow               */
};
#define UI_THEME() (g_pcfg.contrast \
   ? (g_pcfg.theme == 1 ? &THM_LIGHT_HC : &THM_DARK_HC) \
   : (g_pcfg.theme == 1 ? &THM_LIGHT : &THM_DARK))
#else
#define UI_THEME() (g_pcfg.theme == 1 ? &THM_LIGHT : &THM_DARK)
#endif

static const ui_theme *g_thm = &THM_DARK;

#define C_BG_TOP    (g_thm->bg_top)
#define C_BG_BOT    (g_thm->bg_bot)
#define C_HDR_TOP   (g_thm->hdr_top)
#define C_HDR_BOT   (g_thm->hdr_bot)
#define C_ACCENT    (g_thm->accent)
#define C_ACCENT_DK (g_thm->accent_dk)
#define C_TITLE     (g_thm->title)
#define C_SEL       (g_thm->sel)
#define C_ITEM      (g_thm->item)
#define C_DIM       (g_thm->dim)
#define C_VALUE     (g_thm->value)
#define C_WARN      (g_thm->warn)
#define C_CARD      (g_thm->card)
#define C_SHADOW    (g_thm->shadow)

/* ----- console skins ------------------------------------------------------ */
/* The chrome stays monochrome (see above: the box art is the one saturated
 * thing on screen).  A console gets ONE colour, spent in exactly three
 * places -- the header badge, the 3 px selection edge, and the favourite
 * star -- plus a palette that appears only on the badge's 2 px stripe and
 * in the TRIANGLE flare.  GBA is its indigo shell; GB is the DMG's four
 * green-grey shades, which are also the palette a GB game draws in; GBC is
 * the five translucent shell colours, with teal as the accent because
 * Atomic Purple sits too close to the GBA indigo to read as a change.
 *
 * Each has a light-theme accent: the dark ones vanish on the off-white page.
 * Indexed by fe_console_t: GBA, GB, GBC, SNES, NES, WS, then the four Sega ones. */
#define RGB565(r, g, b) \
   ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))

typedef struct {
   const char *id;          /* "GBA" -- the badge and the flare caption    */
   const char *full;        /* "Game Boy Advance" -- the flare caption     */
   const char *ext;         /* "gba" -- the empty-state message            */
   uint16_t    accent;      /* badge text, selection edge, star            */
   uint16_t    pal[5];      /* badge stripe and flare bands, in order      */
   int         pal_n;
   int         cart_wide;   /* GBA carts are wider than tall; GB/GBC tall  */
} ui_skin;

static const ui_skin SKIN_DARK[FE_CONSOLE_COUNT] = {
   { "GBA", "Game Boy Advance", "gba", RGB565(0x8F, 0x80, 0xFF),
     { RGB565(0x2E, 0x24, 0x72), RGB565(0x5B, 0x4B, 0xC4),
       RGB565(0x8F, 0x80, 0xFF), 0, 0 }, 3, 1 },
   { "GB",  "Game Boy",         "gb",  RGB565(0x9B, 0xBC, 0x0F),
     { RGB565(0x0F, 0x38, 0x0F), RGB565(0x30, 0x62, 0x30),
       RGB565(0x8B, 0xAC, 0x0F), RGB565(0x9B, 0xBC, 0x0F), 0 }, 4, 0 },
   { "GBC", "Game Boy Color",   "gbc", RGB565(0x2F, 0xD6, 0xC8),
     { RGB565(0xE8, 0x38, 0x6D), RGB565(0xF5, 0xC5, 0x18),
       RGB565(0x7D, 0xCB, 0x2F), RGB565(0x1F, 0xB8, 0xB0),
       RGB565(0x7B, 0x4F, 0xD8) }, 5, 0 },
   { "SNES", "Super Nintendo",  "sfc", RGB565(0xFF, 0x7A, 0x5C),
     { RGB565(0x6E, 0x1E, 0x2A), RGB565(0xC0, 0x39, 0x2B),
       RGB565(0xFF, 0x7A, 0x5C), 0, 0 }, 3, 1 },
   /* The NES: the grey of its case with the red of its logo.  A neutral,
    * because the other four already took indigo, green, teal and coral. */
   { "NES", "NES", "nes", RGB565(0xC9, 0xCE, 0xD8),
     { RGB565(0x3A, 0x3D, 0x45), RGB565(0xE6, 0x00, 0x12),
       RGB565(0xC9, 0xCE, 0xD8), 0, 0 }, 3, 0 },
   /* The WonderSwan (and Color): amber, the one warm hue the others left */
   { "WS", "WonderSwan", "ws", RGB565(0xF2, 0xB1, 0x34),
     { RGB565(0x4A, 0x32, 0x0A), RGB565(0xB8, 0x7A, 0x12),
       RGB565(0xF2, 0xB1, 0x34), 0, 0 }, 3, 1 },   /* 2.0: the four Sega consoles (md.bin), one hue each: azure, rose, violet, orange */
   { "Genesis", "Sega Genesis / Mega Drive", "md", RGB565(0x4F, 0xA3, 0xFF),
     { RGB565(0x0E, 0x1F, 0x3F), RGB565(0x2B, 0x5F, 0xA8),
       RGB565(0x4F, 0xA3, 0xFF), 0, 0 }, 3, 0 },
   { "SMS", "Master System", "sms", RGB565(0xF2, 0x55, 0x7F),
     { RGB565(0x3F, 0x0E, 0x1D), RGB565(0xA8, 0x32, 0x52),
       RGB565(0xF2, 0x55, 0x7F), 0, 0 }, 3, 0 },
   { "GG", "Game Gear", "gg", RGB565(0xB5, 0x7C, 0xFF),
     { RGB565(0x24, 0x13, 0x3F), RGB565(0x6B, 0x3F, 0xA8),
       RGB565(0xB5, 0x7C, 0xFF), 0, 0 }, 3, 1 },
   { "SG-1000", "SG-1000", "sg", RGB565(0xFF, 0x9B, 0x3D),
     { RGB565(0x3F, 0x23, 0x08), RGB565(0xA8, 0x60, 0x1F),
       RGB565(0xFF, 0x9B, 0x3D), 0, 0 }, 3, 0 },
   /* the Sega CD: lime, the hue of its logo's disc glow; none of the others has it */
   { "Sega CD", "Sega CD / Mega CD", "scd", RGB565(0xC8, 0xE0, 0x3C),
     { RGB565(0x2B, 0x33, 0x0A), RGB565(0x7C, 0x96, 0x1C),
       RGB565(0xC8, 0xE0, 0x3C), 0, 0 }, 3, 0 },
};

/* Light accents are DARK: they are read as text on the badge's pale plate
 * (~#DDDAF4 for GBA), and 4.5:1 there needs a colour around L* 30. */
static const ui_skin SKIN_LIGHT[FE_CONSOLE_COUNT] = {
   { "GBA", "Game Boy Advance", "gba", RGB565(0x3B, 0x2D, 0xA4),
     { RGB565(0x2E, 0x24, 0x72), RGB565(0x5B, 0x4B, 0xC4),
       RGB565(0x8F, 0x80, 0xFF), 0, 0 }, 3, 1 },
   { "GB",  "Game Boy",         "gb",  RGB565(0x2E, 0x56, 0x12),
     { RGB565(0x0F, 0x38, 0x0F), RGB565(0x30, 0x62, 0x30),
       RGB565(0x8B, 0xAC, 0x0F), RGB565(0x9B, 0xBC, 0x0F), 0 }, 4, 0 },
   { "GBC", "Game Boy Color",   "gbc", RGB565(0x0A, 0x6C, 0x66),
     { RGB565(0xE8, 0x38, 0x6D), RGB565(0xF5, 0xC5, 0x18),
       RGB565(0x7D, 0xCB, 0x2F), RGB565(0x1F, 0xB8, 0xB0),
       RGB565(0x7B, 0x4F, 0xD8) }, 5, 0 },
   { "SNES", "Super Nintendo",  "sfc", RGB565(0xA3, 0x1D, 0x12),
     { RGB565(0x6E, 0x1E, 0x2A), RGB565(0xC0, 0x39, 0x2B),
       RGB565(0xFF, 0x7A, 0x5C), 0, 0 }, 3, 1 },
   { "NES", "NES", "nes", RGB565(0x4A, 0x4F, 0x5B),
     { RGB565(0x3A, 0x3D, 0x45), RGB565(0xE6, 0x00, 0x12),
       RGB565(0xC9, 0xCE, 0xD8), 0, 0 }, 3, 0 },
   { "WS", "WonderSwan", "ws", RGB565(0x7A, 0x52, 0x00),
     { RGB565(0x4A, 0x32, 0x0A), RGB565(0xB8, 0x7A, 0x12),
       RGB565(0xF2, 0xB1, 0x34), 0, 0 }, 3, 1 },   /* 2.0: the four Sega consoles (md.bin), one hue each: azure, rose, violet, orange */
   { "Genesis", "Sega Genesis / Mega Drive", "md", RGB565(0x1C, 0x5F, 0xB8),
     { RGB565(0x0E, 0x1F, 0x3F), RGB565(0x2B, 0x5F, 0xA8),
       RGB565(0x4F, 0xA3, 0xFF), 0, 0 }, 3, 0 },
   { "SMS", "Master System", "sms", RGB565(0xA8, 0x1E, 0x45),
     { RGB565(0x3F, 0x0E, 0x1D), RGB565(0xA8, 0x32, 0x52),
       RGB565(0xF2, 0x55, 0x7F), 0, 0 }, 3, 0 },
   { "GG", "Game Gear", "gg", RGB565(0x6A, 0x2F, 0xB8),
     { RGB565(0x24, 0x13, 0x3F), RGB565(0x6B, 0x3F, 0xA8),
       RGB565(0xB5, 0x7C, 0xFF), 0, 0 }, 3, 1 },
   { "SG-1000", "SG-1000", "sg", RGB565(0x9A, 0x4A, 0x00),
     { RGB565(0x3F, 0x23, 0x08), RGB565(0xA8, 0x60, 0x1F),
       RGB565(0xFF, 0x9B, 0x3D), 0, 0 }, 3, 0 },
   { "Sega CD", "Sega CD / Mega CD", "scd", RGB565(0x55, 0x66, 0x00),
     { RGB565(0x2B, 0x33, 0x0A), RGB565(0x7C, 0x96, 0x1C),
       RGB565(0xC8, 0xE0, 0x3C), 0, 0 }, 3, 0 },
};

static const ui_skin *skin_of(int console)
{
   if (console < FE_CONSOLE_GBA || console >= FE_CONSOLE_COUNT)
      console = FE_CONSOLE_GBA;
   return (g_pcfg.theme == 1 ? SKIN_LIGHT : SKIN_DARK) + console;
}

/* The active console's accent; the browser's fourth colour macro. */
#define C_CON (skin_of(g_pcfg.console)->accent)

/* ----- the header row: browser shells and the loading screen -----------
 * ONE geometry, so the wordmark and the console card never move between
 * the browser and ROM load (docs/UI-OVERLAY.md §12.3).  The card is the
 * rightmost thing in the row, on the header's 460 margin; the browser keeps
 * its TRIANGLE hint left of it (TRIANGLE switches console) and the loading
 * screen keeps its busy ring in that place.
 * The wordmark's 24 rows are centred on the card's 20: 7 + 12 = 9 + 10. */
#define HDR_LOGO_X   20
#define HDR_LOGO_Y   7
#define HDR_CARD_R   460     /* the card's right edge                      */
#define HDR_CARD_Y   9
#define HDR_CARD_H   20
#define HDR_TEXT_Y   11      /* a line of vid_text in the header row       */
#define HDR_RING_DX  13      /* ring centre, left of the card's left edge  */

static int hdr_card_w(const ui_skin *s)
{
   return 8 + vid_text_w(s->id) + 8;
}

/* The console card: a translucent plate in the console colour, its name,
 * and the palette as a 2 px stripe along the bottom.  `scale` 256 = 1:1;
 * the TRIANGLE flare lands it at 1.35x (g_fx_badge).  Returns the card's
 * left edge at 1:1, which is where the TRIANGLE hint / busy ring hang. */
static int hdr_card(const ui_skin *s, int scale)
{
   int bw = hdr_card_w(s), x = HDR_CARD_R - bw, k;
   int sw = (bw * scale) >> 8, sh = (HDR_CARD_H * scale) >> 8;
   int bx = x + bw / 2 - sw / 2, by = HDR_CARD_Y + HDR_CARD_H / 2 - sh / 2;
   vid_rect(bx, by, sw, sh, s->accent, g_pcfg.theme == 1 ? 36 : 48);
   for (k = 0; k < s->pal_n; k++)
      vid_rect(bx + (k * sw) / s->pal_n, by + sh - 2,
               ((k + 1) * sw) / s->pal_n - (k * sw) / s->pal_n, 2,
               s->pal[k], 255);
   vid_text(x + 8, HDR_TEXT_Y, s->id, s->accent);
   return x;
}

/* The busy ring, eight dots chasing at 10 Hz, in the TRIANGLE hint's place
 * left of the card. */
static void hdr_ring(int card_x, unsigned now, uint16_t col)
{
   static const signed char ring[8][2] = {
      {0,-7}, {5,-5}, {7,0}, {5,5}, {0,7}, {-5,5}, {-7,0}, {-5,-5}
   };
   int i, cx = card_x - HDR_RING_DX, cy = HDR_CARD_Y + HDR_CARD_H / 2;
   for (i = 0; i < 8; i++)
      vid_rect(cx + ring[i][0] - 1, cy + ring[i][1] - 1, 3, 3, col,
               50 + 25 * ((i + 8 - (now / 100000) % 8) % 8));
}

/* "Quit to game list": the hold and the crossfade (ui_return_*, below). */
static void ret_scan_tick(void);
static int  g_ret_on;

/* a -> b by t/256, per channel.  The GE has no text alpha (the font is a
 * coverage texture modulated by an opaque vertex colour), so text that has
 * to fade is drawn in a colour walked toward the background instead. */
static uint16_t mix565(uint16_t a, uint16_t b, int t)
{
   int ar = (a >> 11) & 31, ag = (a >> 5) & 63, ab = a & 31;
   int br = (b >> 11) & 31, bg = (b >> 5) & 63, bb = b & 31;
   if (t <= 0) return a;
   if (t >= 256) return b;
   ar += ((br - ar) * t) >> 8;
   ag += ((bg - ag) * t) >> 8;
   ab += ((bb - ab) * t) >> 8;
   return (uint16_t)((ar << 11) | (ag << 5) | ab);
}

/* ----- state -------------------------------------------------------------- */
enum { SCR_MENU, SCR_SETTINGS, SCR_WIRELESS, SCR_SCAN, SCR_MGIFT,
       SCR_STATE_SLOTS, SCR_CONTROLS, SCR_HOST, SCR_JOINASK, SCR_CHEATS
#ifdef VITA
       /* The Vita's own pages (vita/ui_vita_play.h, ui_vita_cheats.h).
        * SCR_WIRELESS is its Play together page; SCR_SCAN and SCR_JOINASK
        * are never entered.  SCR_CHEATS is the Vita's own cheats page there
        * (the PSP's is compiled only with GPSP_CHEATS). */
       , SCR_JOIN, SCR_ADDR, SCR_ADHOC, SCR_LOCAL, SCR_CONN, SCR_HELP,
       SCR_CHEAT_ADD, SCR_RA,
       /* 2.0 online play (vita/ui_vita_online.h): the code pad, the room card */
       SCR_ONLINE_CODE, SCR_ONLINE_CARD,
       /* Search memory (vita/ui_vita_cheats.h) */
       SCR_CHEAT_SEARCH,
       /* 2.0: Settings > Controls > Button test (vita/ui_vita_btntest.h) */
       SCR_BTNTEST
#endif
     };

static int g_active;
static int g_screen;
static int g_cursor;
static int g_settings_dirty;
static int g_set_scroll;      /* SETTINGS list scroll, px (see set_row_y) */
/* Browser Settings: 1 = Share game data, 2 = the room list was chosen. */
static int g_share_req;
#ifdef VITA
static int g_cover_req;      /* Settings > Cover picture: X pressed        */
static int g_cover_row;      /* 0 no game, 1 automatic, 2 a cover of its own */
static int g_bubble_req;     /* Settings > Home screen icon: X pressed     */
static int g_bubble_row;     /* 0 no game, 1 none, 2 it has one            */
int bubble_offered(void);    /* this console can make them (bubble_app.h)  */
#endif
static char g_state_base[PSP_FILE_PATH_CAP];
static int g_state_slot = 1;
static int g_ss_top, g_shelf_top;   /* the first slot on screen (scrolling) */
static int g_browser_state_open;
static int g_ui_shell;                    /* 0 = Shelf, 1 = Marquee */
#ifdef VITA
static int g_ui_home;                     /* the home screen instead (Vita) */
#endif
static int g_browser_state_slot = 1;
/* Shelf delete (docs/CONTROL-REMAP.md section 11): the slot whose delete is
 * waiting for X (0 = none), and the panel's one-line report of the last one,
 * kept until the next press. */
static int  g_shelf_del;
static char g_shelf_note[32];
/* State-shelf slide, 0 (closed) .. PANEL_FRAMES (open), eased at draw time.
 * It was a linear 26 px/frame step that also stat()ed all five slots and
 * read a thumbnail from the stick on the same frames -- Memory Stick I/O
 * inside an animation is what made it stutter. */
#define PANEL_FRAMES 11
static int g_browser_panel_t;
/* Which slots have a state file, filled once by browser_rom_has_state()
 * when the shelf opens, so drawing never touches the stick. */
static unsigned char g_browser_state_exists[PSP_STATE_SLOT_COUNT];
static uint16_t *g_browser_previews;
static unsigned char g_browser_preview_status[PSP_STATE_SLOT_COUNT];
static int g_browser_preview_rom = -1;

static unsigned g_prev_pad;
static int g_rep_timer;
#ifdef VITA
static unsigned g_vframe;            /* UI frames drawn: the pages' clock   */
#endif

static char g_join_group[9];

/* ---- the overlay's state (docs/UI-OVERLAY.md; drawn by ov_*, below) ---- */
#define OV_OPEN_FRAMES 8       /* the menu's opening transition          */
#define OV_SCRIM       170     /* menu, slots, wireless                  */
#define OV_SCRIM_DENSE 200     /* settings, controls: long lists         */
#define OV_RAMP_Y      (VID_SCR_H - 120)
#define OV_PLATE_Y     (VID_SCR_H - FTR_H)

static const uint16_t *g_ov_frame;          /* the snapshot, or NULL      */
static int   g_ov_fw = 240, g_ov_fh = 160;   /* its size in texels         */
static uint16_t *g_ov_full;                 /* harness: 480x272 at 512    */
static uint16_t *g_ov_thumbs;               /* 5 x 64x64, or NULL         */
static int   g_set_fresh;                   /* Settings just opened */
static int   g_scr_from;                    /* the screen screen_to left */
static int   g_ov_browse;                   /* browser Settings: art bake */
static int   g_ov_open_k = OV_OPEN_FRAMES;   /* frames into the transition */
static int   g_ov_linked;                   /* a session is up            */
static char  g_ov_title[100];               /* the game's name            */
/* Per slot: 0 no state, 1 a state (no preview), 2 a state and its preview.
 * Filled ONCE when the slots screen opens -- never per frame: a stat per
 * slot per frame is Memory Stick I/O inside the draw loop. */
static unsigned char g_ov_slot[PSP_STATE_SLOT_COUNT];
/* 2.0: per slot, 1 = locked (a padlock; no overwrite, no delete) and 1 = a
 * .bak holds what the last save replaced (Undo); and whether a state load
 * can be undone (Game.st0.undo).  Same stats as the slot's, same scan. */
static unsigned char g_ov_lock[PSP_STATE_SLOT_COUNT];
static unsigned char g_ov_bak[PSP_STATE_SLOT_COUNT];
static int  g_ov_undo_load;
/* Each state's time, "3 Oct 2026, 14:32", from the same stat (st_mtime): no
 * extra I/O and no new bytes on the card.  "" = empty slot. */
static char g_ov_stamp[PSP_STATE_SLOT_COUNT][24];
static int  g_ov_used;                      /* slots holding a state      */
/* THE SAVE STATES PAGE (docs/UI-OVERLAY.md section 13).  A question on the
 * plate -- 0 none, SLOT_ASK_DELETE or SLOT_ASK_OVERWRITE -- for the slot
 * g_slot_ask_n; while it is up X answers it and any other key keeps the
 * slot.  The plate that reports what happened is cleared by the next key. */
enum { SLOT_ASK_DELETE = 1, SLOT_ASK_OVERWRITE = 2, SLOT_ASK_UNDO = 3 };
static int  g_slot_ask;
static int  g_slot_ask_n;
static char g_slot_note[48];
static int  g_slot_saving;                  /* slot a UI_ACT_SAVESTATE is for */
static int  g_slots_dirty;                  /* rescan on the next frame   */
/* The full preview: ONE slot's .shot, read lazily into the VRAM texture
 * (vid_shot_tex) once the cursor has rested OV_SHOT_DWELL frames -- more
 * than the d-pad's 5-frame repeat, so a held d-pad never reads. */
#define OV_SHOT_DWELL 6
static int  g_ov_shot_slot = -1;            /* slot index the texture holds */
static int  g_ov_shot_w, g_ov_shot_h;       /* 240x160 or 160x144          */
static int  g_ov_dwell;                     /* frames the cursor has rested */
/* A read was tried and there is no usable .shot (a 3.1 state): the panel
 * says so under the 2x thumbnail.  Reset by every scan. */
static unsigned char g_ov_shot_none[PSP_STATE_SLOT_COUNT];
static int  g_shot_probe;                   /* harness: price the read once */



void ui_set_state_base(const char *slot1_path)
{
   if (slot1_path)
      snprintf(g_state_base, sizeof(g_state_base), "%s", slot1_path);
   else
      g_state_base[0] = '\0';
}

int ui_state_slot(void)
{
   return g_state_slot;
}

#ifndef VITA
/* scan results */
static char g_scan_groups[8][9];
static int  g_scan_count = -1;   /* -1 = not scanned yet */
#endif

/* ---- link mode (docs/GBA-LINK-UI.md) -------------------------------------
 * The running game as the Wireless menus need it (ui_set_game), the
 * per-game override file (ui_linkmode_load; BSS, like the favourites), and
 * the session as main_psp.c reports it (ui_set_link). */
static char g_game_code[5];          /* GBA header code, "" on GB/GBC     */
static char g_game_gbtitle[17];      /* GB cartridge title                 */
static char g_game_key[FE_LINKMODE_NAME];  /* linkmode.txt key             */
static int  g_cable_ready;           /* this boot can host by cable        */
static fe_linkmode g_lm;             /* linkmode.txt, ~13 KB BSS           */
static char g_lm_dir[144];           /* where it lives (roms/)             */
static int  g_lm_loaded;
static int  g_host_cable;            /* the last Host's mode               */
static ui_link_view g_link;          /* the session, per frame             */
static char g_link_room[ROOM_LABEL_CAP];
static char g_link_game[64];
#ifdef VITA
static char g_link_peer[24];         /* the other player's name            */
static char g_link_online_code[8];   /* the Online room's code, "" until up */
static char g_link_error[112];       /* why the last start failed, or ""   */
#endif
#ifndef VITA
static char g_scan_note[96];         /* the scan list's plate, or ""       */
static char g_ask_group[2][9];       /* Join room N found both: cable, adapter */
#endif
/* Browser Settings: the highlighted game's key and code (read once when
 * the page opens; "" = no game highlighted). */
static char g_bset_key[FE_LINKMODE_NAME];
static char g_bset_code[5];
static int  g_bset_have;

/* main_psp.c: re-applies the session chip after the OSD toggle changes. */
extern void osd_session_chip_refresh(void);

/* ----- demo (harness self-drive) ------------------------------------------ */
typedef struct { unsigned pad; unsigned char hold, gap; } demo_step;
#define DEMO_DUMP 0xFFFFFFFFu
static const demo_step demo_script[] = {
   { 0,               30, 0 },   /* settle on menu     */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_0: the menu  */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states     */
   { PSP_CTRL_CROSS,   2, 5 },   /* open the page (slot 1) */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 2          */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 3          */
   { 0,               10, 0 },   /* rest: the dwell's read lands */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_1: slot 3 (fixtures: .thumb only) */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 4 (empty)  */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_2: the empty slot */
   { PSP_CTRL_SQUARE,  2, 14 },  /* save slot 4: the page stays */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_3: "Slot 4 saved", its picture */
   { PSP_CTRL_UP,      2, 4 },   /* -> slot 3          */
   { PSP_CTRL_TRIANGLE, 2, 4 },  /* delete?            */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_4: the delete question */
   { PSP_CTRL_CIRCLE,  2, 4 },   /* keep it            */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 4          */
   { PSP_CTRL_SQUARE,  2, 4 },   /* overwrite?         */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_5: the overwrite question */
   { PSP_CTRL_CIRCLE,  2, 4 },   /* keep it            */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to the menu (cursor -> Resume) */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states     */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Wireless        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Settings        */
   { PSP_CTRL_CROSS,   2, 8 },   /* enter settings     */
   /* Settings now starts at Room; move through Link mode and Session
    * overlay to Video scale and cycle through all three scale modes. */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Link mode       */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Session overlay */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Video scale     */
   { PSP_CTRL_RIGHT,   2, 4 },   /* cycle scale        */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_6: settings  */
   { PSP_CTRL_RIGHT,   2, 4 },
   { PSP_CTRL_RIGHT,   2, 4 },
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to menu (cursor -> Resume) */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states     */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Wireless        */
   { PSP_CTRL_CROSS,   2, 8 },   /* enter wireless     */
   { DEMO_DUMP,        1, 0 },   /* ge_ui_7: wireless  */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back (cursor -> Resume) */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states     */
   { PSP_CTRL_CROSS,   2, 5 },   /* open the page (slot 1) */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 2          */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 3          */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 4, saved above */
   { PSP_CTRL_CROSS,   2, 10 },  /* load it: the menu closes (demo ends) */
};
/* ui_controls_demo=1: Settings > Controls end to end (docs/CONTROL-REMAP.md).
 * Cursor arithmetic assumes the harness build's table (no catch self-test
 * row).  Every step is a real pad press through the same capture code a
 * player's thumb drives. */
static const demo_step ctl_demo_script[] = {
   { 0,               30, 0 },   /* settle on menu                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Wireless                           */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Settings                           */
   { PSP_CTRL_CROSS,   2, 8 },   /* enter settings (cursor: Room)    */
   { PSP_CTRL_UP,      2, 6 },   /* wraps to the last row: Controls       */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_0: Settings, Controls row      */
   { PSP_CTRL_CROSS,   2, 10 },  /* open Controls (cursor: A)             */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_1: the default table           */
   { PSP_CTRL_DOWN,    2, 4 },   /* B                                     */
   { PSP_CTRL_DOWN,    2, 4 },   /* L                                     */
   { PSP_CTRL_DOWN,    2, 4 },   /* R                                     */
   { PSP_CTRL_DOWN,    2, 4 },   /* Start                                 */
   { PSP_CTRL_DOWN,    2, 4 },   /* Select                                */
   { PSP_CTRL_DOWN,    2, 4 },   /* Up                                    */
   { PSP_CTRL_DOWN,    2, 4 },   /* Down                                  */
   { PSP_CTRL_DOWN,    2, 4 },   /* Left                                  */
   { PSP_CTRL_DOWN,    2, 4 },   /* Right                                 */
   { PSP_CTRL_DOWN,    2, 4 },   /* Turbo buttons (the row to its page)   */
   { PSP_CTRL_DOWN,    2, 4 },   /* Fast-forward (top of SHORTCUTS)       */
   { PSP_CTRL_DOWN,    2, 4 },   /* Video preset                          */
   { PSP_CTRL_SQUARE,  2, 8 },   /* unbind it: Triangle no longer resizes */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_2: Video preset = none         */
   { PSP_CTRL_DOWN,    2, 4 },   /* Quick save                            */
   { PSP_CTRL_DOWN,    2, 4 },   /* Quick load                            */
   { PSP_CTRL_DOWN,    2, 4 },   /* Screenshot                            */
   { PSP_CTRL_CROSS,   2, 12 },  /* capture...                            */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_3: the capture prompt          */
   { PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER, 8, 10 },  /* a chord: L+R    */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_4: Screenshot = L+R            */
   { PSP_CTRL_UP,      2, 4 },   /* Quick load                            */
   { PSP_CTRL_UP,      2, 4 },   /* Quick save                            */
   { PSP_CTRL_UP,      2, 4 },   /* Video preset                          */
   { PSP_CTRL_UP,      2, 4 },   /* Fast-forward                          */
   { PSP_CTRL_UP,      2, 4 },   /* Turbo buttons                         */
   { PSP_CTRL_UP,      2, 4 },   /* Right                                 */
   { PSP_CTRL_UP,      2, 4 },   /* Left                                  */
   { PSP_CTRL_UP,      2, 4 },   /* Down                                  */
   { PSP_CTRL_UP,      2, 4 },   /* Up                                    */
   { PSP_CTRL_UP,      2, 4 },   /* Select                                */
   { PSP_CTRL_UP,      2, 4 },   /* Start                                 */
   { PSP_CTRL_UP,      2, 4 },   /* R                                     */
   { PSP_CTRL_UP,      2, 4 },   /* L                                     */
   { PSP_CTRL_UP,      2, 4 },   /* B                                     */
   { PSP_CTRL_UP,      2, 4 },   /* A                                     */
   { PSP_CTRL_CROSS,   2, 12 },  /* capture A...                          */
   { PSP_CTRL_SQUARE,  4, 10 },  /* ...Square: steals Fast-forward        */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_5: the steal, and its note     */
   { PSP_CTRL_UP,      2, 6 },   /* wraps to Reset (fixed rows skipped)   */
   { PSP_CTRL_CROSS,   2, 6 },   /* arm                                   */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_6: confirm prompt              */
   { PSP_CTRL_CROSS,   2, 8 },   /* reset                                 */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_7: back to the defaults        */
   /* The design's two states, exactly (docs/UI-OVERLAY.md): capture on
    * Fast-forward, then the conflict when Triangle is taken from another
    * row.  Then both rows are put back. */
   { PSP_CTRL_DOWN,    2, 4 },   /* wraps to A                            */
   { PSP_CTRL_RIGHT,   2, 4 },   /* across the columns: Fast-forward      */
   { PSP_CTRL_CROSS,   2, 12 },  /* capture Fast-forward...               */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_8: the capture chip and plate  */
   { PSP_CTRL_TRIANGLE, 4, 10 }, /* ...Triangle: taken from Video preset  */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_9: the conflict plate          */
   { PSP_CTRL_TRIANGLE, 2, 6 },  /* Fast-forward back to its default      */
   { PSP_CTRL_DOWN,    2, 4 },   /* Video preset (the plate is read)      */
   { PSP_CTRL_TRIANGLE, 2, 6 },  /* back to Triangle                      */
   { PSP_CTRL_LEFT,    2, 4 },   /* across, same row: B                   */
   { DEMO_DUMP,        1, 0 },   /* ge_ctl_10: defaults, cursor on B      */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to Settings                      */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to the menu (cursor: Resume)     */
   { PSP_CTRL_CROSS,   2, 8 },   /* resume                                */
};

/* ui_controls_demo=3: the menu-button toggle (docs/CONTROL-REMAP.md section
 * 10).  From A, UP wraps to Reset and UP again lands on Menu: the fixed
 * Home/Quit row between them is not a stop. */
static const demo_step cth_demo_script[] = {
   { 0,               30, 0 },   /* settle on menu                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Wireless                           */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Settings                           */
   { PSP_CTRL_CROSS,   2, 8 },   /* enter settings                        */
   { PSP_CTRL_UP,      2, 6 },   /* wraps to Controls                     */
   { PSP_CTRL_CROSS,   2, 10 },  /* open Controls (cursor: A)             */
   { PSP_CTRL_UP,      2, 4 },   /* wraps to Reset                        */
   { PSP_CTRL_UP,      2, 4 },   /* Menu (Home/Quit is not a stop)        */
   { DEMO_DUMP,        1, 0 },   /* ge_cth_0: the value on the card       */
   { PSP_CTRL_CROSS,   2, 8 },   /* flip it                               */
   { DEMO_DUMP,        1, 0 },   /* ge_cth_1: flipped, and its plate      */
   { PSP_CTRL_DOWN,    2, 4 },   /* Reset (the plate is read)             */
   { PSP_CTRL_UP,      2, 4 },   /* Menu again                            */
   { DEMO_DUMP,        1, 0 },   /* ge_cth_2: the footer for this row     */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to Settings: saves               */
   { DEMO_DUMP,        1, 0 },   /* ge_cth_3: Button mapping custom/default */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to the menu                      */
   { PSP_CTRL_CROSS,   2, 8 },   /* resume                                */
};

/* ui_controls_demo=4: delete a save state in game (section 11). */
static const demo_step del_demo_script[] = {
   { 0,               30, 0 },   /* settle on menu                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states                        */
   { PSP_CTRL_CROSS,   2, 8 },   /* open the page (cursor: slot 1)        */
   { DEMO_DUMP,        1, 0 },   /* ge_del_0: empty slot 1, no triangle   */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> slot 2                             */
   { PSP_CTRL_SQUARE,  2, 12 },  /* save slot 2 (the page stays)          */
   { DEMO_DUMP,        1, 0 },   /* ge_del_1: slot 2 saved, its plate     */
   { PSP_CTRL_TRIANGLE, 2, 6 },  /* ask                                   */
   { DEMO_DUMP,        1, 0 },   /* ge_del_2: the question on the plate   */
   { PSP_CTRL_CIRCLE,  2, 6 },   /* keep it: O answers, it does not leave */
   { DEMO_DUMP,        1, 0 },   /* ge_del_3: still saved, still here     */
   { PSP_CTRL_TRIANGLE, 2, 6 },  /* ask again                             */
   { PSP_CTRL_CROSS,   2, 10 },  /* delete                                */
   { DEMO_DUMP,        1, 0 },   /* ge_del_4: slot 2 empty, the report    */
   { PSP_CTRL_TRIANGLE, 2, 6 },  /* on an empty slot: nothing to ask      */
   { DEMO_DUMP,        1, 0 },   /* ge_del_5: no question                 */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to the menu                      */
   { PSP_CTRL_CROSS,   2, 8 },   /* resume                                */
};

/* ui_controls_demo=6: the Turbo buttons page (docs/CONTROL-REMAP.md section
 * 13).  Turbo A goes on Triangle at 30 a second, Toggle; Turbo B on Square,
 * left at 15 and Hold; both steals are said on the plate. */
static const demo_step tb_demo_script[] = {
   { 0,               30, 0 },   /* settle on menu                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Wireless                           */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Settings                           */
   { PSP_CTRL_CROSS,   2, 8 },   /* enter settings                        */
   { PSP_CTRL_UP,      2, 6 },   /* wraps to Controls                     */
   { PSP_CTRL_CROSS,   2, 10 },  /* open Controls (cursor: A)             */
   { PSP_CTRL_DOWN,    2, 4 },   /* B                                     */
   { PSP_CTRL_DOWN,    2, 4 },   /* L                                     */
   { PSP_CTRL_DOWN,    2, 4 },   /* R                                     */
   { PSP_CTRL_DOWN,    2, 4 },   /* Start                                 */
   { PSP_CTRL_DOWN,    2, 4 },   /* Select                                */
   { PSP_CTRL_DOWN,    2, 4 },   /* Up                                    */
   { PSP_CTRL_DOWN,    2, 4 },   /* Down                                  */
   { PSP_CTRL_DOWN,    2, 4 },   /* Left                                  */
   { PSP_CTRL_DOWN,    2, 4 },   /* Right                                 */
   { PSP_CTRL_DOWN,    2, 4 },   /* Turbo buttons                         */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_0: the row, nothing set         */
   { PSP_CTRL_CROSS,   2, 10 },  /* open the page (cursor: Turbo A)       */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_1: all unbound, 15, Hold        */
   { PSP_CTRL_CROSS,   2, 12 },  /* capture Turbo A...                    */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_2: the capture chip and plate   */
   { PSP_CTRL_TRIANGLE, 4, 10 }, /* ...Triangle: taken from Video preset  */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_3: bound, and the conflict plate */
   { PSP_CTRL_RIGHT,   2, 4 },   /* -> its rate                           */
   { PSP_CTRL_CROSS,   2, 6 },   /* 15 -> 30                              */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_4: the rate cell and its help   */
   { PSP_CTRL_RIGHT,   2, 4 },   /* -> its mode                           */
   { PSP_CTRL_CROSS,   2, 6 },   /* Hold -> Toggle                        */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_5: the mode cell and its help   */
   { PSP_CTRL_DOWN,    2, 4 },   /* Turbo A (2)                           */
   { PSP_CTRL_DOWN,    2, 4 },   /* Turbo B                               */
   { PSP_CTRL_RIGHT,   2, 4 },   /* wraps to its button                   */
   { PSP_CTRL_CROSS,   2, 12 },  /* capture Turbo B...                    */
   { PSP_CTRL_SQUARE,  4, 10 },  /* ...Square: taken from Fast-forward    */
   { PSP_CTRL_DOWN,    2, 4 },   /* Turbo B (2) (the plate is read)       */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_6: two set, each its own way    */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to Controls (cursor: the row)    */
   { DEMO_DUMP,        1, 0 },   /* ge_tb_7: "2 set", the two blank rows  */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to Settings: saves               */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to the menu                      */
   { PSP_CTRL_CROSS,   2, 8 },   /* resume                                */
};

/* ui_controls_demo=7 (REWIND builds, CONFIG.INI rewind = 1): the "Rewind
 * length" row of Settings in each of its three values.  From Room, UP wraps
 * to Button mapping, then Thumbstick, then (the CONTROLS header is not a
 * stop) Rewind length. */
static const demo_step rwl_demo_script[] = {
   { 0,               30, 0 },   /* settle on menu                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Wireless                           */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Settings                           */
   { PSP_CTRL_CROSS,   2, 8 },   /* enter settings                        */
   { PSP_CTRL_UP,      2, 6 },   /* wraps to Button mapping               */
   { PSP_CTRL_UP,      2, 6 },   /* Thumbstick                            */
   { PSP_CTRL_UP,      2, 6 },   /* Rewind length                         */
   { DEMO_DUMP,        1, 0 },   /* ge_rwl_0: the value on the card       */
   { PSP_CTRL_RIGHT,   2, 6 },
   { DEMO_DUMP,        1, 0 },   /* ge_rwl_1: the next                    */
   { PSP_CTRL_RIGHT,   2, 6 },
   { DEMO_DUMP,        1, 0 },   /* ge_rwl_2: the third                   */
   { PSP_CTRL_RIGHT,   2, 6 },   /* back to the first                     */
   { PSP_CTRL_UP,      2, 6 },   /* Rewind (the on/off row)               */
   { DEMO_DUMP,        1, 0 },   /* ge_rwl_3: the two rows, ordinary footer */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to the menu: saves               */
   { PSP_CTRL_CROSS,   2, 8 },   /* resume                                */
};

/* ui_controls_demo=2 (with browser=1): the same page reached from the ROM
 * browser's START settings, which run their own loop (browser_settings). */
static const demo_step ctl_bdemo_script[] = {
   { 0,               20, 0 },   /* settle on settings (cursor: Room) */
   { PSP_CTRL_UP,      2, 6 },   /* wraps to Controls                      */
   { DEMO_DUMP,        1, 0 },   /* ge_ctlb_0: browser settings            */
   { PSP_CTRL_CROSS,   2, 10 },  /* open Controls                          */
   { DEMO_DUMP,        1, 0 },   /* ge_ctlb_1: the page, from the browser  */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to settings                       */
   { PSP_CTRL_CIRCLE,  2, 8 },   /* back to the browser                    */
};

/* ui_controls_demo=5 / harness inproc_via_menu: the player's own way out,
 * Quit to game list from the menu (docs/INPROC-RETURN.md). */
static const demo_step quit_demo_script[] = {
   { 0,               20, 0 },   /* settle on menu                        */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Save states (one row since 3.5)    */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Wireless                           */
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Settings                           */
#ifdef GPSP_CHEATS
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Cheats                             */
#endif
   { PSP_CTRL_DOWN,    2, 4 },   /* -> Quit to game list                  */
   { DEMO_DUMP,        1, 0 },   /* ge_quit_0: the menu, on the row       */
   { PSP_CTRL_CROSS,   2, 4 },   /* quit                                  */
};

static const demo_step *g_demo_steps = demo_script;
static int g_demo_len = (int)(sizeof(demo_script) / sizeof(demo_script[0]));
static const char *g_demo_prefix = "ge_ui";
static int g_demo_on = -1;       /* -1 idle, else script index */
static int g_demo_dump_pending;  /* a DEMO_DUMP waits for the frame's draw */
static int g_demo_phase;         /* frames left in hold(+)/gap(-) */

/* Asset-shoot arm (README screenshots): when set, the ROM browser dumps the
 * gallery after the box art settles and auto-picks the current game, so a
 * ui_demo run needs no human input from cold boot to finished dump set. */
static int g_ui_shots;
void ui_demo_shots(void) { g_ui_shots = 1; }

/* Page background: black is the HARNESS identity, the slate gradient the
 * playable's.  Runtime-overridable (ui_theme_black=0) so the asset shoot can
 * photograph the playable look from the harness-channel build. */
#if defined(GPSP_PLAYABLE) || defined(VITA)
static int g_theme_black = 0;      /* (the Vita's pages are the navy theme) */
#else
static int g_theme_black = 1;
#endif
void ui_set_theme_black(int b) { if (b >= 0) g_theme_black = b ? 1 : 0; }

void ui_demo_start(void)
{
   g_demo_steps = demo_script;
   g_demo_len = (int)(sizeof(demo_script) / sizeof(demo_script[0]));
   g_demo_prefix = "ge_ui";
   g_demo_on = 0;
   g_demo_phase = 0;
   fe_evt("ui_demo_start");
}

static int g_ctl_bdemo;        /* 1 = armed for the browser, 2 = pick next */
void ui_controls_browser_demo(void) { g_ctl_bdemo = 1; }

static void ctl_bdemo_start(void)
{
   g_demo_steps = ctl_bdemo_script;
   g_demo_len = (int)(sizeof(ctl_bdemo_script) / sizeof(ctl_bdemo_script[0]));
   g_demo_prefix = "ge_ctlb";
   g_demo_on = 0;
   g_demo_phase = 0;
   fe_evt("ui_demo_start script=controls_browser");
}

void ui_controls_demo_start(void)
{
   g_demo_steps = ctl_demo_script;
   g_demo_len = (int)(sizeof(ctl_demo_script) / sizeof(ctl_demo_script[0]));
   g_demo_prefix = "ge_ctl";
   g_demo_on = 0;
   g_demo_phase = 0;
   fe_evt("ui_demo_start script=controls");
}

void ui_home_demo_start(int which)
{
   if (which == 7)
   {
      g_demo_steps = rwl_demo_script;
      g_demo_len = (int)(sizeof(rwl_demo_script) / sizeof(rwl_demo_script[0]));
      g_demo_prefix = "ge_rwl";
   }
   else if (which == 6)
   {
      g_demo_steps = tb_demo_script;
      g_demo_len = (int)(sizeof(tb_demo_script) / sizeof(tb_demo_script[0]));
      g_demo_prefix = "ge_tb";
   }
   else if (which == 5)
   {
      g_demo_steps = quit_demo_script;
      g_demo_len = (int)(sizeof(quit_demo_script) /
                         sizeof(quit_demo_script[0]));
      g_demo_prefix = "ge_quit";
   }
   else if (which == 4)
   {
      g_demo_steps = del_demo_script;
      g_demo_len = (int)(sizeof(del_demo_script) / sizeof(del_demo_script[0]));
      g_demo_prefix = "ge_del";
   }
   else
   {
      g_demo_steps = cth_demo_script;
      g_demo_len = (int)(sizeof(cth_demo_script) / sizeof(cth_demo_script[0]));
      g_demo_prefix = "ge_cth";
   }
   g_demo_on = 0;
   g_demo_phase = 0;
   fe_evt("ui_demo_start script=%s", which == 7 ? "rewind_length" : which == 6 ? "turbo" : which == 5 ? "quit" :
          which == 4 ? "delete" : "menu_button");
}

int ui_demo_running(void)
{
   return g_demo_on >= 0;
}

static unsigned demo_pad(void)
{
   const demo_step *s;
   if (g_demo_on < 0)
      return 0;
   if (g_demo_on >= g_demo_len)
   {
      g_demo_on = -1;
      fe_evt("ui_demo_done");
      return 0;
   }
   s = &g_demo_steps[g_demo_on];
   if (s->pad == DEMO_DUMP)
   {
      /* Taken AFTER this frame is drawn (demo_dump_flush), so the dump is
       * exactly the frame the script reached -- with triple buffering the
       * buffer about to be drawn into still holds the frame from three
       * presents ago, which matters once a screen animates (the capture
       * chip's pulse, the menu's opening). */
      g_demo_dump_pending = 1;
      g_demo_on++;
      g_demo_phase = 0;
      return 0;
   }
   if (g_demo_phase == 0)
      g_demo_phase = s->hold;
   if (g_demo_phase > 0)
   {
      g_demo_phase--;
      if (g_demo_phase == 0)
         g_demo_phase = -(int)s->gap - 1;
      return s->pad;
   }
   g_demo_phase++;
   if (g_demo_phase == 0)
      g_demo_on++;
   return 0;
}

/* The deferred DEMO_DUMP: call once the frame is drawn, before the swap. */
static void demo_dump_named(const char *name)
{
   extern char g_dir_base[];
   char gp[176];
   snprintf(gp, sizeof(gp), "%s/log/%s" UI_DUMP_EXT, g_dir_base, name);
   if (vid_dump_ge(gp) == 0)
      fe_evt("ge_dump file=%s" UI_DUMP_EXT " ui=1", name);
}

static int ctl_cap_timer(void);         /* the Controls capture clock */

static void demo_dump_flush(void)
{
   static int dump_n;
   char nm[48];
   if (!g_demo_dump_pending)
      return;
   g_demo_dump_pending = 0;
   snprintf(nm, sizeof(nm), "%s_%d", g_demo_prefix, dump_n++);
   demo_dump_named(nm);
   if (ctl_cap_timer() >= 0)
      fe_evt("ge_dump_capture timer=%d", ctl_cap_timer());
}

/* ----- helpers ------------------------------------------------------------ */

const char *ui_group(void)
{
   return g_join_group;
}

/* ADR-0071: relaunch only when the profile actually DIFFERS from its value
 * at settings entry — "touched an even number of times" is not a change.
 * (Also what keeps the harness ui_demo from relaunching the EBOOT.) */
static int g_profile_at_open;

/* ---- WAKE-FROM-SLEEP OVERLAY ------------------------------------------
 *
 * Drawn over the frame the console was showing when it went to sleep, which
 * the suspend path snapshots before it hands the volatile partition back.
 *
 * The frozen frame is the whole point: it says "your game is exactly where you
 * left it" before the player has read a single word.  So it is drawn at full
 * size and full fidelity, then dimmed -- and the plate is deliberately small,
 * because the more of the frame it hides the less it makes that promise.
 *
 * Modal and self-contained: it owns the pad and the swap chain until it
 * returns.  Nothing emulates while it is up, which is correct -- the link is
 * down, the frame is a still, and there is nothing to keep in real time.
 *
 * Returns 0 to resume, 1 to leave for the game list. */

static int set_start_row(void);          /* Settings' first row, below */
static void footer(const char *hint);   /* defined with the other chrome */
static int  gbpal_step(int id, int dir);      /* Game Boy colours, with set_item */
static void ctl_page_reset(void);       /* Settings > Controls state */
#ifdef GPSP_CHEATS
static void cht_page_reset(void);       /* the Cheats page, below */
#endif
static void ov_slots_scan(void);        /* the overlay, below */
static void ov_slots_stat(void);
/* main_psp.c: the power switch waits while the page reads the stick
 * outside the loop's park point (see power_cb there). */
#ifdef VITA
/* The Vita suspends a process whole, mid-read or not, and resumes it with
 * its file handles intact: there is no power switch to hold off. */
#define pwr_hold(why)   ((void)0)
#define pwr_release()   ((void)0)
#else
void pwr_hold(const char *why);
void pwr_release(void);
#endif
static void ov_shot_probe(void);
static void ov_title_take(void);
extern volatile int g_running;          /* main_psp exit flag (HOME) */

/* Harness `wake_shot = N`: the wake overlay GE-dumps its third frame to
 * log/ge_wake.bmp and continues by itself (docs/UI-OVERLAY.md: the overlay
 * shares the menu's compositing path, so both are checked together). */
static int g_wake_shot;
void ui_wake_shot_arm(void) { g_wake_shot = 1; }

/* Harness `sleep_sim_choice` (main_psp.c sleep simulator): the overlay's
 * answer, 0 Continue / 1 Quit to game list, pressed on its 30th frame as the
 * player would (selection, then X); -1 = the real pad only. */
#ifdef GPSP_PERF_RIG
static int g_wake_inject = -1, g_wake_inject_frame = 30;
void ui_wake_inject(int choice) { g_wake_inject = choice; }
/* `sleep_sim_choice_frame`: the overlay frame the answer lands on (30). */
void ui_wake_inject_frame(int frame) { g_wake_inject_frame = frame > 0 ? frame : 30; }
#else
void ui_wake_inject(int choice) { (void)choice; }
void ui_wake_inject_frame(int frame) { (void)frame; }
#endif

int ui_wake_menu(const uint16_t *frame, int frame_w, int frame_h,
                 const char *game)
{
   int shot_frames = 0, inj_frames = 0;
   (void)inj_frames;
   const char *lbl[2] = { tr("ui.continue"), tr("ui.quit_to_game_list") };
   const int LX = 20;                 /* wordmark + title margin */
   int sel = 0, first = 1;
   unsigned prev = 0;
   char title[96];

   g_thm = UI_THEME();
#ifdef VITA
   tch_reset();                  /* no region of the last screen survives */
#endif

   /* The filename is not the game's name.  Drop the extension; the region
    * tag stays because two dumps of the same game differ by exactly that. */
   {
      const char *dot;
      snprintf(title, sizeof(title), "%s", game ? game : "");
      dot = strrchr(title, '.');
      if (dot && (dot - title) > 0)
         title[dot - title] = 0;
   }

   /* MUST loop on g_running, not for(;;).
    *
    * HOME is the first thing a lot of people will press on a console they
    * picked up days later, and it fires the exit callback, which sets
    * g_running = 0 and then WAITS for the app to leave.  A modal loop that
    * never looks at the flag leaves the kernel at "Please wait..." forever,
    * with a hard reset as the only way out.  Every other modal screen in this
    * file already loops on g_running; this one did not.
    *
    * Falling out returns 0 (resume), which is the harmless answer: the main
    * loop's own `while (g_running)` is false by then, so it goes straight to
    * the normal shutdown -- SRAM flushed, session torn down, ExitGame. */
   while (g_running)
   {
      SceCtrlData pad;
      unsigned now, edges;
      int i;

      sceCtrlPeekBufferPositive(&pad, 1);
      now   = pad.Buttons;
      edges = now & ~prev;
      prev  = now;
#ifdef VITA
      tch_poll();
      edges |= tch_buttons();
      (void)tch_rows(&sel, &edges);
#endif
      /* Swallow whatever was held as the console woke: the player slid a
       * switch, they have not chosen anything yet. */
      if (first)
         { edges = 0; first = 0; }
#ifdef GPSP_PERF_RIG
      if (g_wake_inject >= 0 && ++inj_frames == g_wake_inject_frame)
      {
         sel = g_wake_inject ? 1 : 0;
         edges = PSP_CTRL_CROSS;
      }
#endif

#ifdef VITA
      /* (the Vita's two choices sit side by side) */
      if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT |
                   PSP_CTRL_RIGHT))
#else
      if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN))
#endif
         sel ^= 1;
      if (edges & PSP_CTRL_CROSS)
         return sel;
      if (edges & PSP_CTRL_CIRCLE)
         return 0;              /* O is always "back to what I was doing" */

      vid_overlay_begin(1);

#ifdef VITA
      if (g_pcfg.theme != 1)
      {
         /* VitAdhoc: the game as it was, dimmed; "Paused" and the game's
          * name in the middle; the two choices as pills under them. */
         char t[100], *par;
         float bx, w0, w1;
         if (frame)
            vid_image_screen(frame, 256, 256, frame_w, frame_h, 255);
         vs_rect(0, 0, VS_W, VS_H, VS_HEX(0x060914, frame ? 175 : 245));
         vs_wordmark(36, 26, 34, VS_HEX(0xFFFFFF, 210));
         hm_status(VS_W - 36, 20);
         vs_icon(VS_I_PAUSE, VS_W * 0.5f, 170, 44, HC_TEXT);
         vs_text_c(VS_TITLE, VS_W * 0.5f, 206, tr("ui.paused"), HC_TEXT);
         snprintf(t, sizeof(t), "%s", title);
         par = strstr(t, " (");
         if (par && par != t)
            *par = '\0';
         vs_text_fit(VS_BODY, t, 700);
         vs_text_c(VS_BODY, VS_W * 0.5f, 262, t, HC_TEXT2);
         w0 = vs_text_w(VS_LABEL, lbl[0]) + 76;
         w1 = vs_text_w(VS_LABEL, lbl[1]) + 76;
         bx = (VS_W - w0 - 14 - w1) * 0.5f;
         for (i = 0; i < 2; i++)
         {
            float w = i ? w1 : w0, x = i ? bx + w0 + 14 : bx;
            int on = i == sel;
            if (on)
            {
               vs_shadow(x, 330, w, 56, 28, 14, VS_HEX(0xFFFFFF, 46));
               vs_rrect(x, 330, w, 56, 28, HC_TEXT);
            }
            else
               vs_rrect(x, 330, w, 56, 28, HC_GLASS_HI);
            vs_icon(i ? VS_I_GRID : VS_I_PLAY, x + 30, 358, 26,
                    on ? HC_INK : HC_TEXT);
            vs_text(VS_LABEL, x + 52, 345, lbl[i], on ? HC_INK : HC_TEXT);
            VS_TCH_ROW(i, x, 330, w, 56);
         }
         {
            static const int ic[2] = { VS_I_BTN_X, VS_I_BTN_O };
            const char *const w[2] = { tr("ui.select"), tr("ui.resume") };
            static const unsigned b[2] = { PSP_CTRL_CROSS, PSP_CTRL_CIRCLE };
            hm_hints_b(VS_W - 44, VS_H - 50, ic, w, b, 2);
         }
      }
      else
      {
#endif
      /* 1. THE GAME, AS IT WAS.  This is the whole idea -- it says "you are
       *    exactly where you left off" before a word has been read. */
      if (frame)
         vid_image_screen(frame, 256, 256, frame_w, frame_h, 255);
      /* 2. Hold it back far enough for type to read over any scene, bright
       *    or dark.  No panel: the picture IS the backdrop, and a plate over
       *    it only hides the thing worth showing. */
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H, C_BG_BOT, frame ? 170 : 240);
      /*    ...then a ramp climbing out of the bottom edge, so the choices and
       *    the footer sit on something solid while the top of the frame stays
       *    as visible as the scrim allows.  One strip, interpolated per pixel
       *    -- a stack of rects bands badly at 565 (see vid_gradient_a). */
      vid_gradient_a(0, VID_SCR_H - 120, VID_SCR_W, 120, C_BG_BOT, 0, 165);

      /* 3. Identity, hard into the top-left corner.  y 17: the 151x24
       *    wordmark keeps the 130x22 one's centre row (29). */
      vid_logo(LX, 17, C_TITLE, 255);
      if (title[0])
         vid_text(LX + 2, 48, title, C_DIM);

      /* 4. The choices, same left margin, same selection language as the
       *    browser: an accent edge bar and a soft fill, never a slab. */
      /*    Flush to the screen's left edge: the selection bleeds off it
       *    rather than floating, which is what stops this reading as a dialog
       *    box without one being drawn. */
      for (i = 0; i < 2; i++)
      {
         int ry = 168 + i * 32;
         int w  = vid_text_w(lbl[i]) + 40;
         if (i == sel)
         {
            /* Cap height centred (vid_band_y), like every overlay band. */
            int by = vid_band_y(ry, FE_FONT_H + 12);
            vid_rect(0, by, w, FE_FONT_H + 12, C_ACCENT, 40);
            vid_rect(0, by, 4, FE_FONT_H + 12, C_ACCENT, 255);
         }
         vid_text(18, ry, lbl[i], i == sel ? C_SEL : C_ITEM);
         /* 32 px apart: each row's box is the whole pitch, 7 mm tall. */
         UI_TCH_ROW(i, 0, vid_band_y(ry, FE_FONT_H + 12) - 2,
                    vid_text_w(lbl[1]) + 80, 32);
      }

      /* 5. Hints on the screen's own bottom edge, in the same footer the
       *    rest of the UI uses -- not floating under a box. */
#ifdef VITA
      /* The Vita's footers end on the way out, every one of them. */
      footer(tr("hint.x_select_dpad_change_o_resume"));
      }
#else
      footer("\x81 select     \x80 resume     DPAD change");
#endif

      vid_overlay_end();
      if (g_wake_shot && ++shot_frames == 3)
      {
         g_wake_shot = 0;
         demo_dump_named("ge_wake");
         return 0;
      }
      sceDisplayWaitVblankStart();
      vid_swap();
   }
   return 0;      /* HOME: let the main loop run its clean shutdown */
}

#ifdef VITA
static void join_close(void);            /* vita/ui_vita_play.h */
static void oc_card_leave(void);         /* vita/ui_vita_online.h */
static const char *conn_name(int c);     /* vita/ui_vita_play.h */
static int  conn_step(int conn, int dir);
static char g_play_note[112];            /* its plate, until the next key */
static void set_touch_reset(void);       /* Settings' finger scroll */
#endif

#ifdef VITA
/* LEAVING ASKS FIRST.  "Quit to game list" and "Exit GBAdhoc" end the game,
 * and what the game has not saved itself goes with it; on a touch screen
 * they are two rows of a list, a finger's width from Settings.  So X on
 * either puts the question on the plate (the Save states page's idiom):
 * X again leaves, anything else stays.  M_GAMELIST / M_EXIT while it is
 * up. */
static int  g_menu_ask;
#endif

void ui_open(void)
{
#ifdef VITA
   tch_reset();
   osd_toast_place(OSD_TOAST_MENU);
   g_play_note[0] = '\0';
   g_menu_ask = 0;
#endif
   ctl_page_reset();
   g_active = 1;
   g_screen = SCR_MENU;
   g_cursor = 0;
   g_ov_open_k = 0;              /* the opening transition (screen_menu) */
   ov_title_take();
   g_prev_pad = 0xFFFFFFFFu;   /* swallow the opening chord */
   {
      /* "n of 5 used" beside Save states: five stats, once, with the core
       * paused -- before the opening transition, never inside it. */
      unsigned t0 = sceKernelGetSystemTimeLow();
      ov_slots_stat();
      FE_EVT_ONLY(t0);
      fe_evt("ui_open slots_used=%d stat_us=%u", g_ov_used,
             (unsigned)(sceKernelGetSystemTimeLow() - t0));
   }
}

void ui_close(void)
{
   /* Back to the game, maybe after a state load: an ambient snapshot (no
    * art, "art, else game") is retaken from what is on screen now. */
   vid_ambient_resnap();
#ifdef VITA
   if (g_screen == SCR_JOIN)
      join_close();              /* the scan does not outlive its page */
   if (g_screen == SCR_ONLINE_CARD)
      oc_card_leave();           /* nor a room lookup or a library walk */
   tch_reset();
   osd_toast_place(OSD_TOAST_GAME);
#endif
   if (g_settings_dirty)
   {
      pcfg_save();
      g_settings_dirty = 0;
   }
   g_active = 0;
   ctl_page_reset();
   if (g_demo_on >= 0)
   {
      /* The demo's final Resume closes the UI mid-script by design. */
      g_demo_on = -1;
      fe_evt("ui_demo_done");
   }
   fe_evt("ui_close");
}

int ui_active(void)
{
   return g_active;
}

int ui_home_press(void)
{
   if (!g_active || g_screen != SCR_MENU || ui_capturing() ||
       ui_demo_running())
      return 0;
   fe_evt("ui_home_close");
   ui_close();
   return 1;
}

static void screen_to(int scr)
{
   static const char *names[] __attribute__((unused)) =
      { "menu", "settings", "wireless", "scan", "mystery_gift", "state_slots",
        "controls", "host", "join_ask", "cheats"
#ifdef VITA
        , "join", "address", "adhoc", "local", "connection", "help",
        "cheat_add", "ra", "online_code", "online_card", "cheat_search", "button_test"
#endif
      };
#ifdef VITA
   if (g_screen == SCR_JOIN && scr != SCR_JOIN)
      join_close();
   if (g_screen != scr)
      g_play_note[0] = '\0';    /* a plate belongs to the page it was on */
   tch_reset();                  /* the frame under the finger is gone */
   set_touch_reset();
#endif
   if (g_screen != scr && g_settings_dirty)
   {
      pcfg_save();
      g_settings_dirty = 0;
   }
   {
      /* The menu keeps its place: back from a page, the cursor is on the
       * row that opened it (ui_open starts it at Resume). */
      /* (from the pages a player opens and leaves: Save states, Settings,
       * Cheats.  Play together's pages go back to the top themselves when a
       * link starts or ends, and keep the old rule.) */
      static int menu_cursor;
      const int from = g_screen;
      if (g_screen == SCR_MENU && scr != SCR_MENU)
         menu_cursor = g_cursor;
      g_scr_from = from;
      g_screen = scr;
      g_cursor = scr == SCR_MENU && (from == SCR_SETTINGS || from == SCR_STATE_SLOTS
#ifdef GPSP_CHEATS
                                     || from == SCR_CHEATS
#endif
                                    ) ? menu_cursor : 0;
   }
   ctl_page_reset();             /* no capture survives a screen change */
   g_slot_ask = 0;               /* nor a delete/overwrite question */
   g_slot_note[0] = '\0';
   if (scr == SCR_SETTINGS)
   {
      g_profile_at_open = g_pcfg.me_mode;
      g_set_scroll = 0;
#ifdef VITA
      /* Opens on the row most worth changing (not the link's name); back
       * from Button mapping, on the row that opened it.  Set on Settings'
       * first frame (screen_settings): the caller's own page may still be
       * drawing this frame with the cursor. */
      g_set_fresh = 1;
#endif
   }
   if (scr == SCR_STATE_SLOTS)
   {
      ov_slots_scan();
      ov_shot_probe();
   }
#ifdef GPSP_CHEATS
   if (scr == SCR_CHEATS)
      cht_page_reset();
#endif
   fe_evt("ui_screen name=%s", names[scr]);
}

/* Edge/repeat filter: returns buttons to act on this frame. */
static unsigned pad_edges(unsigned pad)
{
   unsigned edges = pad & ~g_prev_pad;
   unsigned dirs = pad & (PSP_CTRL_UP | PSP_CTRL_DOWN |
                          PSP_CTRL_LEFT | PSP_CTRL_RIGHT);
   if (dirs && dirs == (g_prev_pad & dirs))
   {
      if (++g_rep_timer >= 18)
      {
         g_rep_timer = 13;
         edges |= dirs;
      }
   }
   else
      g_rep_timer = 0;
   g_prev_pad = pad;
   return edges;
}

/* ----- themed page chrome ------------------------------------------------- */

#define HDR_H  30
#define FTR_H  20

/* Full-page background + header bar.  `right` (optional) is right-aligned
 * in the header — room code, game count, session state. */
static void page_header(const char *title, const char *right);

static void page(const char *title, const char *right)
{
   g_thm = UI_THEME();
   if (g_theme_black)
      /* HARNESS: plain black page — the at-a-glance differentiator from the
       * playable build. */
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H, 0x0000, 255);
   else
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H, C_BG_TOP, 255);
   page_header(title, right);
}

/* The header bar alone, for a page whose background is a picture. */
static void page_header(const char *title, const char *right)
{
   g_thm = UI_THEME();
#ifdef VITA
   if (g_pcfg.theme != 1)
   {
      /* the title large and quiet, top left; no bar */
      char t[64];
      hm_sentence(t, sizeof(t), title ? title : "");
      vs_grad_v(0, 0, VS_W, 96, VS_HEX(0x101833, 200), VS_HEX(0x101833, 0));
      vs_text(VS_SUB, 36, 14, t, HC_TEXT);
      if (right && right[0])
         vs_text_r(VS_LABEL, VS_W - 36, 20, right, HC_TEXT2);
      return;
   }
#endif
   vid_rect(0, 0, VID_SCR_W, HDR_H, C_HDR_TOP, 255);
   vid_rect(0, HDR_H, VID_SCR_W, 1, C_ACCENT, 255);
   vid_text_hd(14, (HDR_H - FE_FONT_H) / 2 - 2, title, C_TITLE);
   if (right && right[0])
      vid_text(VID_SCR_W - 14 - vid_text_w(right),
               (HDR_H - FE_FONT_H) / 2, right, C_VALUE);
}

#ifdef VITA
/* A hint line wider than the screen (a long translation): the hints keep their
 * size and their words.  First the gaps between hints close to two spaces
 * (still a gap: the touch layer splits there), then the Circle hint goes (the
 * console's own Back, the one every page has), then the last hints, until it
 * fits.  English and the shipped catalogues fit as they are. */
static const char *footer_fit(const char *hint, char *buf, size_t cap)
{
   const int room = VID_SCR_W - 16;
   size_t i, o = 0;
   char *p;
   if (vid_text_w(hint) <= room)
      return hint;
   for (i = 0; hint[i] && o + 1 < cap; i++)
   {
      if (hint[i] == ' ' && i >= 2 && hint[i - 1] == ' ' && hint[i - 2] == ' ')
         continue;
      buf[o++] = hint[i];
   }
   buf[o] = 0;
   p = strstr(buf, "  " VID_GLYPH_O);
   if (vid_text_w(buf) > room && p)
   {
      char *e = strstr(p + 2, "  ");
      memmove(p, e ? e : p + strlen(p), strlen(e ? e : p + strlen(p)) + 1);
   }
   while (vid_text_w(buf) > room && (p = strrchr(buf, ' ')) != NULL)
   {
      char *q = p;
      while (q > buf && !(q[0] == ' ' && q[-1] == ' '))
         q--;
      if (q == buf)
         break;
      q[-1] = 0;                       /* the last hint off */
   }
   /* the twin's audit: a catalogue whose hint line had to give up hints
    * (once per line; the glyph bytes as their placeholders, the log is UTF-8) */
   if (i18n_audit_on && strlen(buf) + 8 < strlen(hint))
   {
      static const char *told;
      if (told != hint)
      {
         static const char *const gl[6] = { "{tri}", "{o}", "{x}", "{sq}", "{star}", "{staro}" };
         const char *e = tr_english_of(hint), *c;
         told = hint;
         fprintf(stderr, "EVT i18n: hint line too wide, hints left out: ");
         for (c = e; *c; c++)
            if ((unsigned char)*c >= 0x7F && (unsigned char)*c <= 0x84)
               fputs(gl[(unsigned char)*c - 0x7F], stderr);
            else
               fputc(*c, stderr);
         fputc('\n', stderr);
      }
   }
   return buf;
}
#endif

static void footer(const char *hint)
{
#ifdef VITA
   char fit[256];
   /* Text size Large: a hint line wider than the screen keeps the Normal size
    * rather than run off its sides */
   if (vid_text_scope_large() && vid_text_w(hint) > VID_SCR_W - 16)
   {
      vid_text_scope(0);
      footer(hint);
      vid_text_scope(1);
      return;
   }
   hint = footer_fit(hint, fit, sizeof(fit));
   if (g_pcfg.theme != 1)
   {
      /* no bar: the hints sit on a ramp out of the bottom edge */
      vs_grad_v(0, VS_H - 2 * FTR_H - 24, VS_W, 2 * FTR_H + 24,
                VS_HEX(0x070B18, 0), VS_HEX(0x070B18, 235));
      /* Text size Large (a page inside vid_text_scope): two rows higher, so
       * the taller line's descenders stay on the screen */
      vid_text_center(VID_SCR_H - FTR_H + 2 - (vid_text_scope_large() ? 2 : 0), hint, 0xADB9);
      tch_hints_center(VID_SCR_H - FTR_H + 2 - (vid_text_scope_large() ? 2 : 0), hint);
      return;
   }
#endif
   vid_rect(0, VID_SCR_H - FTR_H, VID_SCR_W, 1, C_ACCENT_DK, 180);
   vid_rect(0, VID_SCR_H - FTR_H + 1, VID_SCR_W, FTR_H - 1, C_HDR_BOT, 220);
#ifdef VITA
   vid_text_center(VID_SCR_H - FTR_H + 2 - (vid_text_scope_large() ? 2 : 0), hint, C_DIM);
   tch_hints_center(VID_SCR_H - FTR_H + 2 - (vid_text_scope_large() ? 2 : 0), hint);   /* every hint a button */
#else
   vid_text_center(VID_SCR_H - FTR_H + 2, hint, C_DIM);
#endif
}

/* ===== THE OVERLAY: Fable's Direction A (docs/UI-OVERLAY.md) ==============
 *
 * The wake-from-sleep screen's language, extended to every in-game screen:
 * the game frame stays up at full fidelity behind a scrim, the wordmark sits
 * hard in the top-left, the selection bleeds off the left edge, and a ramp
 * out of the bottom edge gives the footer something solid.  No panel is ever
 * drawn; the picture is the backdrop.
 *
 * The numbers are the design's (builds/menu-mockups/mockups.py, class
 * Overlay), drawn through the same primitives the design model renders with,
 * so a GE dump can be compared with the model pixel for pixel
 * (tools/ui_model/).
 *
 * MEMORY.  Nothing here allocates.  The frame is the wake snapshot
 * (main_psp.c, the netdrv arena's tail) taken at menu_open(); the slot
 * thumbnails are five 64x64 textures from the same tail.  Either may be
 * NULL -- then the screen falls back to a flat page / empty plates. */
static void clip_title(char *t, int px);    /* with the browser, below    */

#ifdef VITA
/* ---- LEGIBILITY OVER ANY PICTURE (the Vita's menus) -------------------------
 * The overlay's rule is that the game's picture is the page.  A dark game
 * makes a fine page; a bright one (a white menu, a snow level, a Game Boy's
 * four greens) leaves body text at 4.5:1 only just and secondary text
 * unreadable, and a picture full of its own lettering fights the menu's.
 * Three things, together, without a panel anywhere:
 *
 *   1. THE PICTURE IS SOFTENED.  A small blur of the frame (two box passes
 *      of radius OV_SOFT_R source pixels each way) is what the menus draw:
 *      shapes and colours stay, edges and the game's own text do not.
 *   2. THE SCRIM FITS THE PICTURE.  The design's scrims (170 of 255, 200 on
 *      the long lists) stay for a picture that is dark enough.  For a
 *      brighter one the scrim is as dense as it takes for NO channel of
 *      what lies under the text to exceed OV_UNDER_DARK (#303030) -- the
 *      level at which the dimmest text colour is 4.5:1 or better whatever
 *      the hue.  Measured on the softened frame, which is what is drawn.
 *      A white frame gets 207 of 255; the mock-up's dark battle scene keeps
 *      its 170.  On the light theme the worst case is the other end (a
 *      black frame, or the bars beside the picture, under an off-white
 *      scrim), and bars are nearly always there: one figure,
 *      OV_SCRIM_LIGHT, which leaves no channel under #C9C9C9.
 *   3. THE SECONDARY GREYS are readable ones (THM_DARK / THM_LIGHT above).
 *
 * A backdrop whose brightness this file cannot see (box art behind Settings
 * in the game list) gets the dense figure. */
#define OV_SOFT_R       2
#define OV_UNDER_DARK   48
#define OV_SCRIM_LIGHT  214

static uint16_t        g_ov_soft[256 * 256];
static const uint16_t *g_ov_soft_of;        /* the frame it was made from   */
static int             g_ov_vmax = 255;     /* its brightest channel, 0-255 */
static unsigned        g_ov_soft_sum, g_ov_soft_wh;   /* ...and what it held */

/* A screen that sets its backdrop every frame (the LINKING screen does)
 * must not pay for the blur every frame: the same buffer holding the same
 * picture -- by a sample of one texel in 61 -- is already softened. */
static unsigned ov_frame_sum(const uint16_t *frame, int w, int h)
{
   unsigned sum = 2166136261u;
   int i, n = h * 256;
   (void)w;
   for (i = 0; i < n; i += 61)
      sum = (sum ^ frame[i]) * 16777619u;
   return sum;
}

/* One box pass along a line of `n` samples `step` apart, edges held. */
static void ov_box(unsigned char *d, const unsigned char *s, int n, int step)
{
   int i, sum = 0, r = OV_SOFT_R;
   for (i = -r; i <= r; i++)
      sum += s[(i < 0 ? 0 : i >= n ? n - 1 : i) * step];
   for (i = 0; i < n; i++)
   {
      int out = i - r < 0 ? 0 : i - r, in = i + r + 1 >= n ? n - 1 : i + r + 1;
      d[i * step] = (unsigned char)((sum + r) / (2 * r + 1));
      sum += s[in * step] - s[out * step];
   }
}

static void ov_soften(const uint16_t *frame, int w, int h)
{
   static unsigned char a[3][240 * 160], b[240 * 160];
   int x, y, c, pass, vmax = 0;
   unsigned sum;

   if (!frame || w <= 0 || h <= 0 || w > 240 || h > 160)
   {
      g_ov_soft_of = NULL;
      g_ov_vmax = 255;
      return;
   }
   sum = ov_frame_sum(frame, w, h);
   if (frame == g_ov_soft_of && sum == g_ov_soft_sum &&
       g_ov_soft_wh == (unsigned)(w << 16 | h))
      return;
   g_ov_soft_of = NULL;
   g_ov_vmax = 255;
   g_ov_soft_sum = sum;
   g_ov_soft_wh = (unsigned)(w << 16 | h);
   for (y = 0; y < h; y++)                    /* PSP order: R in bits 0-4 */
      for (x = 0; x < w; x++)
      {
         unsigned v = frame[y * 256 + x];
         unsigned r = v & 31, g = (v >> 5) & 63, bl = v >> 11;
         a[0][y * w + x] = (unsigned char)((r << 3) | (r >> 2));
         a[1][y * w + x] = (unsigned char)((g << 2) | (g >> 4));
         a[2][y * w + x] = (unsigned char)((bl << 3) | (bl >> 2));
      }
   for (c = 0; c < 3; c++)
      for (pass = 0; pass < 2; pass++)
      {
         for (y = 0; y < h; y++)
            ov_box(b + y * w, a[c] + y * w, w, 1);
         for (x = 0; x < w; x++)
            ov_box(a[c] + x, b + x, h, w);
      }
   for (y = 0; y < h; y++)
      for (x = 0; x < w; x++)
      {
         unsigned r = a[0][y * w + x], g = a[1][y * w + x],
                  bl = a[2][y * w + x];
         unsigned m = r > g ? r : g;
         if (bl > m) m = bl;
         if ((int)m > vmax) vmax = (int)m;
         g_ov_soft[y * 256 + x] =
            (uint16_t)((r >> 3) | ((g >> 2) << 5) | ((bl >> 3) << 11));
      }
   vid_tex_invalidate(g_ov_soft, sizeof(g_ov_soft));  /* rewritten in place */
   g_ov_soft_of = frame;
   g_ov_vmax = vmax;
}

/* The scrim this backdrop needs: the design's `scrim`, or denser.  `known`
 * = the backdrop is the softened game frame (g_ov_vmax describes it).  A
 * scrim on its way up (the menu's opening) arrives at the fitted figure. */
static int ov_scrim_fit(int scrim, int known)
{
   int need;
   if (scrim <= 0)
      return scrim;
   if (g_pcfg.theme == 1)
      need = OV_SCRIM_LIGHT;
   else
   {
      int v = known ? g_ov_vmax : 255;
      need = v > OV_UNDER_DARK ? 255 - (OV_UNDER_DARK * 255) / v : 0;
   }
   if (scrim >= OV_SCRIM)
      return scrim > need ? scrim : need;
   return need > OV_SCRIM ? scrim * need / OV_SCRIM : scrim;
}
#endif

void ui_set_backdrop(const uint16_t *frame, int w, int h)
{
   g_ov_frame = frame;
   g_ov_fw = w > 0 ? w : 240;
   g_ov_fh = h > 0 ? h : 160;
#ifdef VITA
   ov_soften(frame, g_ov_fw, g_ov_fh);
#endif
}

void ui_set_thumb_buffer(uint16_t *buf)
{
   g_ov_thumbs = buf;
}

/* Harness only (reached through the ini a release build cannot read): a raw
 * 480x272 PSP-5650 picture, drawn 1:1 behind the menu in place of the game,
 * so the design model can be given the very same backdrop. */
void ui_backdrop_inject(const char *rel)
{
   extern char g_dir_base[];
   char path[176];
   SceUID fd;
   int y, ok = 1;
   snprintf(path, sizeof(path), "%s/%s", g_dir_base, rel);
   fd = sceIoOpen(path, PSP_O_RDONLY, 0);
   if (fd < 0)
   {
      fe_evt("ui_backdrop file=%s MISSING", rel);
      return;
   }
   g_ov_full = (uint16_t *)memalign(64, 512 * 512 * 2);
   if (!g_ov_full)
   {
      sceIoClose(fd);
      fe_evt("ui_backdrop file=%s NO_MEMORY", rel);
      return;
   }
   memset(g_ov_full, 0, 512 * 512 * 2);
   for (y = 0; y < VID_SCR_H && ok; y++)
      ok = sceIoRead(fd, g_ov_full + y * 512, VID_SCR_W * 2) ==
           VID_SCR_W * 2;
   sceIoClose(fd);
   sceKernelDcacheWritebackRange(g_ov_full, 512 * 512 * 2);
   fe_evt("ui_backdrop file=%s ok=%d", rel, ok);
}

static void ov_theme(void)
{
   g_thm = UI_THEME();
}

/* The game's name from the ROM it was booted from (the state base is the
 * ROM path with its extension replaced), directories and extensions off.
 * The region tag stays: two dumps of one game differ by exactly that. */
static void ov_title_take(void)
{
   const char *src = g_state_base[0] ? g_state_base : g_pcfg.last_rom;
   const char *b = strrchr(src, '/');
   char *dot;
   int pass;
   size_t n;
   src = b ? b + 1 : src;
   n = strlen(src);
   if (n >= sizeof(g_ov_title))        /* clip_title trims it to fit anyway */
      n = sizeof(g_ov_title) - 1;
   memcpy(g_ov_title, src, n);
   g_ov_title[n] = 0;
   /* "Game.st0", "Game.gb.st0", "Game.gba": up to two extensions. */
   for (pass = 0; pass < 2; pass++)
   {
      dot = strrchr(g_ov_title, '.');
      if (!dot || dot == g_ov_title)
         break;
      if (pass == 1 && strcasecmp(dot, ".gb") && strcasecmp(dot, ".gbc") &&
          strcasecmp(dot, ".gba"))
         break;
      *dot = '\0';
   }
   sidecar_strip_hash(g_ov_title);   /* "Game~1a2b3c" of a game outside roms/ */
   clip_title(g_ov_title, 436);
}

/* The picture, held back by a scrim, then the ramp out of the bottom edge
 * (the wake overlay's own three layers). */
static void ov_backdrop(int scrim)
{
#ifdef VITA
   int known = 0;
#endif
   ov_theme();
   if (g_ov_browse)
   {
      /* Settings from the ROM browser: no game frame exists, so the
       * selected game's ambient bake stands in for it -- the loading
       * screen's "L2" background (browser_settings baked it once).  No
       * art: the console's palette ramp, which is a page already and so
       * takes no scrim (the loading screen draws text straight onto it). */
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H,
               g_theme_black ? 0x0000 : C_BG_TOP, 255);
      if (!vid_ambient_image(0, 0, VID_SCR_W, VID_SCR_H, 255))
      {
         vid_gradient_a(0, 0, VID_SCR_W, VID_SCR_H,
                        skin_of(g_pcfg.console)->pal[0],
                        g_pcfg.theme == 1 ? LOAD_PAL_RAMP_LIGHT
                                          : LOAD_PAL_RAMP_DARK, 0);
         scrim = 0;
      }
   }
   else if (g_ov_full)
      vid_image_px(0, 0, VID_SCR_W, VID_SCR_H, g_ov_full, 512, 512);
   else if (g_ov_frame)
   {
#ifdef VITA
      /* The softened frame (see ov_soften), under a scrim that fits it.
       * While the menu opens (a scrim below the design's) the sharp frame
       * turns soft with it. */
      if (g_ov_soft_of == g_ov_frame)
      {
         if (scrim > 0 && scrim < OV_SCRIM)
         {
            vid_image_screen(g_ov_frame, 256, 256, g_ov_fw, g_ov_fh, 255);
            vid_image_screen_soft(g_ov_soft, 256, g_ov_fw, g_ov_fh,
                                  scrim * 255 / OV_SCRIM);
         }
         else if (scrim > 0)
            vid_image_screen_soft(g_ov_soft, 256, g_ov_fw, g_ov_fh, 255);
         else
            vid_image_screen(g_ov_frame, 256, 256, g_ov_fw, g_ov_fh, 255);
         known = 1;
      }
      else
#endif
      vid_image_screen(g_ov_frame, 256, 256, g_ov_fw, g_ov_fh, 255);
   }
   else
   {
      /* Nothing to show (no snapshot memory): the flat page. */
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H,
               g_theme_black ? 0x0000 : C_BG_BOT, 255);
      scrim = 0;
   }
#ifdef VITA
   scrim = ov_scrim_fit(scrim, known);
#endif
   if (scrim > 0)
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H, C_BG_BOT, scrim);
   vid_gradient_a(0, OV_RAMP_Y, VID_SCR_W, VID_SCR_H - OV_RAMP_Y, C_BG_BOT,
                  0, 165);
}

/* ---- THE BATTERY, in the overlay header (GitHub issue #8) ----------------
 *
 * With Menu = HOME the system's HOME popup -- the only place a player could
 * read the battery -- belongs to the in-game menu, so the menu shows it:
 * a small cell and the percentage on the header's top line, where the room
 * used to be; the room moves to the line under it.  The console badge stays
 * exactly where 3.5.0 drew it.
 *
 * Read with the firmware's own calls, at most once every five seconds and
 * only from here -- that is, only while an overlay screen is up and nothing
 * is being emulated.  No battery, or a call that fails (a console on mains
 * with the pack out; the first moments after a wake), and nothing is drawn:
 * the header is then the one 3.5.0 drew, room and all.  A wrong number is
 * worse than none. */
static struct { unsigned t_us; int have, pct, plugged; } g_batt;
#ifdef GPSP_PERF_RIG
/* Harness `ui_batt`: -1 real (default), -2 none, else percent + 1000 if on
 * power -- PPSSPP always reports a full battery. */
static int g_batt_fake = -1;
void ui_batt_inject(int v) { g_batt_fake = v; g_batt.t_us = 0; }
#else
void ui_batt_inject(int v) { (void)v; }
#endif

static void batt_poll(void)
{
   unsigned now = (unsigned)sceKernelGetSystemTimeLow();
   int pct;
   if (g_batt.t_us && now - g_batt.t_us < 5000000u)
      return;
   g_batt.t_us = now ? now : 1;
#ifdef GPSP_PERF_RIG
   if (g_batt_fake != -1)
   {
      g_batt.have = g_batt_fake >= 0;
      g_batt.plugged = g_batt_fake >= 1000;
      g_batt.pct = g_batt_fake % 1000;
      if (g_batt.pct > 100)
         g_batt.have = 0;
      return;
   }
#endif
#ifdef VITA
   /* pspcompat.h: the same reading the home screen's top bar uses */
   pct = pspcompat_battery_percent();
   g_batt.have = pct >= 0 && pct <= 100;
   g_batt.pct = pct;
   g_batt.plugged = pspcompat_battery_charging();
#else
   pct = scePowerGetBatteryLifePercent();
   g_batt.have = scePowerIsBatteryExist() > 0 && pct >= 0 && pct <= 100;
   g_batt.pct = pct;
   g_batt.plugged = scePowerIsPowerOnline() > 0 ||
                    scePowerIsBatteryCharging() > 0;
#endif
}

#define BATT_LOW      15                /* percent: the cell and number warn */
#define BATT_W        16
#define BATT_H        10
#define BATT_GAP      4                 /* cell to number */
#define BATT_ROOM_Y   44                /* the room on line 2: clear of the
                                         * save-state preview's top edge (62) */
#define BATT_BOLT_W   7                 /* bolt + its gap, left of the cell */

/* Right-aligned at xr on the header row y; nothing left of x_min (the
 * badge's edge plus a gap: the bolt is dropped before it would touch).
 * Returns 1 if the battery was drawn. */
static int ov_battery(int xr, int y, int x_min)
{
   static const signed char bolt[7][2] = {
      {3,2}, {2,2}, {1,2}, {0,5}, {2,2}, {1,2}, {0,2}
   };
   char txt[8];
   int tw, x0, yt, fw, low, i;
   uint16_t col, fill;
   batt_poll();
   if (!g_batt.have)
      return 0;
   low = g_batt.pct <= BATT_LOW && !g_batt.plugged;
   /* The themes' own warn colour is white / black by design ("the words
    * carry the alarm"); a low battery has no words, so it gets a red. */
   col = !low ? C_VALUE : g_pcfg.theme == 1 ? RGB565(0xC0, 0x2A, 0x2A)
                                            : RGB565(0xF0, 0x60, 0x60);
   fill = g_batt.plugged ? (g_pcfg.theme == 1 ? RGB565(0x1E, 0x8A, 0x4A)
                                              : RGB565(0x78, 0xD6, 0x8C))
                         : col;
   snprintf(txt, sizeof(txt), "%d%%", g_batt.pct);
   tw = vid_text_w(txt);
   x0 = xr - tw - BATT_GAP - BATT_W;
   if (x0 < x_min)
      return 0;                         /* no room: leave the header alone */
   vid_text(xr - tw, y + 2, txt, col);
   yt = y + 2 + (FE_FONT_H - BATT_H) / 2 + 1;
   /* the cell: a 1 px outline, the terminal, the charge */
   vid_rect(x0, yt, BATT_W - 2, 1, col, 255);
   vid_rect(x0, yt + BATT_H - 1, BATT_W - 2, 1, col, 255);
   vid_rect(x0, yt + 1, 1, BATT_H - 2, col, 255);
   vid_rect(x0 + BATT_W - 3, yt + 1, 1, BATT_H - 2, col, 255);
   vid_rect(x0 + BATT_W - 2, yt + 3, 2, BATT_H - 6, col, 255);
   fw = ((BATT_W - 6) * g_batt.pct + 50) / 100;
   if (fw < 1)
      fw = 1;
   vid_rect(x0 + 2, yt + 2, fw, BATT_H - 4, fill, 255);
   if (g_batt.plugged && x0 - BATT_BOLT_W >= x_min)
      for (i = 0; i < 7; i++)
         vid_rect(x0 - BATT_BOLT_W + bolt[i][0], yt + 1 + i, bolt[i][1], 1,
                  fill, 255);
   return 1;
}

/* The menu header's right-hand cluster: console badge, then the battery;
 * under it the room ("Room 7", room_label.h) -- or LINKED during a session.
 * The ONLY place the menus name the room in their header (3.1 also printed
 * the raw group id on a line under it in Settings and Wireless: the same
 * text twice).  Without a battery reading the room is on the top line, as
 * in 3.5.0. */
static int g_ov_room2_w;   /* > 0: the room is on line 2 and this wide */
/* With the battery in the room's old place the room is only shown where it
 * means something: on the wireless screens (and LINKING), and everywhere
 * while a session is up (LINKED / HOSTING).  The menu, save states,
 * settings and controls no longer carry it.  Without a battery reading the
 * header is 3.5.0's and the room is always there. */
static int g_ov_room_show = 1;
static int ov_cluster_text(const char *room);
#ifdef VITA
static const char *g_ov_room_txt;       /* vw_head: the cluster's text */
#endif
static void ov_cluster(void)
{
   char lbl[ROOM_LABEL_CAP];
#ifdef VITA
   if (g_ov_room_txt)
   {
      ov_cluster_text(g_ov_room_txt);
      return;
   }
#endif
   if (g_link.state == UI_LINK_HOSTING || g_ov_linked)
      g_ov_room_show = 1;
   /* A cable host waiting for the other PSP reads HOSTING (docs/
    * GBA-LINK-UI.md); any other session, LINKED. */
   ov_cluster_text(g_link.state == UI_LINK_HOSTING ? tr("ui.hosting") :
                   g_ov_linked ? tr("ui.linked")
                               : room_label(g_pcfg.group, lbl, sizeof(lbl)));
}

/* The cluster with its text given; returns the badge's left edge (where the
 * LINKING screen's busy ring hangs). */
static int ov_cluster_text(const char *room)
{
   const ui_skin *s = skin_of(g_pcfg.console);
   const int y = 19;
   int x = 460, bw, k, room_w = vid_text_w(room), room_x;
   /* The badge is placed from the room's width whether or not the room is
    * drawn beside it: it must not move when the battery takes that slot. */
   x -= room_w;
   room_x = x;
   x -= 12;
   bw = 8 + vid_text_w(s->id) + 8;
   x -= bw;
   if (ov_battery(460, y, x + bw + 4))
   {
      if (g_ov_room_show)
         vid_text(460 - room_w, BATT_ROOM_Y, room, C_DIM);
      g_ov_room2_w = g_ov_room_show ? room_w : 0;
   }
   else
   {
      vid_text(room_x, y + 2, room, C_DIM);
      g_ov_room2_w = 0;
   }
   vid_rect(x, y, bw, 20, C_CON, g_pcfg.theme == 1 ? 36 : 48);
   for (k = 0; k < s->pal_n; k++)
      vid_rect(x + (k * bw) / s->pal_n, y + 18,
               ((k + 1) * bw) / s->pal_n - (k * bw) / s->pal_n, 2,
               s->pal[k], 255);
   vid_text(x + 8, y + 2, s->id, C_CON);
   return x;
}

/* The game's name on line 2, clipped short of the room when the room is on
 * that line too (after ov_cluster / ov_cluster_text). */
static void ov_sub(const char *sub)
{
   char t[100];
   if (!sub || !sub[0])
      return;
   snprintf(t, sizeof(t), "%s", sub);
   clip_title(t, g_ov_room2_w ? 460 - g_ov_room2_w - 14 - 22 : 436);
   vid_text(22, 48, t, C_DIM);
}

/* Wordmark hard top-left; an hd screen title after it; the game's name
 * under it; the cluster top-right. */
static void ov_head(const char *sub, const char *title)
{
#ifdef VITA
   if (g_pcfg.theme != 1)
   {
      /* the page's title large, the game's name small under it, the
       * console and the room as chips and the time on the right */
      char t[64], g[100];
      const ui_skin *sk = skin_of(g_pcfg.console);
      char lbl[ROOM_LABEL_CAP];
      const char *room = g_ov_room_txt ? g_ov_room_txt
                       : g_link.state == UI_LINK_HOSTING ? tr("ui.hosting_2")
                       : g_ov_linked ? tr("ui.linked_2")
                       : room_label(g_pcfg.group, lbl, sizeof(lbl));
      float x;
      vs_grad_v(0, 0, VS_W, 110, VS_HEX(0x070B18, 190), VS_HEX(0x070B18, 0));
      hm_sentence(t, sizeof(t), title ? title : (sub ? sub : ""));
      vs_text_fit(VS_SUB, t, 560);
      vs_text(VS_SUB, 36, 14, t, HC_TEXT);
      if (title && sub && sub[0])
      {
         snprintf(g, sizeof(g), "%s", sub);
         vs_text_fit(VS_CAPTION, g, 560);
         vs_text(VS_CAPTION, 38, 54, g, HC_TEXT2);
      }
      x = hm_status(VS_W - 36, 14) - 18;
      if (room && room[0])
      {
         x -= vs_text_w(VS_CAPTION, room) + 26;
         hm_chip(x, 20, room, HC_GLASS, HC_TEXT2);
         x -= 8;
      }
      x -= vs_text_w(VS_CAPTION, sk->id) + 26;
      hm_chip(x, 20, sk->id, VS_ALPHA(hm_tint(g_pcfg.console, 255), 80),
              HC_TEXT);
      return;
   }
#endif
   /* y 17: the 151x24 wordmark centred where the 130x22 one was (row 29,
    * the cluster's centre); the title follows its width. */
   vid_logo(20, 17, C_TITLE, 255);
   if (title)
      vid_text_hd(20 + VID_LOGO_W + 14, 16, title, C_SEL);
   g_ov_room_show = (g_screen == SCR_WIRELESS || g_screen == SCR_HOST ||
                     g_screen == SCR_JOINASK || g_screen == SCR_SCAN ||
                     g_screen == SCR_MGIFT);
   ov_cluster();               /* first: line 2 is shared with the room */
   ov_sub(sub);
}

static void ov_text_right(int xr, int y, const char *s, uint16_t c);

/* A screen's own status word on line 2 ("SCANNING", "LISTENING"): right-
 * aligned at the edge, or left of the room when the room is on that line. */
static void ov_status_right(const char *s)
{
   if (g_ov_room2_w)
      ov_text_right(460 - g_ov_room2_w - 14, BATT_ROOM_Y, s, C_DIM);
   else
      ov_text_right(460, 48, s, C_DIM);
}

/* The busy ring left of the console badge (the loading screen's, on the
 * Overlay's header row: centre row 29). */
static void ov_ring(int badge_x)
{
   static const signed char ring[8][2] = {
      {0,-7}, {5,-5}, {7,0}, {5,5}, {0,7}, {-5,5}, {-7,0}, {-5,-5}
   };
   unsigned phase = ((unsigned)sceKernelGetSystemTimeLow() / 100000u) % 8u;
   int i, cx = badge_x - HDR_RING_DX, cy = 29;
   for (i = 0; i < 8; i++)
      vid_rect(cx + ring[i][0] - 1, cy + ring[i][1] - 1, 3, 3, C_TITLE,
               50 + 25 * (int)(((unsigned)i + 8u - phase) % 8u));
}

/* THE LINKING SCREEN (ui_psp.h; docs/GBA-LINK-UI.md): one screen for every
 * mode and both consoles, title LINKING, the busy ring left of the console
 * badge as on the loading screen.  Line 1 says what is happening, line 2
 * the step (its amount on the right), the 3 px bar in the console colour
 * is the loading screen's bar.  A failure replaces the two lines and the
 * footer becomes O back. */
#ifdef VITA
/* The LINKING screen's footer answers a finger too: its hints are read
 * here, a frame behind the draw like every other page, and handed to
 * whoever draws the screen through ui_linking_tapped(). */
static unsigned g_linking_btn;
unsigned ui_linking_tapped(void)
{
   unsigned b = g_linking_btn;
   g_linking_btn = 0;
   return b;
}
#endif

void ui_linking_draw(const ui_linking_view *v)
{
   char sub[100], lbl[ROOM_LABEL_CAP];
   int bx;
   if (!v)
      return;
#ifdef VITA
   tch_poll();
   g_linking_btn |= tch_buttons();
#endif
   vid_overlay_begin(1);
   g_ov_browse = 0;
   ov_backdrop(OV_SCRIM);
   vid_logo(20, 17, C_TITLE, 255);
   vid_text_hd(20 + VID_LOGO_W + 14, 16, tr("ui.linking"), C_SEL);
   snprintf(sub, sizeof(sub), "%s", v->game ? v->game : g_ov_title);
   g_ov_room_show = 1;         /* LINKING names the room */
   bx = ov_cluster_text(v->room && v->room[0]
                           ? v->room
                           : room_label(g_pcfg.group, lbl, sizeof(lbl)));
   ov_sub(sub);
   if (v->busy && !v->fail)
      ov_ring(bx);
   if (v->fail)
   {
      if (v->l1)
         vid_text(22, 72, v->l1, C_VALUE);
      if (v->l2)
         vid_text(22, 72 + FE_FONT_H + 2, v->l2, C_DIM);
      footer(v->footer ? v->footer : tr("hint.o_back"));
   }
   else
   {
      if (v->l1)
         vid_text(22, 72, v->l1, C_ITEM);
      if (v->l2)
         vid_text(22, 72 + FE_FONT_H + 2, v->l2, C_DIM);
      if (v->amount)
         ov_text_right(460, 72 + FE_FONT_H + 2, v->amount, C_DIM);
      if (v->frac >= 0)
      {
         int f = v->frac > 1000 ? 1000 : v->frac;
         vid_rect(20, 116, 440, 3, C_ACCENT_DK, 160);
         if (f > 0)
            vid_rect(20, 116, 440 * f / 1000, 3, C_CON, 255);
      }
      if (v->l3)
         vid_text(22, 130, v->l3, C_DIM);
      footer(v->footer ? v->footer : tr("hint.o_cancel"));
   }
   vid_overlay_end();
}

/* The selection: a soft fill and a 4 px edge, flush to the screen's left
 * edge so it bleeds off it rather than floating (the wake overlay's).
 * `y` is the ROW'S TEXT y: the band is placed so the text's cap height sits
 * in its optical centre (vid_band_y; docs/UI-OVERLAY.md §10).  The design's
 * `y - 4` centred the 16 px line box instead, which left the letters 1.5 px
 * low in a 24 px band and, in Settings' 20 px one, resting on its floor. */
static void ov_band(int y, int w, int h)
{
   int by = vid_band_y(y, h);
#ifdef VITA
   if (g_pcfg.theme != 1)
   {
      /* the selection: a glass pill from the page's margin, ringed */
      float nx = 12, ny = (float)(by * 2), nw = (float)(w * 2) - 4,
            nh = (float)(h * 2);
      vs_rrect(nx, ny, nw, nh, nh * 0.5f, VS_HEX(0xFFFFFF, 40));
      vs_rrect_line(nx, ny, nw, nh, nh * 0.5f, 2, VS_HEX(0xFFFFFF, 150));
      return;
   }
#endif
   vid_rect(0, by, w, h, C_ACCENT, 40);
   vid_rect(0, by, 4, h, C_ACCENT, 255);
}

static void ov_text_right(int xr, int y, const char *s, uint16_t c)
{
   vid_text(xr - vid_text_w(s), y, s, c);
}

/* The footer's stand-in when the page has something to SAY (capture,
 * conflict, a refusal): one plate across the bottom edge. */
static void ov_plate(const char *msg)
{
#ifdef VITA
   /* Text size Large: a message wider than the screen keeps the Normal size */
   if (vid_text_scope_large() && vid_text_w(msg) > VID_SCR_W - 60)
   {
      vid_text_scope(0);
      ov_plate(msg);
      vid_text_scope(1);
      return;
   }
   if (g_pcfg.theme != 1)
   {
      /* 24 px above the footer's own line: the plate used to start at the
       * footer's top (14 px above its text) and ran off the bottom edge,
       * cutting "Slot 2 saved" in half. */
      int w = vid_text_w(msg) + 40;
      /* text row, logical; Text size Large: 4 rows higher, clear of a page's taller last line */
      const int ty = OV_PLATE_Y - 32 - (vid_text_scope_large() ? 4 : 0);
      float nx = (float)(VID_SCR_W - w), ny = (float)(ty * 2 + 16 - 25);
      vs_shadow(nx, ny, (float)(w * 2), 50, 25, 14, VS_HEX(0x000000, 130));
      vs_rrect(nx, ny, (float)(w * 2), 50, 25, VS_HEX(0x1C2646, 250));
      vid_text_center(ty, msg, C_SEL);
      tch_hints_center(ty, msg);
      return;
   }
#endif
   vid_rect(0, OV_PLATE_Y, VID_SCR_W, FTR_H, C_ACCENT, 40);
   vid_text_center(OV_PLATE_Y + 2, msg, C_SEL);
#ifdef VITA
   tch_hints_center(OV_PLATE_Y + 2, msg);     /* "X delete     O keep" */
#endif
}

/* ---- chips: the Controls page's one new idiom ---------------------------
 * A plate CHIP_H tall, text inset 6 px, in four states:
 *   bound   C_ACCENT at alpha 40 (28 light), C_SEL text
 *   locked  C_CARD, C_DIM text (a fixed chord is ONE chip: START+SELECT)
 *   blank   1 px C_DIM outline at alpha 160 around the word "none"
 *   capture 1 px C_CON outline around "press...", alpha-pulsed */
enum { CHIP_BOUND, CHIP_LOCKED, CHIP_BLANK, CHIP_CAPTURE };
#define CHIP_H 16

static int chip_w(const char *label)
{
   return 12 + vid_text_w(label);
}

static void ov_outline(int x, int y, int w, int h, uint16_t c, int a)
{
   vid_rect(x, y, w, 1, c, a);
   vid_rect(x, y + h - 1, w, 1, c, a);
   vid_rect(x, y, 1, h, c, a);
   vid_rect(x + w - 1, y, 1, h, c, a);
}

/* `y` is the row's TEXT y, as for every other row element; the plate is
 * placed around it with the cap height centred (vid_band_y). */
static int chip(int x, int y, const char *label, int kind, int alpha)
{
   int w = chip_w(label);
   int ty = y;
   y = vid_band_y(ty, CHIP_H);
   switch (kind)
   {
   case CHIP_BOUND:
      vid_rect(x, y, w, CHIP_H, C_ACCENT, g_pcfg.theme == 1 ? 28 : 40);
      vid_text(x + 6, ty, label, C_SEL);
      break;
   case CHIP_LOCKED:
      vid_rect(x, y, w, CHIP_H, C_CARD, 255);
      vid_text(x + 6, ty, label, C_DIM);
      break;
   case CHIP_BLANK:
      ov_outline(x, y, w, CHIP_H, C_DIM, 160);
      vid_text(x + 6, ty, label, C_DIM);
      break;
   default:
      ov_outline(x, y, w, CHIP_H, C_CON, alpha);
      vid_text(x + 6, ty, label, C_CON);
      break;
   }
   return w;
}

/* Chips joined by '+' in C_DIM; an empty chord is the "none" outline. */
static int combo_w(const char *const *parts, int n)
{
   int i, w = 0;
   if (!n)
      return chip_w("none");
   for (i = 0; i < n; i++)
      w += chip_w(parts[i]);
   return w + (n - 1) * (vid_text_w("+") + 8);
}

static int combo_right(int xr, int y, const char *const *parts, int n,
                       int kind, int alpha)
{
   int w = combo_w(parts, n), x = xr - w, i;
   if (!n)
   {
      chip(x, y, "none", CHIP_BLANK, 160);
      return w;
   }
   for (i = 0; i < n; i++)
   {
      if (i)
      {
         vid_text(x + 4, y, "+", C_DIM);
         x += vid_text_w("+") + 8;
      }
      x += chip(x, y, parts[i], kind, alpha);
   }
   return w;
}

/* A 2 px scrollbar: C_CARD track, C_ACCENT_DK thumb (the design's
 * scrollbar(): top h*pos/total, length max(8, h*view/total)). */
static void ov_scrollbar(int x, int y, int h, int pos, int view, int total)
{
   int ty, th;
   if (total <= view || total <= 0)
      return;
   ty = h * pos / total;
   th = h * view / total;
   if (th < 8)
      th = 8;
   vid_rect(x, y, 2, h, C_CARD, 255);
   vid_rect(x, y + ty, 2, th, C_ACCENT_DK, 255);
}

/* Button words for the menu, in ctl_button_order() order: the face buttons
 * as the baked glyphs (tools/bake_font.py EXTRAS), the rest spelled the way
 * the rest of the UI spells them.  CONFIG.INI uses ctl_map.c's own words. */
static const char *const CTL_UI_NAMES[CTL_NBUTTONS] = {
   "SELECT", "START", "L", "R", "UP", "DOWN", "LEFT", "RIGHT",
   VID_GLYPH_TRI, VID_GLYPH_O, VID_GLYPH_X, VID_GLYPH_SQ,
   "STICK UP", "STICK DOWN", "STICK LEFT", "STICK RIGHT",
   /* (short: a chord of them has to fit Button mapping's column; the Button
    * test page spells them out) */
   "REAR TL", "REAR TR", "REAR BL", "REAR BR"
};

#ifdef VITA
/* A page whose rows hold Text size Large draws inside the scope and gives
 * back the one it was called in (video_vita.h: vid_text_scope; the page
 * wrappers below).  The others keep the Normal faces. */
static int large_enter(void)
{
   int was = vid_text_scope_large();
   vid_text_scope(1);
   return was;
}
#define LARGE_WRAP(ret, name, params, args) \
   static ret name##_page params; \
   static ret name params \
   { \
      int was_ = large_enter(); \
      ret r_ = name##_page args; \
      vid_text_scope(was_); \
      return r_; \
   }
#endif
static ui_action screen_controls(unsigned edges, unsigned pad);
#ifdef VITA
static ui_action screen_btntest(unsigned edges);   /* vita/ui_vita_btntest.h */
static int g_bt_hold;                              /* ...Start + Select held, frames */
static int g_bt_touch;                             /* ...a finger on its footer, frames */
#endif
static ui_action screen_state_slots(unsigned edges);
#ifdef GPSP_CHEATS
static void cht_page_reset(void);
#endif

#ifdef VITA
#include "ui_vita_widgets.h"
#endif

/* ----- settings screen ---------------------------------------------------- */

/* Sectioned.  Trading profile stays FIRST (ADR-0071: it is the one setting
 * that decides whether a trade completes, and the only one that costs a
 * restart).  Header rows are labels, not stops — the cursor skips them. */
/* SET_PROFILE (Media Engine mode) was removed 2026-09-08: the single-core
 * pipeline is deprecated.  It has nowhere near the headroom to be useful --
 * the ME renderer is what makes full speed possible -- and offering it as a
 * choice only let someone end up in the slow path by accident.
 *
 * THE CODE PATH STAYS.  me_rend_teardown() falls back to CPU rendering from
 * six places (watchdog, input wedge, late frame, np_start, exit, failed ME
 * init), it is the reference the me_capture_mode=2 validation oracle compares
 * against, and it is the only renderer that exists under PPSSPP, which has no
 * Media Engine.  `me_mode` also survives as a config.ini key so a bug report
 * can still be bisected without a special build.  Only the menu row is gone. */
/* DISPLAY is PER CONSOLE (docs/DISPLAY-FEATURES.md): its rows edit the
 * profile of the console in context -- the running game's, or in the
 * browser the console TRIANGLE last switched to -- and its header says
 * which.  Everything else on this screen is global. */
#ifdef VITA
/* THE VITA'S FIRST SECTION is PLAY TOGETHER: who the player is, how the
 * consoles reach each other, and the link's two knobs.  Three rows the PSP
 * does not have; the rest of the list is the PSP's, row for row. */
enum { SET_HDR_WL, SET_NAME, SET_CONN, SET_ROOM, SET_LINKMODE, SET_DELAY,
       SET_FASTLINK, SET_OSD, SET_SHARE, SET_JOIN,
       SET_ONLINE_JOIN,   /* 2.0: the game list's Join online (browser only) */
       SET_SNES_TWO,      /* 2.0: a SNES game's Two players (browser, SNES tab only), last of its section */
       SET_HDR_VID, SET_SCALE, SET_QUALITY, SET_FILTER, SET_AMBIENT, SET_GBPAL,
       SET_SGB,
       SET_COLOR, SET_BLEND, SET_WIDE, SET_WFILL, SET_GRID, SET_LCDGRID,
       SET_CRT,      /* 2.0: CRT mask 0..10, beside Scanlines and LCD grid */
       SET_CURVE,    /* CRT curve 0..10 (pk_curve.h) */
       SET_OVERLAY,  /* the bezel: Auto / a PNG of overlays/ / Off */
       SET_BEZELFIT, /* the picture inside the bezel's window */
       SET_WSBLEND,  /* 1.4: WonderSwan profile only (set_row_shown) */
       SET_NESWIDE,  /* 1.4: NES profile only */
       SET_NESPAL,   /* 2.0: NES profile only: PAL games speed (Smooth 50 Hz / True 50 Hz) */
       SET_SCREEN,   /* 2.0: Screen Auto / OLED / LCD / PS TV: one setting for every console (pk_screen.h) */
       SET_HDR_UI,
       /* 2.0: Text size Normal / Large and High contrast Off / On, every menu
        * (the app and both players).  Language, Text size and Contrast head INTERFACE, above Theme where
        * the list's Settings opens: both are on the page as it opens, and no
        * row below Theme moved. */
       SET_LANGUAGE, SET_TEXTSIZE, SET_CONTRAST,
       SET_THEME, SET_SHELL, SET_PREVIEW, SET_COVERS, SET_REFRESH,
       SET_SHOTDIR,
       SET_HDR_GAME, SET_FFMULT, SET_FFMODE, SET_REWIND, SET_FPS,
       SET_SPEED,
       SET_CPU,      /* 1.3: CPU speed (cpuclock.h), after Keep full speed */
       SET_STEADY,   /* 1.4: Steady pacing (pace_steady.h) */
       SET_HANDOFF,  /* 1.4: Smooth hand-over (handoff_glue.h) */
       SET_CORE4,    /* 1.4: Fourth core Auto / Off (docs/FOURTH-CORE.md) */
       SET_QUICK,    /* 2.0: Quick response Off / Auto / On (vita/ahead_glue.h) */
       SET_GBCORE,   /* 2.0: Game Boy core Standard / Accurate (gbcore/gambatte_host.h) */
       /* Between GAMEPLAY and CONTROLS: every row a harness walker crosses
        * keeps its place, and Button mapping stays last.  LIBRARY is the
        * browser's only, THIS GAME a running game's only (set_row_shown). */
       /* The account and Hardcore in the browser; a running game's list
        * in game, when it has achievements (ra_vita.h). */
       SET_HDR_RA, SET_RA_ACCOUNT, SET_RA_HARDCORE, SET_RA_LIST,
       SET_RA_INDIC,      /* 2.0: challenge / progress / leaderboard indicators */
       SET_HDR_LIB,
       SET_BUBBLE,        /* 2.0.5: a home screen icon for the game picked (ui_vita_bubble.h); first, so the rows below keep their
                           * count from the top wrapping up */
       SET_NAMES, SET_COVERPIC, SET_SYNCRA, SET_FOLDERS, SET_SORT,
       SET_HDR_THIS, SET_SAVETYPE, SET_CLOCK, SET_OWN_LOOK, SET_MOTION, SET_SENS,
       SET_REVERSE, SET_LEVEL, SET_SUN,
       /* 1.4: a WonderSwan game's (set_row_shown), after every other row
        * of THIS GAME so nothing above moved */
       SET_WSROT, SET_WSVPLAY, SET_WSPAL,
       /* 2.0: a Game Boy game's own type (gb_override.txt) */
       SET_GBTYPE,
       /* 2.0: this game's own Quick response (Settings / Off / Auto / On) */
       SET_QUICKGAME,
       SET_GBCOREGAME,   /* 2.0: this game's own Game Boy core (Settings / Standard / Accurate) */
       /* 2.0: a Game Boy Camera game's picture source, and the Game Boy
        * Printer on the serial port (a Game Boy game's) */
       SET_CAMERA, SET_PRINTER,
       /* 2.0: this game's own Rear touch panel, and a NES game's Port 2 (Zapper) */
       SET_REARGAME, SET_PORT2,
       /* 1.4: the running game's save as a plain file for other emulators
        * (docs/SAVES.md; ui_host_export_save) */
       SET_EXPORT,
       /* another emulator's save in its place (ui_host_import_save) */
       SET_IMPORT,
       /* 1.4: a one-line About: facts, not settings (read-only rows) */
       SET_HDR_ABOUT, SET_ABOUT_UPDATE, SET_ABOUT_CORE4,
       /* The plain choices of the controls come before Button mapping,
        * which stays last (the harness walkers wrap up to it). */
       SET_HDR_CTL, SET_STICK, SET_ABSWAP, SET_STICKRW, SET_SHOTCOMBO,
       SET_TAPMENU, SET_REARTOUCH, SET_BTNTEST,
       SET_CONTROLS,
       SET_COUNT };
#define SET_FIRST SET_NAME
#else
enum { SET_HDR_WL, SET_ROOM, SET_LINKMODE, SET_OSD, SET_SHARE, SET_JOIN,
       SET_FASTLINK,
       SET_HDR_VID, SET_SCALE, SET_FILTER, SET_AMBIENT, SET_GBPAL,
       SET_HDR_UI, SET_THEME, SET_SHELL,
       SET_HDR_GAME, SET_FFMULT, SET_FFMODE, SET_FPS,
#ifdef REWIND
       SET_REWIND, SET_REWIND_MB,
#endif
       SET_HDR_CTL, SET_STICK, SET_CONTROLS,
       SET_COUNT };
#define SET_FIRST SET_ROOM
#endif

#ifdef VITA
/* The Fast-forward row's values, slowest first.  2x and 3x can keep the
 * sound, sped up (main_vita.c sink_audio); Unlimited is always silent. */
static const struct { int mode, sound; } ff_steps[] = {
   { PCFG_FF_2X, 0 }, { PCFG_FF_2X, 1 }, { PCFG_FF_2X, 2 },
   { PCFG_FF_3X, 0 }, { PCFG_FF_3X, 1 }, { PCFG_FF_3X, 2 },
   { PCFG_FF_UNLIMITED, 0 }, { PCFG_FF_SMOOTH, 0 },
};

static int ff_step_now(void)
{
   const int mode = pcfg_ff_mode();
   const int sound = (mode == PCFG_FF_2X || mode == PCFG_FF_3X)
                     ? (g_pcfg.ff_audio < 0 ? 0 : g_pcfg.ff_audio > 2 ? 2
                                                  : g_pcfg.ff_audio) : 0;
   int k;
   for (k = 0; k < (int)(sizeof(ff_steps) / sizeof(ff_steps[0])); k++)
      if (ff_steps[k].mode == mode && ff_steps[k].sound == sound)
         return k;
   return 2;
}
#endif

static const struct { unsigned char header; const char *label; } set_rows[SET_COUNT] = {
#ifdef VITA
   /* Not "PLAY TOGETHER": that is the in-game menu's page, and the owner
    * looked for "Two players on this Vita" here. */
   { 1, TR_KEY("settings.link_setup") },
   { 0, TR_KEY("settings.player_name") },
   { 0, TR_KEY("settings.connection") },
   { 0, TR_KEY("settings.room") },
#else
   { 1, "WIRELESS" },
   { 0, "Room" },
#endif
   /* Link Cable / Wireless Adapter, PER GAME (docs/GBA-LINK-UI.md): the
    * design puts it here, between Room and Session overlay. */
   { 0, TR_KEY("settings.link_mode") },
#ifdef VITA
   { 0, TR_KEY("settings.link_delay") },
   { 0, TR_KEY("settings.fast_link") },         /* GBAdhoc 4.0's, beside the other link knob */
#endif
   { 0, TR_KEY("settings.session_overlay") },
   /* BROWSER ONLY (docs/SAVE-SHARE.md): hidden in the in-game Settings, so
    * every row there keeps its place and its count (set_row_shown).  Share
    * game data HOSTS a data-share room on the Settings room; the row under
    * it is the ordinary room list -- the in-game Wireless menu's -- which
    * the browser had no way to reach.  There is no other entry: a joined
    * room that turns out to be a data share opens its menu by itself. */
   { 0, TR_KEY("settings.share_game_data") },
#ifdef VITA
   /* The Vita joins the share on its own Room (Settings > Room) over Wi-Fi
    * (vita/share_vita.c); the link's Join list holds only links.  Fast link
    * is up with Link delay. */
   { 0, TR_KEY("settings.join_a_share") },
   /* 2.0, BROWSER ONLY: type a friend's room code from the game list; the
    * game it needs is found in the library (set_row_shown) */
   { 0, TR_KEY("settings.join_online") },
   /* 2.0, BROWSER ONLY, SNES tab only: host or join Two players with the highlighted game (snes.bin plays it) */
   { 0, TR_KEY("settings.two_players") },
#else
   { 0, "Join: scan for rooms" },
   /* BROWSER ONLY too, and LAST in the section, so no row a harness walker
    * counts has moved (in game the row is in the Wireless menu itself). */
   { 0, "Fast link" },
#endif
   { 1, TR_KEY("settings.display") },              /* + " (GBA)" etc., drawn per console */
   { 0,
#ifdef VITA
     TR_KEY("settings.screen_size")
#else
     "Video scale"
#endif
   },
#ifdef VITA
   { 0, TR_KEY("settings.image_quality") },
#endif
   { 0, TR_KEY("settings.video_filter") },
   { 0, TR_KEY("settings.ambient_glow") },
   { 0, TR_KEY("settings.game_boy_colours") },
#ifdef VITA
   /* A Game Boy's only, and greyed (stepped over) on the others, so no row
    * a harness walker counts on a GBA moves. */
   { 0, TR_KEY("settings.sgb_border") },
   /* After the PSP's rows of the section, so those keep their order. */
   { 0, TR_KEY("settings.lcd_colours") },
   { 0, TR_KEY("settings.lcd_ghosting") },
   { 0, TR_KEY("settings.wide_view") },
   { 0, TR_KEY("settings.screen_fill") },        /* the wide view's margins: bars / soft edges / stretch */
   /* 1.2: what were vita.ini keys, now rows (players asked for them) */
   { 0, TR_KEY("settings.scanlines") },          /* 0..10, like the players' */
   { 0, TR_KEY("settings.lcd_grid") },           /* 0..10 */
   { 0, TR_KEY("settings.crt_mask") },           /* 0..10 */
   { 0, TR_KEY("settings.crt_curve") },          /* 0..10 */
   { 0, TR_KEY("settings.screen_overlay") },
   { 0, TR_KEY("settings.bezel_fit") },
   { 0, TR_KEY("settings.smooth_75_hz_motion") },
   { 0, TR_KEY("settings.wide_view") },
   { 0, TR_KEY("settings.pal_games_speed") },
   { 0, TR_KEY("settings.screen") },             /* every console, whatever profile is open */
#endif
   { 1, TR_KEY("settings.interface") },
#ifdef VITA
   { 0, TR_KEY("settings.language") },        /* 2.0: the menus' language (vita/i18n.h) */
   { 0, TR_KEY("settings.text_size") },
   { 0, TR_KEY("settings.high_contrast") },
#endif
   { 0, TR_KEY("settings.theme") },
#ifdef VITA
   { 0, TR_KEY("settings.game_list") },
   { 0, TR_KEY("settings.game_previews") },
   /* Browser only: what artfetch.h found, and X looks again for the
    * covers the server did not have. */
   { 0, TR_KEY("settings.covers") },
   { 0, TR_KEY("settings.refresh_library") },
   { 0, TR_KEY("settings.screenshot_folder") },
#else
   { 0, "Menu style" },
#endif
   { 1, TR_KEY("settings.gameplay") },
   { 0, TR_KEY("settings.fast_forward") },
   { 0, TR_KEY("settings.ff_button_square") },
#ifdef VITA
   { 0, TR_KEY("settings.rewind") },
#endif
   /* "A/B buttons" (3.0's btn_swap) was here.  Button mapping does the same
    * and more, and an old swapped config is converted into bind_a/bind_b at
    * load (ctl_load_ini), so the row went.  Rows are walked by count: the
    * harness walkers only ever cross rows ABOVE this point, or wrap UP to
    * Button mapping, so none of their arithmetic moved. */
   { 0, TR_KEY("settings.fps_counter") },
#ifdef VITA
   /* After FPS counter, so the rows the harness walkers cross keep their
    * places. */
   { 0, TR_KEY("settings.keep_full_speed") },
   /* 1.3: 500 or 444 MHz (cpuclock.h).  One row, right here. */
   { 0, TR_KEY("settings.cpu_speed") },
   { 0, TR_KEY("settings.steady_pacing") },
   { 0, TR_KEY("settings.smooth_hand_over") },
   { 0, TR_KEY("settings.fourth_core") },
   { 0, TR_KEY("settings.quick_response") },
   { 0, TR_KEY("settings.game_boy_core") },
   { 1, TR_KEY("settings.retroachievements") },
   { 0, TR_KEY("settings.account") },
   { 0, TR_KEY("settings.hardcore") },
   { 0, TR_KEY("settings.achievements") },
   { 0, TR_KEY("settings.achievement_indicators") },
   { 1, TR_KEY("settings.library") },
   { 0, TR_KEY("settings.home_screen_icon") },
   /* 1.4: Game title / File name (GitHub #16).  First under the header, so
    * the walkers that wrap up from the top to Cover picture, Game folders
    * and Game order keep their counts. */
   { 0, TR_KEY("settings.game_names") },
   /* The labels follow the enum: Cover picture, then Sync RetroArch saves
    * (they were in the other order, so each row wore the other's name). */
   { 0, TR_KEY("settings.cover_picture") },
   /* 1.3: RetroArch saves stay in step (save_sync.h).  Above Game folders,
    * so the walkers that wrap up from the top to Game folders / Game order
    * keep their counts. */
   { 0, TR_KEY("settings.sync_retroarch_saves") },
   /* Folders of games beside roms/ (vita.ini extra_roms; GitHub #5).
    * Above Game order, which the harness walkers reach by wrapping up from
    * the top past Button mapping: it keeps that place. */
   /* Before Game folders: the harness walks up from the top to Game
    * folders (Button mapping, Game order, Game folders) and keeps its row. */
   { 0, TR_KEY("settings.game_folders") },
   { 0, TR_KEY("settings.game_order") },
   /* The running game's own (config_psp.h pcfg_game): its look, and the
    * sensor rows of a sensor cartridge (fe_sensor.h). */
   { 1, TR_KEY("settings.this_game") },
   /* GBA games, for ROM hacks the app does not detect right; read at the
    * next start of the game.  Placed above Display settings so the rows a
    * walker reaches by wrapping up from the top keep their place. */
   { 0, TR_KEY("settings.save_type") },
   { 0, TR_KEY("settings.clock_rtc") },
   { 0, TR_KEY("settings.display_settings") },
   { 0, TR_KEY("settings.motion_controls") },
   { 0, TR_KEY("settings.motion_strength") },
   { 0, TR_KEY("settings.direction") },
   { 0, TR_KEY("settings.level") },
   { 0, TR_KEY("settings.sunlight") },
   { 0, TR_KEY("settings.rotation") },
   { 0, TR_KEY("settings.vertical_play") },
   { 0, TR_KEY("settings.palette") },
   { 0, TR_KEY("settings.game_boy_type") },
   { 0, TR_KEY("settings.quick_response") },
   { 0, TR_KEY("settings.game_boy_core") },
   { 0, TR_KEY("settings.camera") },
   { 0, TR_KEY("settings.game_boy_printer") },
   { 0, TR_KEY("settings.rear_touch_panel") },
   { 0, TR_KEY("settings.port_2") },
   { 0, TR_KEY("settings.export_save_for_other_emulators") },
   { 0, TR_KEY("settings.import_save") },
   { 1, TR_KEY("settings.about") },
   { 0, TR_KEY("settings.check_for_updates") },
   { 0, TR_KEY("settings.extra_cpu_core") },
#endif
#if !defined(VITA) && defined(REWIND)
   /* Hold the Rewind button (Triangle unless remapped) and the game runs
    * backwards.  Both rows are read when a game is started. */
   { 0, TR_KEY("settings.rewind") },
   { 0, TR_KEY("settings.rewind_length") },
#endif
   /* Last, so every row above keeps its position (the harness ui_demo walks
    * this list by count).  X opens the page; it is not a value to cycle. */
   { 1, TR_KEY("settings.controls") },
   /* Above Button mapping, which stays LAST: the harness walkers reach it
    * by wrapping up from the top. */
#ifndef VITA
   { 0, "Thumbstick" },
#else
   { 0, "Left stick" },
   { 0, TR_KEY("settings.a_and_b_buttons") },
   { 0, TR_KEY("settings.rewind_with_right_stick") },
   { 0, TR_KEY("settings.screenshot_button_combo") },
   { 0, TR_KEY("settings.tap_screen_for_menu") },
   { 0, TR_KEY("settings.rear_touch_panel") },
   { 0, TR_KEY("settings.button_test") },
#endif
   { 0, TR_KEY("settings.button_mapping") },
};

/* A GBA profile has no DMG palette: the row stays visible, greyed, and the
 * cursor steps over it. */
static int linkmode_row_enabled(void);
static int snes_game_highlighted(void);      /* with the browser's page state, below */
static void ctl_value(unsigned mask, char *b, size_t n);
/* Rows that exist only in the browser's Settings: not drawn, not counted
 * and not stopped on anywhere else. */
static int set_row_shown(int idx)
{
#ifdef VITA
   /* Rows this console can never use are not listed (they used to be
    * greyed with a reason, which was noise in a 55-row page). */
   if (idx == SET_GBPAL)
      return pcfg_display_console() == FE_CONSOLE_GB ||
             pcfg_display_console() == FE_CONSOLE_GBC;
   if (idx == SET_SGB)
      return pcfg_display_console() == FE_CONSOLE_GB;
   if (idx == SET_COLOR)
      return pcfg_color_modes(pcfg_display_console()) > 0;
   if (idx == SET_BLEND)
      return pcfg_ghost_modes(pcfg_display_console()) > 0;
   if (idx == SET_WIDE || idx == SET_WFILL)
      return pcfg_wide_modes(pcfg_display_console()) > 0;
   if (idx == SET_FASTLINK)
      return pcfg_display_console() == FE_CONSOLE_GBA;
   if (idx == SET_HDR_LIB || idx == SET_SORT || idx == SET_FOLDERS ||
       idx == SET_SYNCRA || idx == SET_COVERPIC || idx == SET_NAMES)
      return g_ov_browse;
   if (idx == SET_BUBBLE)
      return g_ov_browse && bubble_offered();
   if (idx == SET_RA_ACCOUNT || idx == SET_RA_HARDCORE)
      return g_ov_browse;
   if (idx == SET_RA_INDIC)
      return g_ov_browse || ra_summary(NULL, NULL, NULL, NULL, NULL);
   if (idx == SET_HDR_RA || idx == SET_RA_LIST)
      return g_ov_browse ? idx == SET_HDR_RA
                         : ra_summary(NULL, NULL, NULL, NULL, NULL);
   if (idx == SET_WSBLEND)
      return pcfg_display_console() == FE_CONSOLE_WSWAN;
   if (idx == SET_NESWIDE || idx == SET_NESPAL)
      return pcfg_display_console() == FE_CONSOLE_NES;
   if (idx >= SET_WSROT && idx <= SET_WSPAL)
      return !g_ov_browse && g_pgame.on && g_pgame.console == FE_CONSOLE_WSWAN;
   if (idx == SET_QUICK)       /* a running game: only a console that runs ahead; the game list: the setting for them all */
      return g_ov_browse || (g_pgame.on && app_quick_supported(g_pgame.console));
   if (idx == SET_QUICKGAME)
      return !g_ov_browse && g_pgame.on && app_quick_supported(g_pgame.console);
   if (idx == SET_GBCORE || idx == SET_GBCOREGAME)   /* the game list: the setting for every Game Boy game; a running game: its own */
      return idx == SET_GBCORE ? g_ov_browse || (g_pgame.on && (g_pgame.console == FE_CONSOLE_GB || g_pgame.console == FE_CONSOLE_GBC))
                               : !g_ov_browse && g_pgame.on && (g_pgame.console == FE_CONSOLE_GB || g_pgame.console == FE_CONSOLE_GBC);
   /* the players have these two on their own Controls page */
   if (idx == SET_BTNTEST || idx == SET_REARTOUCH)
      return !ui_console_is_player(pcfg_display_console());
   if (idx == SET_REARGAME)
      return !g_ov_browse && g_pgame.on;
   if (idx == SET_PORT2)
      return !g_ov_browse && g_pgame.on && g_pgame.console == FE_CONSOLE_NES;
   if (idx == SET_GBTYPE || idx == SET_PRINTER)
      return !g_ov_browse && g_pgame.on &&
             (g_pgame.console == FE_CONSOLE_GB || g_pgame.console == FE_CONSOLE_GBC);
   if (idx == SET_CAMERA)
      return !g_ov_browse && g_pgame.on && fe_host_gbcam_present();
   if (idx == SET_EXPORT || idx == SET_IMPORT)
      return !g_ov_browse && g_pgame.on;
   if (idx >= SET_HDR_THIS && idx <= SET_SUN)
   {
      unsigned k = fe_host_sensor_kinds();
      if (g_ov_browse || !g_pgame.on)
         return 0;
      if (idx == SET_MOTION || idx == SET_SENS || idx == SET_REVERSE)
         return (k & (FE_SENSOR_GYRO | FE_SENSOR_TILT | FE_SENSOR_MBC7)) != 0;
      if (idx == SET_LEVEL)
         return (k & (FE_SENSOR_TILT | FE_SENSOR_MBC7)) != 0;
      if (idx == SET_SUN)
         return (k & FE_SENSOR_SOLAR) != 0;
      if (idx == SET_SAVETYPE || idx == SET_CLOCK)
         return g_pgame.console == FE_CONSOLE_GBA;
      if (idx == SET_OWN_LOOK || idx == SET_HDR_THIS)
         return 1;
      return 1;
   }
   if (idx == SET_SNES_TWO)
      return g_ov_browse && (pcfg_display_console() == FE_CONSOLE_SNES || ui_sega_two_ok(pcfg_display_console())) &&
             snes_game_highlighted();
   return (idx != SET_SHARE && idx != SET_JOIN && idx != SET_ONLINE_JOIN &&
           idx != SET_COVERS && idx != SET_REFRESH) ||
          g_ov_browse;
#else
   return (idx != SET_SHARE && idx != SET_JOIN && idx != SET_FASTLINK) ||
          g_ov_browse;
#endif
}

/* "Fast link" (docs/GBA-LINK-UI.md): two frames of buttons per packet in a
 * GBA Link Cable session.  The HOST's setting is the session's; a guest's is
 * ignored (and left alone).  It does nothing for a GB/GBC link or for the
 * Wireless Adapter, so the row is greyed there. */
#define FASTLINK_HINT1 tr("settings.help.for_a_strong_connection_slightly_faster")
#define FASTLINK_HINT2 tr("settings.help.the_host_s_setting_is_used")
static int fastlink_row_enabled(void)
{
   return pcfg_display_console() == FE_CONSOLE_GBA;
}

#ifdef VITA
/* The running Game Boy game's type (gb_override.txt), read once per game and
 * after a change, not once per drawn frame. */
static char g_gbtype_path[320];
static int  g_gbtype_have, g_gbtype_val;
static int gbtype_now(void)
{
   if (!g_gbtype_have || strcmp(g_gbtype_path, g_pgame.path) != 0)
   {
      snprintf(g_gbtype_path, sizeof(g_gbtype_path), "%s", g_pgame.path);
      g_gbtype_val = ui_host_gb_kind_get();
      g_gbtype_have = 1;
   }
   return g_gbtype_val;
}
#endif

static int set_row_enabled(int idx)
{
   if (!set_row_shown(idx))
      return 0;
   if (idx == SET_GBPAL)
      return pcfg_display_console() != FE_CONSOLE_GBA;
#ifdef VITA
   if (idx == SET_LEVEL)
      return g_pgame.sensor_mode == PCFG_SENSOR_MOTION;
   if (idx == SET_SGB)
      return pcfg_display_console() == FE_CONSOLE_GB;
   /* An original Game Boy's colours are its palette row. */
   if (idx == SET_COLOR)
      return pcfg_color_modes(pcfg_display_console()) > 0;
   if (idx == SET_WIDE)
      return pcfg_wide_modes(pcfg_display_console()) > 0;
   if (idx == SET_WFILL)
      return pcfg_wide_modes(pcfg_display_console()) > 0 && g_pcfg.wide;
   if (idx == SET_COVERPIC)
      return g_cover_row != 0;      /* a game is highlighted in the list */
   if (idx == SET_BUBBLE)
      return g_bubble_row != 0;
#endif
   if (idx == SET_LINKMODE)
      return linkmode_row_enabled();
   if (idx == SET_FASTLINK)
      return fastlink_row_enabled();
   return 1;
}

/* The list outgrew the page when "Menu style" landed.  The pitch has
 * already been shaved twice (see below), so instead the page scrolls:
 * rows keep their absolute layout and the whole column is shifted by
 * one offset, which keeps each section header travelling with its
 * items. */
/* The overlay's viewport (docs/UI-OVERLAY.md): under the wordmark and the
 * room code, clipped by the GE scissor, with a 2 px scrollbar at x=470. */
#define SET_VIEW_TOP  76
#ifdef VITA
/* One row shorter: the line under the list says what the highlighted
 * setting does (set_help). */
/* Text size Large (Settings draws inside vid_text_scope): the two help
 * lines and the footer are each a taller line, so the list gives them 18
 * rows and the help's lines sit 18 apart instead of 15. */
#define SET_VIEW_BOT  (vid_text_scope_large() ? 206 : 224)
#define SET_HELP_Y    233
#define SET_HELP_1    (vid_text_scope_large() ? 223 : SET_HELP_Y)
#define SET_HELP_2A   (vid_text_scope_large() ? 213 : SET_HELP_Y - 8)
#define SET_HELP_2B   (vid_text_scope_large() ? 231 : SET_HELP_Y + 7)
#else
#define SET_VIEW_BOT  244
#endif
/* The cursor row's band (set_item): 20 rows on a 16 px pitch, cap height
 * centred, so it spans the row's text y .. y+19 (vid_band_y). */
#define SET_BAND_W    460
#ifdef VITA
/* THE VITA'S ROWS ARE A FINGER'S ROWS.  The PSP's 16 px pitch is 3.7 mm of
 * the Vita's glass (220 dpi; a logical pixel is two of the panel's): two
 * rows fit under one fingertip, and Settings is a page people reach for
 * with a finger.  26 px is 6 mm, the Play together pages' pitch; the page
 * shows five or six rows instead of nine and scrolls as it already did
 * (the d-pad, a drag, a flick).  Headers keep their extra 4 px. */
#define SET_PITCH     32     /* 64 px: a fingertip's row (was 52 px) */
#define SET_HDR_PITCH 30
#define SET_BAND_H    24
#define SET_HIT_H     40     /* 80 px of touch, past the art's 64 */
#else
#define SET_PITCH     FE_FONT_H
#define SET_HDR_PITCH (FE_FONT_H + 3)
#define SET_BAND_H    20
#endif

/* The lowest row the cursor row's band reaches: what the scroll has to keep
 * inside the viewport.  The text box (y + FE_FONT_H) was the old measure,
 * from when the band sat ABOVE the text; now the band is the lower edge. */
static int set_row_bot(int y)
{
   int b = vid_band_y(y, SET_BAND_H) + SET_BAND_H;
   return b > y + FE_FONT_H ? b : y + FE_FONT_H;
}

#ifdef VITA
/* THE ORDER ON SCREEN is not the enum's.  The enum keeps its values (the
 * code, the help text and config all key on them); sections are listed by
 * how often a player reaches for them: the picture first, the link last.
 * THIS GAME (the running game's own rows) sits after Gameplay. */
static const unsigned char set_sec_order[] = {
   SET_HDR_VID, SET_HDR_GAME, SET_HDR_THIS, SET_HDR_CTL, SET_HDR_LIB,
   SET_HDR_UI, SET_HDR_RA, SET_HDR_WL, SET_HDR_ABOUT };
#endif
static short set_disp[SET_COUNT];     /* display position -> enum row */
static short set_pos[SET_COUNT];      /* enum row -> display position */

static void set_order_init(void)
{
   int n = 0, k, j;
   if (set_disp[1] || set_pos[1])
      return;                         /* built (row 0 is a header: pos 0) */
#ifdef VITA
   for (k = 0; k < (int)sizeof(set_sec_order); k++)
      for (j = set_sec_order[k]; j < SET_COUNT && (j == set_sec_order[k] ||
                                                   !set_rows[j].header); j++)
         set_disp[n++] = (short)j;
#else
   for (j = 0; j < SET_COUNT; j++)
      set_disp[n++] = (short)j;
#endif
   for (k = 0; k < SET_COUNT; k++)
      set_pos[set_disp[k]] = (short)k;
}

/* The last row that is drawn, in display order. */
static int set_last_shown(void)
{
   int p;
   set_order_init();
   for (p = SET_COUNT - 1; p > 0; p--)
      if (set_row_shown(set_disp[p]))
         break;
   return set_disp[p];
}

/* Where Settings opens: on what a player most likely came to change. */
static int set_start_row(void)
{
#ifdef VITA
   if (g_scr_from == SCR_CONTROLS)
      return SET_CONTROLS;          /* back from Button mapping */
   if (g_scr_from == SCR_BTNTEST)
      return SET_BTNTEST;           /* back from Button test */
   return g_ov_browse ? SET_THEME : SET_SCALE;
#else
   return SET_FIRST;
#endif
}

static int set_row_y(int idx)
{
   /* 13 rows must fit between the header (30) and footer (252) — the Back
    * row paid for one of the Theme/FPS additions (O exits, it was pure
    * redundancy) and the pixel budget paid for the other: headers advance
    * 19 px, items 16.  Last row lands at y=235, text ends at 251 — 1 px
    * clear of the footer.  (History: the page now scrolls, see above.)  The
    * selection band is SET_BAND_H = 20 on this 16 px pitch, so it covers
    * the 4 empty top rows of the next row's line box and the previous row's
    * descender tips (y+16..y+17); no capital of a neighbour is under it. */
   int y = SET_VIEW_TOP, p;
   set_order_init();
   for (p = 0; p < set_pos[idx]; p++)
      if (set_row_shown(set_disp[p]))
         y += set_rows[set_disp[p]].header ? SET_HDR_PITCH : SET_PITCH;
   return y;
}

static void set_cursor_step(int dir)
{
   int p;
   set_order_init();
   p = set_pos[g_cursor];
   do
      p = (p + SET_COUNT + dir) % SET_COUNT;
   while (set_rows[set_disp[p]].header || !set_row_enabled(set_disp[p]));
   g_cursor = set_disp[p];
   fe_evt("settings_row row=%d", g_cursor);
}

/* Follow the cursor, and pull the section header in with the first item
 * under it -- an item that scrolls in headerless reads as orphaned. */
static void set_scroll_follow(void)
{
   int top = set_row_y(g_cursor);
   int bot = set_row_bot(top);
   int max = set_row_bot(set_row_y(set_last_shown())) - SET_VIEW_BOT;

   set_order_init();
   if (set_pos[g_cursor] > 0 && set_rows[set_disp[set_pos[g_cursor] - 1]].header)
      top = set_row_y(set_disp[set_pos[g_cursor] - 1]);
   if (max < 0)
      max = 0;
   if (top - g_set_scroll < SET_VIEW_TOP)
      g_set_scroll = top - SET_VIEW_TOP;
   if (bot - g_set_scroll > SET_VIEW_BOT)
      g_set_scroll = bot - SET_VIEW_BOT;
   if (g_set_scroll > max)
      g_set_scroll = max;
   if (g_set_scroll < 0)
      g_set_scroll = 0;
}

/* ----- link mode (docs/GBA-LINK-UI.md) -------------------------------------
 *
 * THE GAME DECIDES (link_games.h), the player overrides it per game
 * (fe_linkmode.h, roms/linkmode.txt), and the Wireless menus only ever ask
 * the HOST, and only for a game that links both ways. */

/* The file's text, for its one read and each write (BSS, never the heap). */
static char g_lm_text[FE_LINKMODE_MAX * (FE_LINKMODE_NAME + 12)];

static int lm_path(char *out, size_t cap)
{
   int n;
   if (!g_lm_dir[0])
      return -1;
   n = snprintf(out, cap, "%s/linkmode.txt", g_lm_dir);
   return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

void ui_linkmode_load(const char *rom_dir)
{
   char *text = g_lm_text;
   char path[PSP_FILE_PATH_CAP];
   SceUID fd;
   int len = 0;
   if (!rom_dir)
      return;
   snprintf(g_lm_dir, sizeof(g_lm_dir), "%s", rom_dir);
   fe_linkmode_clear(&g_lm);
   if (lm_path(path, sizeof(path)) == 0 &&
       (fd = sceIoOpen(path, PSP_O_RDONLY, 0)) >= 0)
   {
      len = sceIoRead(fd, text, sizeof(g_lm_text));
      sceIoClose(fd);
      if (len > 0)
         fe_linkmode_parse(&g_lm, text, (size_t)len);
   }
   g_lm_loaded = 1;
   fe_evt("linkmode_load n=%u bytes=%d", g_lm.n, len);
}

static int lm_save(void)
{
   char *text = g_lm_text;
   char path[PSP_FILE_PATH_CAP];
   size_t n = fe_linkmode_serialise(&g_lm, text, sizeof(g_lm_text));
   SceUID fd;
   int rc = 0;
   if (n >= sizeof(g_lm_text) || lm_path(path, sizeof(path)) != 0)
      return -1;
   fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
   if (fd < 0 || sceIoWrite(fd, text, (int)n) != (int)n)
      rc = -1;
   if (fd >= 0)
      sceIoClose(fd);
   fe_evt("linkmode_save n=%u rc=%d", g_lm.n, rc);
   return rc;
}

void ui_set_game(const char *gba_code, const char *gb_title, const char *key,
                 int cable_ready)
{
   snprintf(g_game_code, sizeof(g_game_code), "%.4s",
            gba_code ? gba_code : "");
   snprintf(g_game_gbtitle, sizeof(g_game_gbtitle), "%.16s",
            gb_title ? gb_title : "");
   snprintf(g_game_key, sizeof(g_game_key), "%s", key ? key : "");
   g_cable_ready = cable_ready;
   ov_title_take();                 /* the LINKING screen's game line */
   fe_evt("link_game code=%s key=\"%s\" table=%d override=%d cable_ready=%d",
          g_game_code, g_game_key, link_game_mode(g_game_code),
          fe_linkmode_get(&g_lm, g_game_key), cable_ready);
}

/* The game Settings > Link mode edits: the running one, or in the browser
 * the highlighted one (browser_settings filled g_bset_*). */
static int lm_target(const char **key, const char **code)
{
   if (g_ov_browse)
   {
      *key = g_bset_key;
      *code = g_bset_code;
      return g_bset_have && g_pcfg.console == FE_CONSOLE_GBA;
   }
   *key = g_game_key;
   *code = g_game_code;
   return pcfg_display_console() == FE_CONSOLE_GBA && g_game_key[0];
}

static int linkmode_row_enabled(void)
{
   const char *k, *c;
   return lm_target(&k, &c);
}

static const char *linkmode_value(void)
{
   const char *k, *c;
   int ov;
   if (!lm_target(&k, &c))
      return g_ov_browse && g_pcfg.console == FE_CONSOLE_GBA ? tr("ui.pick_a_game")
           : pcfg_display_console() != FE_CONSOLE_GBA ? tr("ui.link_cable")
                                                      : tr("ui.auto");
   ov = fe_linkmode_get(&g_lm, k);
   if (ov == FE_LM_CABLE)
      return tr("ui.link_cable");
   if (ov == FE_LM_ADAPTER)
      return tr("ui.wireless_adapter");
   switch (link_game_mode(c))
   {
   case LINK_ADAPTER: return tr("ui.auto_wireless_adapter");
   case LINK_BOTH:    return tr("ui.auto_ask");
   default:           return tr("ui.auto_link_cable");
   }
}

/* Auto -> Link Cable -> Wireless Adapter -> Auto (dir < 0 the other way). */
static void linkmode_cycle(int dir)
{
   const char *k, *c;
   int ov;
   if (!lm_target(&k, &c))
      return;
   ov = (fe_linkmode_get(&g_lm, k) + 3 + (dir < 0 ? -1 : 1)) % 3;
   if (fe_linkmode_set(&g_lm, k, ov) != 0)
      osd_toast(tr("toast.the_link_mode_list_is_full"));
   else
      (void)lm_save();
   fe_evt("linkmode_set key=\"%s\" mode=%d", k, ov);
}

/* What Host does for the running game (ui_psp.h). */
int ui_host_mode(void)
{
   int m;
   if (g_pcfg.console != FE_CONSOLE_GBA)
      return UI_HOST_CABLE;                    /* the GB link is a cable */
   m = fe_linkmode_effective(link_game_mode(g_game_code),
                             fe_linkmode_get(&g_lm, g_game_key));
   if (!g_cable_ready)
      return UI_HOST_ADAPTER;                  /* no mirror in this boot */
   return m == LINK_ADAPTER ? UI_HOST_ADAPTER
        : m == LINK_BOTH    ? UI_HOST_ASK : UI_HOST_CABLE;
}

int ui_link_mode_for(const char *code, const char *key)
{
   return fe_linkmode_effective(link_game_mode(code),
                                fe_linkmode_get(&g_lm, key));
}

int ui_host_cable(void)
{
   return g_host_cable;
}

void ui_set_link(const ui_link_view *v)
{
   if (!v)
   {
      memset(&g_link, 0, sizeof(g_link));
#ifdef VITA
      g_link_peer[0] = g_link_error[0] = g_link_online_code[0] = '\0';
      g_link.rtt_ms = g_link.signal_pct = -1;
#endif
      return;
   }
   g_link = *v;
#ifdef VITA
   snprintf(g_link_online_code, sizeof(g_link_online_code), "%s",
            v->online_code ? v->online_code : "");
   g_link.online_code = g_link_online_code;
#endif
   snprintf(g_link_room, sizeof(g_link_room), "%s", v->room ? v->room : "");
   snprintf(g_link_game, sizeof(g_link_game), "%s", v->game ? v->game : "");
   g_link.room = g_link_room;
   g_link.game = g_link_game;
#ifdef VITA
   snprintf(g_link_peer, sizeof(g_link_peer), "%s", v->peer ? v->peer : "");
   snprintf(g_link_error, sizeof(g_link_error), "%s",
            v->error ? v->error : "");
   g_link.peer = g_link_peer;
   g_link.error = g_link_error;
#endif
}

/* Which kinds of room this game can join (Join follows the host's room;
 * the override only widens what an adapter/cable-only game may enter, so a
 * hack the table gets wrong is not locked out). */
static int join_can_cable(void)
{
   if (g_pcfg.console != FE_CONSOLE_GBA)
      return 1;
   return g_cable_ready &&
          (link_game_mode(g_game_code) != LINK_ADAPTER ||
           fe_linkmode_get(&g_lm, g_game_key) == FE_LM_CABLE);
}

static int join_can_adapter(void)
{
   if (g_pcfg.console != FE_CONSOLE_GBA)
      return 0;
   return !g_cable_ready || link_game_mode(g_game_code) != LINK_CABLE ||
          fe_linkmode_get(&g_lm, g_game_key) == FE_LM_ADAPTER;
}

/* A ROM file's name as a sentence wants it: "Advance Wars 2 - Black Hole
 * Rising (USA)" -> "Advance Wars 2", "Pokemon - Crystal Version" ->
 * "Pokemon Crystal" (the design's short form): the region tags go, and the
 * part before " - " stays -- with the subtitle, minus " Version", when the
 * part before is only the series name Pokemon. */
static void short_game_name(const char *full, char *out, size_t cap)
{
   char t[100], *p, *sub = NULL;
   size_t n;
   snprintf(t, sizeof(t), "%s", full ? full : "");
   p = strpbrk(t, "([");
   if (p)
      *p = '\0';
   p = strstr(t, " - ");
   if (p)
   {
      *p = '\0';
      sub = p + 3;
   }
   for (n = strlen(t); n && t[n - 1] == ' '; n--)
      t[n - 1] = '\0';
   if (sub && !strcasecmp(t, "Pokemon"))
   {
      char *v = strstr(sub, " Version");
      if (v)
         *v = '\0';
      for (n = strlen(sub); n && sub[n - 1] == ' '; n--)
         sub[n - 1] = '\0';
      snprintf(out, cap, "%s %s", t, sub);
   }
   else
      snprintf(out, cap, "%s", t);
}

/* The game's name for screens: the table's, else the ROM's own, short. */
static const char *own_game_name(void)
{
   static char nm[64];
   const char *t = link_game_title(g_game_code);
   if (t)
      return t;
   short_game_name(g_ov_title, nm, sizeof(nm));
   return nm;
}

#ifndef VITA      /* the Vita's rooms: join_decide, vita/ui_vita_play.h */
/* One scan row, decided: its columns and whether X joins it.  The plate
 * (why not) is written when it cannot be joined. */
typedef struct
{
   char mode[32], title[64], plate[96];
   int ok;
} scan_row;

static void scan_row_decide(const char *group, scan_row *r)
{
   char room[ROOM_LABEL_CAP], code[5];
   int num, kind = room_parse(group, &num, code), gba = g_pcfg.console ==
                                                         FE_CONSOLE_GBA;
   room_label(group, room, sizeof(room));
   memset(r, 0, sizeof(*r));
   r->ok = 1;
   /* "Share game data" rooms (docs/SAVE-SHARE.md) are joined from the game
    * list and nowhere else; link rooms need their game open.  Either way
    * the row is listed, and says why it cannot be joined from here. */
   if (kind == ROOM_SHARE)
   {
      snprintf(r->mode, sizeof(r->mode), "Game data");
      snprintf(r->title, sizeof(r->title), "saves and states");
      if (!g_ov_browse)
      {
         r->ok = 0;
         snprintf(r->plate, sizeof(r->plate),
                  "%s is sharing game data. Join it from the game list.",
                  room);
      }
      return;
   }
   if (g_ov_browse)
   {
      snprintf(r->mode, sizeof(r->mode), "%s",
               kind == ROOM_ADAPTER ? "Wireless Adapter" :
               kind == ROOM_OTHER ? "" : "Link Cable");
      snprintf(r->title, sizeof(r->title), "a game link");
      r->ok = 0;
      snprintf(r->plate, sizeof(r->plate),
               "%s is a link room. Open the game first, then join.", room);
      return;
   }
   switch (kind)
   {
   case ROOM_ADAPTER:
      if (gba)
      {
         snprintf(r->mode, sizeof(r->mode), "Wireless Adapter");
         if (!join_can_adapter())
         {
            r->ok = 0;
            snprintf(r->plate, sizeof(r->plate),
                     "%s is a Wireless Adapter room. This game links by cable."
, room);
         }
      }
      else
      {
         /* An older (3.1 beta) GB-link host advertised GPSPnn too: let the
          * handshake decide (owner, 2026-10-03). */
         snprintf(r->mode, sizeof(r->mode), "older version");
         snprintf(r->title, sizeof(r->title), "GB link or GBA adapter");
      }
      break;
   case ROOM_CABLE_GBA:
   {
      const char *t = !strcmp(code, g_game_code) ? own_game_name()
                                                 : link_game_title(code);
      snprintf(r->mode, sizeof(r->mode), "Link Cable");
      if (t)
         snprintf(r->title, sizeof(r->title), gba ? "%.56s" : "%.50s (GBA)", t);
      else
         snprintf(r->title, sizeof(r->title), "another game (%s)", code);
      if (!gba)
      {
         r->ok = 0;
         snprintf(r->plate, sizeof(r->plate),
                  "%s is a Game Boy Advance room.", room);
      }
      else if (strcmp(code, g_game_code) != 0)
      {
         char tt[64];
         r->ok = 0;
         snprintf(tt, sizeof(tt), "%.60s", t ? t : r->title);
         clip_title(tt, 240);
         snprintf(r->plate, sizeof(r->plate),
                  t ? "%s is playing %s. Open it to join."
                    : "%s is playing %s.", room, tt);
      }
      else if (!join_can_cable())
      {
         r->ok = 0;
         snprintf(r->plate, sizeof(r->plate), g_cable_ready
                  ? "%s is a Link Cable room. This game links by adapter."
                  : "%s is a Link Cable room. Restart the game to link.",
                  room);
      }
      break;
   }
   case ROOM_CABLE_GB:
      snprintf(r->mode, sizeof(r->mode), "Link Cable");
      snprintf(r->title, sizeof(r->title), "Game Boy / Color");
      if (gba)
      {
         r->ok = 0;
         snprintf(r->plate, sizeof(r->plate), "%s is a Game Boy room.", room);
      }
      break;
   default:
      break;                     /* verbatim; the handshake decides */
   }
}
#endif /* !VITA */

static int g_profile_changed;
#ifdef VITA
static int g_library_refresh;
#ifdef VITA
/* Settings > LIBRARY > Game order changed: the browser re-sorts its views. */
static int g_library_resort;
#endif
#endif

/* me_mode_name() was here.  It rendered the Media Engine row's value and
 * went with the row; the mode itself is still read from config.ini and still
 * falls back automatically.  See the SET_PROFILE note above the enum. */

#ifdef VITA
/* Export save for other emulators: 0 = for RetroArch (SS_DEST_RETROARCH),
 * 1 = a plain .sav beside the game (SS_DEST_ROM_SAV) */
static int g_export_dest;
#endif

static void settings_adjust(int id, int dir)
{
   switch (id)
   {
   case SET_SCALE:
#ifdef VITA
      /* Smallest to largest, not by number: 2x, 3x, fit, 4x crop, stretch
       * (the numbers are the PSP's plus one appended; video_psp.h). */
      g_pcfg.scale = vid_scale_step(g_pcfg.scale, dir);
#else
      g_pcfg.scale = (g_pcfg.scale + VID_SCALE_MODES + dir) % VID_SCALE_MODES;
#endif
      pcfg_display_commit();
      vid_set_mode(g_pcfg.scale, g_pcfg.filter);
      fe_evt("video_mode scale=%s filter=%s profile=%s",
             vid_scale_name(g_pcfg.scale), vid_filter_name(g_pcfg.filter),
             pcfg_console_tag(pcfg_display_console()));
      break;
   case SET_FILTER:
#ifdef VITA
      if (g_pcfg.quality >= PCFG_QUALITY_2X)
         g_pcfg.filter = g_pcfg.filter == VID_FILTER_XBRZ
                       ? VID_FILTER_SCALE : VID_FILTER_XBRZ;
      else
      {
         /* Under Original the row shows sharp bilinear, what is drawn: the
          * step starts from there, not from Auto's hidden stored filter. */
         if (g_pcfg.quality == PCFG_QUALITY_ORIGINAL)
            g_pcfg.filter = VID_FILTER_SHARP;
         g_pcfg.quality = PCFG_QUALITY_AUTO;
#endif
      /* nearest -> bilinear -> sharp bilinear (docs/SHARP-BILINEAR.md) ->
       * xBRZ -> Scale3x.  The LCD grid and scanlines are rows of their own
       * (Scanlines, LCD grid), over any of them. */
#ifdef VITA
      {
         static const int order[5] = { VID_FILTER_NEAREST, VID_FILTER_BILINEAR,
            VID_FILTER_SHARP, VID_FILTER_XBRZ, VID_FILTER_SCALE };
         int k;
         for (k = 0; k < 5 && order[k] != g_pcfg.filter; k++)
            ;
         g_pcfg.filter = order[(k % 5 + 5 + (dir < 0 ? -1 : 1)) % 5];
      }
#else
      g_pcfg.filter = (g_pcfg.filter + VID_FILTER_MODES + dir) %
                      VID_FILTER_MODES;
#endif
#ifdef VITA
      }
#endif
      pcfg_display_commit();
      vid_set_mode(g_pcfg.scale, g_pcfg.filter);
#ifdef VITA
      ui_host_look_changed();
#endif
      fe_evt("video_mode scale=%s filter=%s profile=%s",
             vid_scale_name(g_pcfg.scale), vid_filter_name(g_pcfg.filter),
             pcfg_console_tag(pcfg_display_console()));
      break;
#ifdef VITA
   case SET_QUALITY:
      g_pcfg.quality = (g_pcfg.quality + PCFG_QUALITY_MODES + dir) % PCFG_QUALITY_MODES;
      if (g_pcfg.quality >= PCFG_QUALITY_2X &&
          g_pcfg.filter != VID_FILTER_XBRZ && g_pcfg.filter != VID_FILTER_SCALE)
         g_pcfg.filter = VID_FILTER_XBRZ;
      pcfg_display_commit();
      vid_set_mode(g_pcfg.scale, g_pcfg.filter);
      ui_host_look_changed();
      break;
#endif
   case SET_AMBIENT:
#ifdef VITA
      /* Ambient glow 0..10 (0 off); the source -- art, else the game's own
       * frame -- is not a row */
      g_pcfg.glow = (g_pcfg.glow + 11 + (dir < 0 ? -1 : 1)) % 11;
      pcfg_display_commit();
      ui_host_look_changed();
      fe_evt("ambient_glow level=%d profile=%s source=%d", g_pcfg.glow,
             pcfg_console_tag(pcfg_display_console()), vid_ambient_source());
#else
      g_pcfg.ambient = (g_pcfg.ambient + PCFG_AMB_MODES + dir) % PCFG_AMB_MODES;
      pcfg_display_commit();
      vid_ambient_mode(g_pcfg.ambient);
      fe_evt("ambient_mode mode=%d profile=%s source=%d", g_pcfg.ambient,
             pcfg_console_tag(pcfg_display_console()), vid_ambient_source());
#endif
      break;
   case SET_OSD:
      g_pcfg.osd_wireless = !g_pcfg.osd_wireless;
      osd_session_chip_refresh();
      break;
   case SET_LINKMODE:
      /* linkmode.txt, not CONFIG.INI: written here, at once */
      linkmode_cycle(dir);
      return;
   case SET_FASTLINK:
      /* read when the next session starts (main_psp.c gblink_begin;
       * vita/link_vita.c session_begin) */
      g_pcfg.fast_link = !g_pcfg.fast_link;
      fe_evt("fast_link_set on=%d", g_pcfg.fast_link);
      break;
   case SET_THEME:
      g_pcfg.theme = !g_pcfg.theme;   /* applies live — page() re-reads it */
      break;
   case SET_SHELL:
#ifdef VITA
      /* home -> shelf -> marquee -> home (backwards with dir < 0) */
      {
         int k = g_pcfg.ui_home ? 0 : g_pcfg.ui_shell ? 2 : 1;
         k = (k + (dir < 0 ? 2 : 1)) % 3;
         g_pcfg.ui_home = k == 0;
         g_pcfg.ui_shell = k == 2;
      }
#else
      g_pcfg.ui_shell = !g_pcfg.ui_shell;
#endif
      break;
#ifdef VITA
   case SET_PREVIEW:
      g_pcfg.previews = !g_pcfg.previews;
      break;
   case SET_COVERS:
      /* not a value: X looks again (screen_settings) */
      return;
#endif
   case SET_FPS:
      g_pcfg.show_fps = !g_pcfg.show_fps;
      break;
#ifdef VITA
   case SET_CPU:
      ui_host_cpu_set(!ui_host_cpu_fast());
      break;
   case SET_STEADY:
      g_pcfg.steady_pacing = !g_pcfg.steady_pacing;
      app_steady_options();
      fe_evt("steady_setting on=%d", g_pcfg.steady_pacing);
      break;
   case SET_CORE4:
      g_pcfg.core4_off = !g_pcfg.core4_off;
      app_core4_options();
      fe_evt("core4_setting off=%d", g_pcfg.core4_off);
      break;
   case SET_QUICK:
   {
      /* Off / Auto / On; an unset setting starts from this console's default */
      const int cur = g_pcfg.quick_response < 0 ? app_quick_default(pcfg_display_console()) : g_pcfg.quick_response;
      g_pcfg.quick_response = (cur + 3 + (dir < 0 ? -1 : 1)) % 3;
      app_quick_options();
      fe_evt("quick_setting mode=%d", g_pcfg.quick_response);
      break;
   }
   case SET_GBCORE:
      g_pcfg.gb_core = !g_pcfg.gb_core;
      fe_evt("gb_core_setting core=%d", g_pcfg.gb_core);
      break;
   case SET_GBCOREGAME:
      /* Follows Settings (-1) / Standard / Accurate, kept in the game's own file; read when the game starts */
      g_pgame.gb_core = (g_pgame.gb_core + 1 + 3 + (dir < 0 ? -1 : 1)) % 3 - 1;
      (void)pcfg_game_save();
      fe_evt("gb_core_setting game=%d", g_pgame.gb_core);
      break;
   case SET_QUICKGAME:
   {
      /* Follows Settings (-1) / Off / Auto / On, kept in the game's own file */
      g_pgame.quick = (g_pgame.quick + 1 + 4 + (dir < 0 ? -1 : 1)) % 4 - 1;
      (void)pcfg_game_save();
      app_quick_options();
      fe_evt("quick_setting game=%d", g_pgame.quick);
      break;
   }
   case SET_ABOUT_UPDATE:
      /* Daily (a request a day, at most, while the home screen idles) or
       * Off.  X checks now (screen_settings). */
      g_pcfg.update_check = !g_pcfg.update_check;
      app_update_options();
      fe_evt("update_check_setting on=%d", g_pcfg.update_check);
      break;
   case SET_HANDOFF:
      g_pcfg.smooth_handoff = !g_pcfg.smooth_handoff;
      app_handoff_options();
      fe_evt("handoff_setting on=%d", g_pcfg.smooth_handoff);
      break;
   case SET_SPEED:
      g_pcfg.full_speed = !g_pcfg.full_speed;
      fe_evt("full_speed_setting on=%d", g_pcfg.full_speed);
      break;
   case SET_ABSWAP:
      /* Two values: the first press of a player who never chose turns
       * the Vita's own answer around and keeps it. */
      g_pcfg.ab_buttons = ui_host_ab_circle() ? 0 : 1;
      ui_host_buttons_changed();
      fe_evt("ab_buttons_setting value=%d", g_pcfg.ab_buttons);
      break;
   case SET_STICKRW:
      g_pcfg.stick_rewind = !g_pcfg.stick_rewind;
      fe_evt("stick_rewind_setting on=%d", g_pcfg.stick_rewind);
      break;
   case SET_TAPMENU:
      g_pcfg.tap_menu = !g_pcfg.tap_menu;
      fe_evt("tap_menu_setting on=%d", g_pcfg.tap_menu);
      break;
   case SET_REARTOUCH:
      g_pcfg.rear_touch = !g_pcfg.rear_touch;
      fe_evt("rear_touch_setting on=%d", g_pcfg.rear_touch);
      break;
   case SET_REARGAME:
      /* Follows Settings (-1) / Off / On, kept in the game's own file */
      g_pgame.rear = (g_pgame.rear + 1 + 3 + (dir < 0 ? -1 : 1)) % 3 - 1;
      (void)pcfg_game_save();
      fe_evt("rear_touch_setting game=%d", g_pgame.rear);
      break;
   case SET_PORT2:
      /* Auto / Zapper / Controller, kept in the game's own file; read when the game starts */
      g_pgame.nes_port2 = (g_pgame.nes_port2 + PCFG_PORT2_MODES +
                           (dir < 0 ? -1 : 1)) % PCFG_PORT2_MODES;
      (void)pcfg_game_save();
      fe_evt("port2_setting game=%d", g_pgame.nes_port2);
      break;
   case SET_SHOTCOMBO:
   {
      int stolen = -1;
      if (g_pcfg.controls.bind[CTL_SC_SHOT])
         g_pcfg.controls.bind[CTL_SC_SHOT] = 0;
      else
         (void)ctl_assign(&g_pcfg.controls, CTL_SC_SHOT,
                          CTL_L | CTL_R | CTL_SELECT, &stolen);
      fe_evt("screenshot_combo_setting on=%d", g_pcfg.controls.bind[CTL_SC_SHOT] != 0);
      break;
   }
   case SET_SGB:
      g_pcfg.sgb_border = !g_pcfg.sgb_border;
      pcfg_display_commit();
      fe_evt("sgb_border_setting on=%d", g_pcfg.sgb_border);
      break;
   case SET_RA_HARDCORE:
      ra_hardcore_set(!ra_hardcore_pref());
      break;
   case SET_RA_INDIC:
      ra_indicators_set(!ra_indicators_pref());
      break;
   case SET_RA_ACCOUNT:
   case SET_RA_LIST:
      /* not values: X acts (screen_settings) */
      return;
   case SET_FOLDERS:
      /* not a value: X opens the keyboard (screen_settings) */
      return;
   case SET_SYNCRA:
      ui_host_sync_ra_set(!ui_host_sync_ra_on());
      break;
   case SET_COVERPIC:
   case SET_BUBBLE:
      /* not a value: X opens the page (screen_settings) */
      return;
   case SET_NAMES:
      /* Display only: paths, stars, covers, play log and saves are keyed on
       * the file, never on the name shown. */
      g_pcfg.lib_names = !g_pcfg.lib_names;
      fe_evt("lib_names mode=%d", g_pcfg.lib_names);
      break;
   case SET_SORT:
      g_pcfg.lib_sort = (g_pcfg.lib_sort + 3 + dir) % 3;
      g_library_resort = 1;
      fe_evt("lib_sort order=%d", g_pcfg.lib_sort);
      break;
   case SET_OWN_LOOK:
      pcfg_game_set_override(!g_pgame.override);
      vid_set_mode(g_pcfg.scale, g_pcfg.filter);
      ui_host_look_changed();      /* (also the ambient glow) */
#ifndef VITA
      vid_ambient_mode(g_pcfg.ambient);
#endif
      if (pcfg_display_console() != FE_CONSOLE_GBA)
         fe_host_gb_palette_set(g_pcfg.gb_palette);
      fe_evt("game_look own=%d scale=%s quality=%d", g_pgame.override,
             vid_scale_name(g_pcfg.scale), g_pcfg.quality);
      break;
   case SET_MOTION:
      g_pgame.sensor_mode = !g_pgame.sensor_mode;
      fe_evt("sensor_setting mode=%d", g_pgame.sensor_mode);
      break;
   case SET_SENS:
      g_pgame.sensor_sens = (g_pgame.sensor_sens + PCFG_SENS_MODES + dir) %
                            PCFG_SENS_MODES;
      fe_evt("sensor_setting sens=%d", g_pgame.sensor_sens);
      break;
   case SET_REVERSE:
      g_pgame.sensor_rev = !g_pgame.sensor_rev;
      fe_evt("sensor_setting reverse=%d", g_pgame.sensor_rev);
      break;
   case SET_LEVEL:
      if (ui_host_sensor_level() == 0)
         osd_toast(tr("toast.level_is_how_you_hold_the"));
      else
         osd_toast(tr("toast.no_motion_reading_to_set_level"));
      break;
   case SET_SUN:
      g_pgame.sunlight = (g_pgame.sunlight + PCFG_SUN_CLOCK + 1 + dir) %
                         (PCFG_SUN_CLOCK + 1);
      fe_evt("sensor_setting sun=%d", g_pgame.sunlight);
      break;
   case SET_SAVETYPE:
      g_pgame.save_type = (g_pgame.save_type + PCFG_SAVE_MODES +
                           (dir < 0 ? -1 : 1)) % PCFG_SAVE_MODES;
      (void)pcfg_game_save();
      osd_toast(tr("toast.save_type_is_used_the_next"));
      fe_evt("game_setting save_type=%d", g_pgame.save_type);
      break;
   case SET_CLOCK:
      g_pgame.rtc_mode = (g_pgame.rtc_mode + PCFG_RTC_MODES +
                          (dir < 0 ? -1 : 1)) % PCFG_RTC_MODES;
      (void)pcfg_game_save();
      osd_toast(tr("toast.clock_is_used_the_next_time"));
      fe_evt("game_setting rtc=%d", g_pgame.rtc_mode);
      break;
#endif
#ifdef REWIND
   case SET_REWIND:
      /* Takes effect when a game is next started: the memory is taken, and
       * the store paths built, before the cartridge is loaded. */
      g_pcfg.rewind = !g_pcfg.rewind;
      fe_evt("rewind_setting on=%d mb=%d", g_pcfg.rewind, g_pcfg.rewind_mb);
      break;
   case SET_REWIND_MB:
      /* Short / Medium / Long (config_psp.h) */
      g_pcfg.rewind_mb = pcfg_rewind_mb_step(g_pcfg.rewind_mb, dir);
      fe_evt("rewind_setting on=%d mb=%d", g_pcfg.rewind, g_pcfg.rewind_mb);
      break;
#endif
   case SET_STICK:
      /* off -> moves -> custom, live: the main loop reads it every frame. */
      g_pcfg.stick = (g_pcfg.stick + 3 + (dir < 0 ? -1 : 1)) % 3;
      fe_evt("ctl_stick mode=%s", ctl_stick_name(g_pcfg.stick));
      break;
   case SET_GBPAL:
   {
      /* Applies to a running GB game at once (and to the next boot); an
       * out-of-range id read from config.ini counts as Auto (0).  Per
       * console: GB and GBC keep their own; a GBA profile has none. */
      if (!set_row_enabled(SET_GBPAL))
         return;
      g_pcfg.gb_palette = gbpal_step(g_pcfg.gb_palette, dir);
      pcfg_display_commit();
      fe_host_gb_palette_set(g_pcfg.gb_palette);
      break;
   }
   case SET_FFMULT:
#ifdef VITA
   {
      /* 1.3: 2x, and the sound kept (sped up) at 2x and 3x, are values of
       * this row, so no row below it moves. */
      const int n = (int)(sizeof(ff_steps) / sizeof(ff_steps[0]));
      int k = (ff_step_now() + n + dir) % n;
      pcfg_ff_set_mode(ff_steps[k].mode);
      g_pcfg.ff_audio = ff_steps[k].sound;
      break;
   }
#else
      pcfg_ff_set_mode((pcfg_ff_mode() + PCFG_FF_PSP_COUNT + dir) %
                       PCFG_FF_PSP_COUNT);
      break;
#endif
   case SET_FFMODE:
      g_pcfg.ff_hold = !g_pcfg.ff_hold;
      break;
#ifdef VITA
   case SET_COLOR:
   {
      /* Per console, like the rest of DISPLAY; shown on the game behind
       * the menu the moment it closes (ui_host_look_changed). */
      int n = pcfg_color_modes(pcfg_display_console());
      if (!n)
         return;
      g_pcfg.color = (g_pcfg.color % n + n + dir) % n;
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   }
   case SET_BLEND:
      if (!pcfg_ghost_modes(pcfg_display_console()))
         return;
      g_pcfg.ghost = (g_pcfg.ghost + 11 + (dir < 0 ? -1 : 1)) % 11;
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   case SET_WIDE:
   {
      int n = pcfg_wide_modes(pcfg_display_console());
      if (!n)
         return;
      g_pcfg.wide = (g_pcfg.wide % n + n + dir) % n;
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   }
   case SET_GRID:
      /* Scanlines 0..10 (0 off), per console like the rest of DISPLAY */
      g_pcfg.scan = (g_pcfg.scan + 11 + (dir < 0 ? -1 : 1)) % 11;
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   case SET_LCDGRID:
      g_pcfg.grid = (g_pcfg.grid + 11 + (dir < 0 ? -1 : 1)) % 11;
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   case SET_CRT:
      g_pcfg.crt = (g_pcfg.crt + 11 + (dir < 0 ? -1 : 1)) % 11;
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   case SET_SCREEN:
      /* every console: it is not a profile row (pcfg_save keeps it in display.ini) */
      g_pcfg.screen = (g_pcfg.screen + 4 + (dir < 0 ? -1 : 1)) % 4;
      ui_host_look_changed();
      break;
   case SET_LANGUAGE:
      /* Automatic, then each catalogue; the pseudo-locale of the tests is
       * only ever set from display.ini */
      g_pcfg.language = ((g_pcfg.language == I18N_PSEUDO ? I18N_AUTO : g_pcfg.language) +
                         I18N_PSEUDO + (dir < 0 ? -1 : 1)) % I18N_PSEUDO;
      pcfg_language_apply();
      ui_host_look_changed();
      break;
   case SET_TEXTSIZE:
      g_pcfg.text_large = !g_pcfg.text_large;
      ui_host_look_changed();   /* the renderer's text (vid_set_text_look) */
      break;
   case SET_CONTRAST:
      g_pcfg.contrast = !g_pcfg.contrast;
      ui_host_look_changed();
      break;
   case SET_CURVE:
      g_pcfg.curve = (g_pcfg.curve + 11 + (dir < 0 ? -1 : 1)) % 11;
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   case SET_OVERLAY:
      ui_host_overlay_step(dir < 0 ? -1 : 1);
      break;
   case SET_BEZELFIT:
      ui_host_bezel_fit_set(!ui_host_bezel_fit());
      break;
   case SET_NESWIDE:
      g_pcfg.nes_wide = (g_pcfg.nes_wide + 3 + (dir < 0 ? -1 : 1)) % 3;
      app_nes_options();
      fe_evt("nes_setting wide=%d", g_pcfg.nes_wide);
      break;
   case SET_NESPAL:
      g_pcfg.nes_pal_smooth = !g_pcfg.nes_pal_smooth;
      app_nes_options();
      fe_evt("nes_setting pal_smooth=%d", g_pcfg.nes_pal_smooth);
      break;
   case SET_WSBLEND:
      g_pcfg.ws_blend = !g_pcfg.ws_blend;
      app_ws_options();
      fe_evt("ws_setting blend=%d", g_pcfg.ws_blend);
      break;
   case SET_WSROT:
      g_pgame.ws_rotation = (g_pgame.ws_rotation + PCFG_WS_ROT_MODES +
                             (dir < 0 ? -1 : 1)) % PCFG_WS_ROT_MODES;
      (void)pcfg_game_save();
      app_ws_options();
      fe_evt("ws_setting rotation=%d", g_pgame.ws_rotation);
      break;
   case SET_WSVPLAY:
      g_pgame.ws_vplay = !g_pgame.ws_vplay;
      (void)pcfg_game_save();
      app_ws_options();
      fe_evt("ws_setting vertical_play=%d", g_pgame.ws_vplay);
      break;
   case SET_WSPAL:
      g_pgame.ws_palette = !g_pgame.ws_palette;
      (void)pcfg_game_save();
      app_ws_options();
      fe_evt("ws_setting palette=%d", g_pgame.ws_palette);
      break;
   case SET_CAMERA:
      g_pgame.camera = (g_pgame.camera + PCFG_CAM_MODES + (dir < 0 ? -1 : 1)) % PCFG_CAM_MODES;
      (void)pcfg_game_save();
      fe_evt("camera_setting mode=%d", g_pgame.camera);
      break;
   case SET_PRINTER:
      g_pcfg.gb_printer = !g_pcfg.gb_printer;
      fe_evt("printer_setting on=%d", g_pcfg.gb_printer);
      break;
   case SET_GBTYPE:
   {
      int k = (gbtype_now() + 3 + (dir < 0 ? -1 : 1)) % 3;
      if (ui_host_gb_kind_set(k) == 0)
      {
         g_gbtype_have = 0;
         osd_toast(tr("toast.game_boy_type_is_used_the"));
         fe_evt("game_setting gb_type=%d", k);
      }
      else
         osd_toast(tr("toast.could_not_write_gb_override_txt"));
      break;
   }
   case SET_EXPORT:
      /* LEFT / RIGHT choose where; X exports (screen_settings) */
      g_export_dest = !g_export_dest;
      return;
   case SET_IMPORT:
      /* not a value: X imports (screen_settings) */
      return;
   case SET_SHOTDIR:
      /* not a value: X opens the keyboard (screen_settings) */
      return;
   case SET_WFILL:
   {
      /* soft edges, stretch, bars */
      static const int order[3] = { 1, 2, 0 };
      int k, at = 0;
      if (!pcfg_wide_modes(pcfg_display_console()) || !g_pcfg.wide)
         return;
      for (k = 0; k < 3; k++)
         if (order[k] == g_pcfg.wide_fill)
            at = k;
      g_pcfg.wide_fill = order[(at + 3 + dir) % 3];
      pcfg_display_commit();
      ui_host_look_changed();
      break;
   }
   case SET_REWIND:
   {
      /* Off, 30 s, 1, 3, 5 minutes; the game loop hands the new length to
       * rewind_vita.c when the menu closes. */
      int k, at = 0;
      for (k = 0; k < PCFG_REWIND_STEPS; k++)
         if (pcfg_rewind_steps[k] == g_pcfg.rewind)
            at = k;
      g_pcfg.rewind = pcfg_rewind_steps[(at + PCFG_REWIND_STEPS + dir) %
                                        PCFG_REWIND_STEPS];
      fe_evt("rewind_setting seconds=%d", g_pcfg.rewind);
      break;
   }
   case SET_CONN:
      /* the connections the Connection page shows, in its order */
      g_pcfg.net_conn = conn_step(g_pcfg.net_conn, dir);
      fe_evt("net_conn value=%d", g_pcfg.net_conn);
      break;
   case SET_DELAY:
      g_pcfg.link_delay = (g_pcfg.link_delay + PCFG_LINK_DELAY_MAX + 1 + dir) %
                          (PCFG_LINK_DELAY_MAX + 1);
      fe_evt("link_delay value=%d", g_pcfg.link_delay);
      break;
   case SET_NAME:
      /* Not a value to step through: X opens the keyboard (screen_settings). */
      return;
#endif
   case SET_ROOM:
   {
      int nn = 0;
      if (strlen(g_pcfg.group) == 6 && strncmp(g_pcfg.group, "GPSP", 4) == 0)
         nn = (g_pcfg.group[4] - '0') * 10 + (g_pcfg.group[5] - '0');
      nn = (nn + 100 + dir) % 100;
      snprintf(g_pcfg.group, sizeof(g_pcfg.group), "GPSP%02d", nn);
      break;
   }
   default:
      return;
   }
   g_settings_dirty = 1;
}

#ifdef VITA
/* Separate atomic reads can briefly straddle a worker-list change. These
 * counts describe games checked and covers present, not download success. */
static int ui_cover_progress(int *seen, int *total, int *have)
{
   int busy = artfetch_progress(seen, total, have);
   if (*total < 0) *total = 0;
   if (*seen < 0) *seen = 0;
   if (*seen > *total) *seen = *total;
   if (*have < 0) *have = 0;
   if (*have > *total) *have = *total;
   return busy && *total > 0;
}
#endif

/* One settings row in the overlay: label at 30, value right-aligned at 440,
 * the cursor row on the left-bleed band. */
/* GAME BOY COLOURS: the order the row steps through (the order of the
 * GBCORE_PALETTE_* ids is the core's, not the menu's): the Game Boy Color's
 * own colours for the game first, then the classic four-shade looks, the
 * GBC button palettes, and the Super Game Boy's 32. */
static int gbpal_order(int pos)
{
   static const int head[5] = { GBCORE_PALETTE_GBC_AUTO, GBCORE_PALETTE_AUTO,
                                GBCORE_PALETTE_GREY, GBCORE_PALETTE_GREEN,
                                GBCORE_PALETTE_POCKET };
   if (pos < 5)
      return head[pos];
   return GBCORE_PALETTE_GBC_UP + (pos - 5);   /* ids 5.. follow in order */
}

static int gbpal_step(int id, int dir)
{
   int n = fe_host_gb_palette_count(), pos = 0, i;
   for (i = 0; i < n; i++)
      if (gbpal_order(i) == id)
         pos = i;
   return gbpal_order((pos + n + (dir < 0 ? -1 : 1)) % n);
}

/* The palette's colours as chips left of its name: the four of the
 * background, then the four of the sprites where those differ.  What the
 * game will show (the GBC LCD model included), for the game that is running
 * (GBC auto is its own combination), live as the row steps. */
static void gbpal_swatch(int xr, int y, int id)
{
   uint16_t c[12];
   int i, chips = 4, w;
   (void)fe_host_gb_palette_preview(id, c);
   if (memcmp(c, c + 4, 8) != 0)
      chips = 8;
   w = chips * 9 + (chips > 4 ? 4 : 0);
   xr -= w;
   for (i = 0; i < chips; i++)
   {
      vid_rect(xr + i * 9 + (i >= 4 ? 4 : 0), y + 1, 8, 12, c[i], 255);
   }
}

/* One wording on every console, in the app and in the players' menus (the
 * players capitalise their values): a value that starts with a lower case
 * letter is shown with a capital ("fit" is Fit, "sharp bilinear" is Sharp
 * bilinear).  Only for the words the app owns; a name, a path or a room
 * code is shown as it is typed (set_item_raw). */
static const char *set_cap(const char *s)
{
   static char buf[4][64];
   static int n;
   char *o = buf[n++ & 3];
   pk_u8_copy(o, 64, s);
   if (o[0] >= 'a' && o[0] <= 'z' && strncmp(o, "xBRZ", 4))      /* xBRZ is a name */
      o[0] = (char)(o[0] - 'a' + 'A');
   return o;
}

static void set_item_raw(int y, int sel, int enabled, const char *label,
                         const char *value)
{
   char lb[96], vb[96];
#ifdef VITA
   /* A label and its value that do not fit the row together (a long
    * translation, Text size Large, a long name): the value keeps at least two
    * fifths of the row, or all of it if it is shorter; the label gives way
    * first, then the value, each ending in "..." at a whole character. */
   if (value)
   {
      const int span = 440 - 30 - 10;
      int wl = vid_text_w(label), wv = vid_text_w(value);
      if (wl + wv > span)
      {
         int keep = wv < span * 2 / 5 ? wv : span * 2 / 5;
         if (wl > span - keep)
         {
            pk_u8_copy(lb, sizeof(lb), label);
            clip_title(lb, span - keep);
            label = lb;
            wl = vid_text_w(label);
         }
         if (wl + wv > span)
         {
            pk_u8_copy(vb, sizeof(vb), value);
            clip_title(vb, span - wl);
            value = vb;
         }
      }
   }
#endif
   if (sel)
      ov_band(y, SET_BAND_W, SET_BAND_H);
   vid_text(30, y, label, enabled ? (sel ? C_SEL : C_ITEM) : C_DIM);
   if (value)
      ov_text_right(440, y, value,
                    enabled ? (sel ? C_VALUE : C_ACCENT_DK) : C_DIM);
}

static void set_item(int y, int sel, int enabled, const char *label,
                     const char *value)
{
   set_item_raw(y, sel, enabled, label, value ? set_cap(value) : NULL);
}

/* The label a behaviour wears, for the host tests (app_tests.py, settings_labels):
 * "settings_row row=cover label=..." when the highlight reaches the row. */
static void set_row_trace(int sel, const char *row, const char *label)
{
   static const char *last;
   if (!sel)
      return;
   if (last == label)
      return;
   last = label;
   fe_evt("settings_row row=%s label=\"%s\"", row, tr_english_of(label));
}

#ifdef VITA
/* What the highlighted setting does, in one line under the list. */
static const char *set_help(int id)
{
   switch (id)
   {
   case SET_NAME:     return tr("settings.help.the_name_other_players_see_beside");
   case SET_CONN:
      return g_pcfg.net_conn == UI_CONN_ONLINE
             ? tr("settings.help.far_apart_the_host_shows_a")
           : g_pcfg.net_conn == UI_CONN_INTERNET
             ? tr("settings.help.advanced_the_joiner_types_the_host")
           : g_pcfg.net_conn == UI_CONN_ADHOC
             ? tr("settings.help.no_router_the_two_vitas_connect")
             : tr("settings.help.same_wi_fi_or_phone_hotspot");
   case SET_ROOM:     return tr("settings.help.a_number_that_tells_rooms_apart")
;
   case SET_LINKMODE: return g_ov_browse
             ? tr("settings.help.the_highlighted_game_link_cable_or")
             : tr("settings.help.how_this_game_links_link_cable");
   case SET_DELAY:    return tr("settings.help.auto_suits_most_fewer_frames_react")
;
   case SET_FASTLINK: return tr("settings.help.faster_link_play_on_a_strong")
;
   case SET_SHARE:    return tr("settings.help.a_vita_on_the_same_wi")
;
   case SET_JOIN:     return tr("settings.help.copy_saves_and_states_from_the")
;
   case SET_ONLINE_JOIN:
      return tr("settings.help.type_your_friend_s_room_code")
;
   case SET_SNES_TWO:
      return tr("settings.help.play_this_game_with_a_friend")
;
   case SET_OSD:      return tr("settings.help.the_small_link_status_in_the")
;
   case SET_SCALE:    return tr("settings.help.how_large_the_game_is_drawn")
;
   case SET_FILTER:
#ifdef VITA
      /* Original draws exact pixels whatever is stored here (the stored
       * filter is Auto's); choosing one here switches the quality to Auto. */
      if (g_pcfg.quality == PCFG_QUALITY_ORIGINAL)
         return tr("settings.help.set_by_image_quality_choosing_one");
#endif
      /* What the chosen one does, not a list of all of them. */
      switch (g_pcfg.filter)
      {
      case VID_FILTER_NEAREST:   return tr("settings.help.exact_pixels_sharpest_at_2x_3x")
;
      case VID_FILTER_BILINEAR:  return tr("settings.help.soft_every_pixel_blends_into_the")
;
      case VID_FILTER_SHARP:     return tr("settings.help.exact_pixels_with_softened_edges_at")
;
      case VID_FILTER_LCD:       return tr("settings.help.adds_the_handheld_screen_s_grid")
;
      case VID_FILTER_XBRZ:      return tr("settings.help.redraws_curves_and_diagonals_smoothly_the")
;
      case VID_FILTER_SCALE:     return tr("settings.help.rounds_stair_steps_only_light_adds")
;
      case VID_FILTER_SCANLINES: return tr("settings.help.darkens_a_thin_line_under_every")
;
      default:                   return tr("settings.help.how_its_pixels_are_drawn");
      }
#ifdef VITA
   case SET_QUALITY:
      return g_pcfg.quality == PCFG_QUALITY_ORIGINAL
             ? tr("settings.help.the_game_s_own_pixels_evenly")
           : g_pcfg.quality == PCFG_QUALITY_2X
             ? tr("settings.help.smoothed_at_twice_the_game_s")
           : g_pcfg.quality == PCFG_QUALITY_3X
             ? tr("settings.help.smoothed_at_three_times_its_size")
           : g_pcfg.quality == PCFG_QUALITY_4X
             ? tr("settings.help.smoothed_at_four_times_its_size")
           : g_pcfg.quality == PCFG_QUALITY_MMPX
             ? tr("settings.help.mmpx_at_twice_its_size_crisp")
             : tr("settings.help.auto_adapts_to_keep_60_fps");
#endif
   case SET_COLOR:
      if (pcfg_display_console() == FE_CONSOLE_GBA)
         return g_pcfg.color == 2 ? tr("settings.help.muted_and_dark_as_on_the")

              : g_pcfg.color == 1 ? tr("settings.help.muted_as_on_a_gba_s")

              : tr("settings.help.colours_exactly_as_the_game_sends");
      if (pcfg_display_console() == FE_CONSOLE_GBC)
         return g_pcfg.color ? tr("settings.help.as_on_a_game_boy_color")
                             : tr("settings.help.colours_exactly_as_the_game_sends");
      if (pcfg_display_console() == FE_CONSOLE_WSWAN)
         return g_pcfg.color ? tr("settings.help.as_on_a_wonderswan_s_screen")

                             : tr("settings.help.colours_exactly_as_the_game_sends");
      if (pcfg_display_console() == FE_CONSOLE_NES)
         return g_pcfg.color ? tr("settings.help.as_a_television_showed_them_a")

                             : tr("settings.help.colours_exactly_as_the_game_sends");
      return tr("settings.help.an_original_game_boy_s_shades");
   case SET_GRID:     return tr("settings.help.dark_lines_between_the_rows_like")
;
   case SET_LCDGRID:  return tr("settings.help.a_faint_pixel_grid_like_a")
;
   case SET_CRT:      return tr("settings.help.coloured_stripes_like_a_crt_tube")
;
   case SET_SCREEN:   return tr("settings.help.which_vita_screen_this_is_oled")
;
   case SET_LANGUAGE: return tr("settings.help.the_language_of_the_menus_automatic");
   case SET_TEXTSIZE: return tr("settings.help.bigger_text_in_the_menus_of")
;
   case SET_CONTRAST: return tr("settings.help.brighter_text_and_clearer_edges_in")
;
   case SET_NESWIDE:  return g_pcfg.nes_wide == 2
                             ? tr("settings.help.the_nes_picture_as_it_was")
                             : g_pcfg.nes_wide == 1
                             ? tr("settings.help.always_the_16_9_picture_unknown")
                             : tr("settings.help.the_sides_filled_with_the_game")
;
   case SET_NESPAL:   return g_pcfg.nes_pal_smooth
                             ? tr("settings.help.european_games_run_at_50_hz")
                             : tr("settings.help.european_games_run_at_50_hz_2");
   case SET_WSBLEND:  return g_pcfg.ws_blend
                             ? tr("settings.help.the_wonderswan_s_75_frames_a")

                             : tr("settings.help.the_newest_frame_only_sharper_with")
;
   case SET_WSROT:    return tr("settings.help.auto_follows_the_game_some_turn")
;
   case SET_WSVPLAY:  return g_pgame.ws_vplay
                             ? tr("settings.help.turn_the_vita_left_for_vertical")

                             : tr("settings.help.vertical_scenes_upright_on_a_level")
;
   case SET_EXPORT:   return g_export_dest
                             ? tr("settings.help.x_a_plain_sav_beside_the_game")
                             : tr("settings.help.x_a_copy_retroarch_can_use");
   case SET_IMPORT:   return tr("settings.help.import_save");
   case SET_CAMERA:   return g_pgame.camera == PCFG_CAM_FILE
                             ? tr("settings.help.what_the_camera_sees_camera_png")
                             : g_pgame.camera == PCFG_CAM_BACK
                             ? tr("settings.help.what_the_camera_sees_the_vita")
                             : tr("settings.help.what_the_camera_sees_the_vita_2");
   case SET_PRINTER:  return g_pcfg.gb_printer
                             ? tr("settings.help.pictures_a_game_prints_are_saved")
                             : tr("settings.help.off_games_find_no_printer");
   case SET_GBTYPE:   return tr("settings.help.auto_follows_the_cartridge_takes_effect")
;
   case SET_WSPAL:    return tr("settings.help.black_and_white_games_grey_or")
;
   case SET_CURVE:    return tr("settings.help.crt_curve");
   case SET_OVERLAY:  return ui_host_overlay_has_files()
                             ? tr("settings.help.your_picture_from_overlays_over_the")
                             : tr("settings.help.put_a_png_in_ux0_data");
   case SET_BEZELFIT: return tr("settings.help.bezel_fit");
   case SET_SHOTDIR:  return tr("settings.help.x_type_a_folder_ux0_pictures")
;
   case SET_BLEND:    return g_pcfg.ghost
             ? tr("settings.help.the_slow_lcd_left_a_trail")
             : tr("settings.help.the_slow_lcd_left_a_trail_2")
;
   case SET_WIDE:
      if (pcfg_display_console() != FE_CONSOLE_GBA)
         return tr("settings.help.a_game_boy_s_picture_has");
      return g_pcfg.wide == 3 ? tr("settings.help.any_game_shows_what_it_has")

           : g_pcfg.wide == 2 ? tr("settings.help.also_widens_rotating_3d_tracks_sprites")

           : g_pcfg.wide == 1 ? tr("settings.help.more_of_the_map_beside_the")

           : tr("settings.help.the_console_s_own_picture_bars");
   case SET_WFILL:
      if (pcfg_display_console() != FE_CONSOLE_GBA || !g_pcfg.wide)
         return tr("settings.help.what_fills_the_wide_view_s");
      return g_pcfg.wide_fill == 2 ? tr("settings.help.screens_with_no_more_to_show")

           : g_pcfg.wide_fill == 1 ? tr("settings.help.screens_with_no_more_to_show_2")

           : tr("settings.help.screens_with_no_more_to_show_3");
   case SET_AMBIENT:  return tr("settings.help.a_soft_glow_beside_the_picture")
;
   case SET_GBPAL:    return tr("settings.help.gbc_auto_the_colours_a_game")
;
   case SET_THEME:    return tr("settings.help.dark_or_light_menus");
#ifdef VITA
   case SET_SHELL:    return tr("settings.help.tiles_over_your_game_a_list")
;
   case SET_PREVIEW:  return tr("settings.help.rest_on_a_game_in_the")
;
   case SET_COVERS:   return tr("settings.help.retry_missing_box_art_and_title");
#else
   case SET_SHELL:    return "The game list: a shelf with box art, or art across the screen."
;
#endif
#ifdef VITA
   case SET_FFMULT:   return tr("settings.help.how_fast_it_runs_2x_and")
;
#else
   case SET_FFMULT:   return "How fast fast-forward runs.";
#endif
   case SET_FFMODE:   return tr("settings.help.hold_the_button_to_fast_forward")
;
   case SET_REWIND:
   {
      /* Names the control, whatever it is bound to. */
      static char line[96];
      char b[32];
      unsigned rb = g_pcfg.controls.bind[CTL_SC_REWIND];
      if (!g_pcfg.rewind)
         return tr("settings.help.running_the_game_backwards_is_switched");
      ctl_format(rb, b, sizeof(b), CTL_UI_NAMES, "none");
      /* 56 characters fit the line; a long chord drops the stick. */
      if (rb && g_pcfg.stick_rewind && strlen(b) <= 13)
         snprintf(line, sizeof(line), tr("settings.help.hold_or_the_right_stick_left")
, b);
      else if (rb)
         snprintf(line, sizeof(line), tr("settings.help.hold_to_go_back_in_time"), b);
      else if (g_pcfg.stick_rewind)
         snprintf(line, sizeof(line), tr("settings.help.hold_the_right_stick_left_to")
);
      else
         snprintf(line, sizeof(line), tr("settings.help.turn_on_rewind_with_right_stick")
);
      return line;
   }
   case SET_FPS:      return tr("settings.help.shows_the_game_s_speed_in");
#ifdef VITA
   case SET_CPU:      return ui_host_cpu_note();
   case SET_STEADY:   return g_pcfg.steady_pacing
                             ? tr("settings.help.busy_moments_show_every_second_frame")

                             : tr("settings.help.every_frame_when_it_can_be")
;
   case SET_ABOUT_UPDATE:
      return g_pcfg.update_check
         ? tr("settings.help.x_check_now_once_a_day")
         : tr("settings.help.x_check_now_off_no_check");
   case SET_ABOUT_CORE4:
      return tr("settings.help.whether_the_app_is_using_the");
   case SET_CORE4:    return g_pcfg.core4_off
                             ? tr("settings.help.off_the_app_stays_on_the")
                             : tr("settings.help.auto_uses_the_vita_s_fourth");
   case SET_QUICK:    return tr("settings.help.shows_what_you_press_one_frame")

;
   case SET_GBCORE:   return g_pcfg.gb_core
                             ? tr("settings.help.accurate_gambatte_closer_to_a_real")
                             : tr("settings.help.standard_the_usual_core_fast_with");
   case SET_GBCOREGAME: return tr("settings.help.this_game_s_own_choice_next_start");
   case SET_QUICKGAME: return tr("settings.help.this_game_s_own_choice_settings")
;
   case SET_HANDOFF:  return g_pcfg.smooth_handoff
                             ? tr("settings.help.drawn_on_a_second_core_heavy")

                             : tr("settings.help.off_try_this_if_the_picture");
   case SET_STICK:
      return g_pcfg.stick == CTL_STICK_OFF
         ? "Left stick is off."
         : g_pcfg.stick == CTL_STICK_CUSTOM
         ? "Left stick is bindable in Button mapping."
         : tr("btntest.left_stick_moves_like_the_d");
   case SET_ABSWAP:
      return g_pcfg.ab_buttons < 0
         ? tr("settings.help.follows_the_vita_s_own_enter")
         : ui_host_ab_circle()
         ? tr("settings.help.circle_is_a_and_confirms_in")
         : tr("settings.help.cross_is_a_and_confirms_in");
   case SET_STICKRW:
      return g_pcfg.stick_rewind
         ? tr("settings.help.hold_the_right_stick_left_to_2")
         : tr("settings.help.the_right_stick_does_not_rewind");
   case SET_TAPMENU:
      return g_pcfg.tap_menu
         ? tr("settings.help.a_tap_on_the_game_opens")
         : tr("settings.help.only_start_select_or_l_r");
   case SET_REARTOUCH:
      return g_pcfg.rear_touch
         ? tr("settings.help.the_rear_panel_s_four_corners")
         : tr("settings.help.the_rear_panel_does_nothing");
   case SET_REARGAME:
      return tr("settings.help.this_game_s_own_choice_settings_2");
   case SET_PORT2:
      return g_pgame.nes_port2 == PCFG_PORT2_ZAPPER
         ? tr("settings.help.zapper_touch_the_screen_to_aim")
         : g_pgame.nes_port2 == PCFG_PORT2_PAD
         ? tr("settings.help.controller_a_zapper_game_is_played")
         : tr("settings.help.auto_games_that_use_the_zapper");
   case SET_BTNTEST:
      return tr("settings.help.shows_each_button_stick_and_touch");
   case SET_SHOTCOMBO:
      return g_pcfg.controls.bind[CTL_SC_SHOT]
         ? tr("settings.help.shot_with_the_buttons_set_in")
         : tr("settings.help.the_vita_s_own_ps_start");
   case SET_SPEED:    return g_pcfg.full_speed
                             ? tr("settings.help.busy_moments_skip_a_frame_game")

                             : tr("settings.help.busy_moments_slow_the_game_and");
   case SET_SGB:      return tr("settings.help.super_game_boy_games_in_the")
;
   case SET_RA_ACCOUNT: return tr("settings.help.your_retroachievements_org_account");
   case SET_RA_HARDCORE: return ra_hardcore_pref()
                             ? tr("settings.help.no_states_rewind_or_cheats_from")

                             : tr("settings.help.states_rewind_and_cheats_allowed");
   case SET_RA_LIST:  return tr("settings.help.this_game_s_achievements_and_what");
   case SET_RA_INDIC: return ra_indicators_pref()
                             ? tr("settings.help.small_marks_for_a_challenge_progress")

                             : tr("settings.help.no_marks_over_the_game_unlocks");
   case SET_SYNCRA:   return ui_host_sync_ra_on()
                             ? tr("settings.help.each_save_also_goes_where_retroarch")

                             : tr("settings.help.retroarch_s_files_are_left_alone")
;
   case SET_NAMES:    return g_pcfg.lib_names
                             ? tr("settings.help.each_game_shows_its_file_name")

                             : tr("settings.help.each_game_shows_its_title_games")
;
   case SET_SORT:     return tr("settings.help.the_order_of_all_games_and")
;
   case SET_BUBBLE:   return tr("settings.help.x_an_icon_for_the_game_picked");
   case SET_COVERPIC: return tr("settings.help.x_a_picture_of_your_own")
;
   case SET_FOLDERS:  return tr("settings.help.x_add_a_folder_ux0_roms")
;
   case SET_OWN_LOOK: return g_pgame.override
                             ? tr("settings.help.display_changes_made_now_apply_to")

                             : tr("settings.help.choose_just_this_game_to_give")
;
   case SET_MOTION:   return g_pgame.sensor_mode == PCFG_SENSOR_STICK
                             ? tr("settings.help.the_right_stick_is_the_cartridge")
                             : tr("settings.help.turn_or_tilt_the_vita_the")
;
   case SET_SENS:     return tr("settings.help.how_strongly_a_turn_or_a");
   case SET_REVERSE:  return tr("settings.help.swap_it_if_turning_or_tilting");
   case SET_LEVEL:    return tr("settings.help.hold_the_vita_as_level_should");
   case SET_SAVETYPE: return tr("settings.help.for_rom_hacks_takes_effect_at");
   case SET_CLOCK:    return tr("settings.help.auto_on_where_the_game_has");
   case SET_SUN:      return tr("settings.help.how_much_sunlight_the_cartridge_s")
;
#endif
   case SET_CONTROLS: return tr("settings.help.which_button_does_what_and_the");
   default:           return "";
   }
}

/* The line under the list, drawn whole: a help text wider than the screen (the
 * line ran off its right edge) goes on a second line; a third would not fit
 * above the hints, so the end of a very long one is cut with "...". */
static void set_help_draw(const char *h)
{
   enum { HELP_W = 444 };
   char l1[160], l2[160];
   size_t n, cut = 0, len;
#ifdef VITA
   /* Text size Large: a help too long for two of the larger lines keeps the
    * Normal size (and its two lines) rather than lose its end */
   if (h && vid_text_scope_large() && vid_text_w(h) > 2 * HELP_W - 70)
   {
      vid_text_scope(0);
      set_help_draw(h);
      vid_text_scope(1);
      return;
   }
#endif
   if (!h || vid_text_w(h) <= HELP_W)
   {
      vid_text(22, SET_HELP_1, h, C_DIM);
      return;
   }
   len = strlen(h);
   if (len >= sizeof(l1))
      len = pk_u8_floor(h, sizeof(l1) - 1);       /* (never half a character) */
   /* the first line ends at the last place that fits where a line may break:
    * before a blank, or between two characters written without spaces */
   for (n = 0; n < len;)
   {
      int k;
      uint32_t cp = pk_u8_next(h + n, &k);
      n += (size_t)k;
      if (n > len)
         break;
      if (h[n] != ' ' && h[n] != '\0' &&
          !(h[n] && pk_u8_can_break(cp, pk_u8_next(h + n, &k))))
         continue;
      memcpy(l1, h, n);
      l1[n] = '\0';
      if (vid_text_w(l1) > HELP_W)
         break;
      cut = n;
   }
   if (!cut)
      cut = len;
   memcpy(l1, h, cut);
   l1[cut] = '\0';
   pk_u8_copy(l2, sizeof(l2), h + cut + (h[cut] == ' ' ? 1 : 0));
   while (l2[0] && vid_text_w(l2) > HELP_W)
   {
      size_t e = strlen(l2);
      int wide = 0;
      for (n = 0; l2[n]; n++)
         if ((unsigned char)l2[n] >= 0x80)
            wide = 1;
      if (wide)
      {
         clip_title(l2, HELP_W);                  /* whole characters, then "..." */
         break;
      }
      while (e > 0 && l2[e - 1] != ' ')
         e--;
      if (e < 2)
         break;
      l2[e - 1] = '\0';
      if (vid_text_w(l2) + vid_text_w("...") <= HELP_W)
      {
         strcat(l2, "...");
         break;
      }
   }
   vid_text(22, SET_HELP_2A, l1, C_DIM);
   vid_text(22, SET_HELP_2B, l2, C_DIM);
}

/* The finger's scroll of the list: while it is in charge the list does not
 * snap back to the cursor (the next d-pad press hands it back). */
static tch_scroll_t g_set_ts;
static int g_set_free;
static void set_touch_reset(void)
{
   tch_scroll_stop(&g_set_ts);
   g_set_free = 0;
}
#endif

#ifdef VITA
/* RETROACHIEVEMENTS > Account (ra_vita.h): X asks for the name, then the
 * password; signed in, X twice within three seconds signs out. */
static char g_ra_typed_user[64];
static unsigned g_ra_out_armed;
static void ra_page_open(void);
static ui_action screen_ra(unsigned edges);

static void ra_settings_account(void)
{
   char nm[64];
   int st = ra_account(nm, sizeof(nm));
   if (st == RA_ACCT_BUSY)
   {
      osd_toast(tr("toast.signing_in_to_retroachievements"));
      return;
   }
   if (st == RA_ACCT_IN)
   {
      unsigned now = pspcompat_time_us();
      if (g_ra_out_armed && now - g_ra_out_armed < 3000000u)
      {
         g_ra_out_armed = 0;
         ra_logout();
         osd_toast(tr("toast.signed_out_of_retroachievements"));
      }
      else
      {
         g_ra_out_armed = now ? now : 1;
         osd_toast(tr("toast.press_the_same_button_again_to"));
      }
      return;
   }
   if (ui_text_open(TXT_RA_USER, tr("ui.retroachievements_user_name"),
                    g_ra_typed_user, 32) != 0)
      osd_toast(tr("toast.the_keyboard_is_not_available"));
}

/* The keyboard closed on one of the two fields: 1 = it was ours. */
static int ra_settings_typed(void)
{
   const char *typed;
   int r = ui_text_take(TXT_RA_USER, &typed);
   if (r)
   {
      if (r > 0 && typed[0])
      {
         snprintf(g_ra_typed_user, sizeof(g_ra_typed_user), "%s", typed);
         if (ui_text_open_secret(TXT_RA_PASS, tr("ui.retroachievements_password"),
                                 PC_IME_MAX_CHARS) != 0)
            osd_toast(tr("toast.the_keyboard_is_not_available"));
      }
      return 1;
   }
   r = ui_text_take(TXT_RA_PASS, &typed);
   if (!r)
      return 0;
   if (r > 0 && typed[0])
   {
      if (ra_login(g_ra_typed_user, typed) == 0)
         osd_toast(tr("toast.signing_in_to_retroachievements"));
      else
         osd_toast(tr("toast.sign_in_is_already_under_way"));
   }
   ui_text_wipe();
   return 1;
}
#endif

static ui_action screen_settings_page(unsigned edges);

/* Settings is the page of the PSP-layout text whose rows hold Text size
 * Large (the list's 32 px pitch, the help's two lines and the footer moved
 * for it, a long value shortened): it draws inside the scope, and what any
 * other page draws with that text stays at Normal (video_vita.h). */
static ui_action screen_settings(unsigned edges)
{
#ifdef VITA
   ui_action a;
   vid_text_scope(1);
   a = screen_settings_page(edges);
   vid_text_scope(0);
   return a;
#else
   return screen_settings_page(edges);
#endif
}

static ui_action screen_settings_page(unsigned edges)
{
   int i;

   if (g_set_fresh)
   {
      g_set_fresh = 0;
      g_cursor = set_start_row();
   }
   if (set_rows[g_cursor].header || !set_row_enabled(g_cursor))
      g_cursor = set_start_row();
#ifdef VITA
   {
      const char *typed;
      (void)ra_settings_typed();
      if (ui_text_take(TXT_SHOTDIR, &typed) > 0)
         osd_toast(ui_host_shot_dir_set(typed) == 0
                   ? (typed[0] ? tr("ui.screenshots_go_there_now")
                               : tr("ui.screenshots_go_to_screenshots"))
                   : tr("toast.that_folder_can_t_be_used"));
      if (ui_text_take(TXT_FOLDER, &typed) > 0 && typed[0])
      {
         int rc = ui_host_extra_root_toggle(typed);
         if (rc == 1 || rc == 2)
         {
            osd_toast(rc == 1 ? tr("toast.folder_added_scanning") : tr("toast.folder_removed_scanning"));
            g_library_refresh = 1;
         }
         else
            osd_toast(rc == -2 ? tr("toast.eight_folders_is_the_most") :
                      rc == -3 ? tr("toast.the_folder_list_could_not_be") :
                                 tr("toast.no_folder_with_that_name_on"));
      }
      if (ui_text_take(TXT_NICK, &typed) > 0 && typed[0])
      {
         /* 15 characters: what a room's announcement carries. */
         snprintf(g_pcfg.nick, sizeof(g_pcfg.nick), "%.15s", typed);
         g_settings_dirty = 1;
         fe_evt("nick set len=%d", (int)strlen(g_pcfg.nick));
      }
      if (tch_rows(&g_cursor, &edges) || g_tch.hover_row != TCH_NONE)
         g_set_free = 1;
      if ((edges & (PSP_CTRL_UP | PSP_CTRL_DOWN)) && g_set_free)
      {
         /* The finger scrolled the cursor's row out of sight: the d-pad
          * picks up from what is on screen instead of jumping back. */
         int y = set_row_y(g_cursor) - g_set_scroll, j, k, pick = -1;
         if (y < SET_VIEW_TOP || y + FE_FONT_H > SET_VIEW_BOT)
         {
            set_order_init();
            for (j = 0; j < SET_COUNT; j++)
            {
               int ry;
               k = set_disp[j];
               ry = set_row_y(k) - g_set_scroll;
               if (set_rows[k].header || !set_row_enabled(k) ||
                   ry < SET_VIEW_TOP || ry + FE_FONT_H > SET_VIEW_BOT)
                  continue;
               pick = k;
               if (edges & PSP_CTRL_DOWN)
                  break;
            }
            if (pick >= 0)
            {
               g_cursor = pick;
               edges &= ~(unsigned)(PSP_CTRL_UP | PSP_CTRL_DOWN);
               set_touch_reset();
            }
         }
      }
      if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN))
         set_touch_reset();
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_NAME)
      {
         if (ui_text_open(TXT_NICK, tr("ui.player_name"), g_pcfg.nick, 15) != 0)
            osd_toast(tr("toast.the_keyboard_is_not_available"));
         edges &= ~PSP_CTRL_CROSS;
      }
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_SHOTDIR)
      {
         const char *d = ui_host_shot_dir();
         if (ui_text_open(TXT_SHOTDIR, tr("ui.screenshot_folder_empty_the_usual_one"),
                          d && d[0] ? d : "ux0:pictures/VitAdhoc", 63) != 0)
            osd_toast(tr("toast.the_keyboard_is_not_available"));
         edges &= ~PSP_CTRL_CROSS;
      }
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_COVERPIC)
      {
         if (g_cover_row)
            g_cover_req = 1;      /* browser_settings opens it after this frame */
         edges &= ~PSP_CTRL_CROSS;
      }
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_BUBBLE)
      {
         if (g_bubble_row)
            g_bubble_req = 1;
         edges &= ~PSP_CTRL_CROSS;
      }
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_FOLDERS)
      {
         if (ui_text_open(TXT_FOLDER, tr("ui.game_folder_to_add_or_remove"),
                          "ux0:", 63) != 0)
            osd_toast(tr("toast.the_keyboard_is_not_available"));
         edges &= ~PSP_CTRL_CROSS;
      }
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_ABOUT_UPDATE)
      {
         ui_host_update_now();
         edges &= ~PSP_CTRL_CROSS;
      }
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_RA_ACCOUNT)
      {
         ra_settings_account();
         edges &= ~PSP_CTRL_CROSS;
      }
      if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_RA_LIST)
      {
         ra_page_open();
         return screen_ra(0);       /* draw this frame as the new page */
      }
   }
#endif
   if (edges & PSP_CTRL_UP)
      set_cursor_step(-1);
   if (edges & PSP_CTRL_DOWN)
      set_cursor_step(+1);
   if (edges & PSP_CTRL_LEFT)
      settings_adjust(g_cursor, -1);
   if (edges & PSP_CTRL_RIGHT)
      settings_adjust(g_cursor, +1);
#ifdef VITA
   if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_BTNTEST)
   {
      g_bt_hold = g_bt_touch = 0;
      screen_to(SCR_BTNTEST);
      return screen_btntest(0);       /* draw this frame as the new page */
   }
#endif
   if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_CONTROLS)
   {
      screen_to(SCR_CONTROLS);
      return screen_controls(0, 0);   /* draw this frame as the new page */
   }
#ifdef VITA
   if ((edges & PSP_CTRL_CROSS) && g_ov_browse && g_cursor == SET_REFRESH)
   {
      g_library_refresh = 1;
      screen_to(SCR_MENU);
      fe_evt("library_refresh_asked");
      edges &= ~PSP_CTRL_CROSS;
   }
   if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_EXPORT)
   {
      /* the running game's save as a plain file (docs/SAVES.md) */
      char where[256], note[200];
      int rc;
      where[0] = note[0] = '\0';
      rc = ui_host_export_save(g_export_dest, where, sizeof(where), note,
                               sizeof(note));
      {
         /* a sentence too long for the strip (a long path): the file's name */
         const char *base = strrchr(where, '/');
         base = base ? base + 1 : where;
         if (note[0] && strlen(note) <= 60)
            osd_toast("%s", note);
         else if (rc == 0)
            osd_toast(tr("toast.exported_as"), base[0] ? base : tr("toast.a_plain_file"));
         else
            osd_toast(tr("toast.the_save_could_not_be_exported"));
      }
      fe_evt("export_save_row dest=%d rc=%d where=%s", g_export_dest, rc, where);
      edges &= ~PSP_CTRL_CROSS;
   }
   if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_IMPORT)
   {
      char note[200];
      int rc;
      note[0] = '\0';
      rc = ui_host_import_save(note, sizeof(note));
      if (note[0])
         osd_toast("%s", note);
      fe_evt("import_save_row rc=%d", rc);
      edges &= ~PSP_CTRL_CROSS;
   }
   if ((edges & PSP_CTRL_CROSS) && g_cursor == SET_COVERS)
   {
      artfetch_retry();
      art_dir_cache_invalidate();
      osd_toast(tr("toast.looking_again_for_missing_covers"));
      fe_evt("art_retry_asked");
      edges &= ~PSP_CTRL_CROSS;
   }
#endif
   /* Share game data / the room list: the browser's Settings loop acts on
    * the request after this frame is drawn (browser_settings). */
   if ((edges & PSP_CTRL_CROSS) && g_ov_browse &&
       (g_cursor == SET_SHARE || g_cursor == SET_JOIN ||
        g_cursor == SET_ONLINE_JOIN || g_cursor == SET_SNES_TWO))
      g_share_req = g_cursor == SET_SHARE ? 1 : g_cursor == SET_JOIN ? 2
                    : g_cursor == SET_ONLINE_JOIN ? 3 : 4;
   else if (edges & PSP_CTRL_CROSS)
      settings_adjust(g_cursor, +1);
   if (edges & PSP_CTRL_CIRCLE)
   {
      /* ADR-0071: leaving SETTINGS after changing the profile is the commit
       * point.  The main loop saves and relaunches from there — not from
       * here — so the SRAM flush, thread teardown and log close all happen
       * exactly as they do on a normal exit.  Relaunching out of the UI with
       * the io thread still holding the .sav is how a save gets truncated. */
      if (g_profile_changed) { g_profile_changed = 0;
                               return UI_ACT_RELAUNCH; }
      screen_to(SCR_MENU);
   }

   /* Scrim 200 over the frame (the browser's page, from START there): a
    * long list needs more hold-back than the menu's 170. */
   ov_backdrop(OV_SCRIM_DENSE);
   ov_head(NULL, tr("ui.settings"));
#ifdef VITA
   if (tch_scroll(&g_set_ts, &g_set_scroll,
                  set_row_bot(set_row_y(set_last_shown())) - SET_VIEW_BOT, 0,
                  SET_VIEW_TOP, VID_SCR_W, SET_VIEW_BOT - SET_VIEW_TOP))
      g_set_free = 1;
   else if (!g_set_free)
      set_scroll_follow();
#else
   set_scroll_follow();
#endif
   vid_clip(0, SET_VIEW_TOP - 2, VID_SCR_W, SET_VIEW_BOT - SET_VIEW_TOP + 4);
   for (i = 0; i < SET_COUNT; i++)
   {
      int y = set_row_y(i) - g_set_scroll;
      if (!set_row_shown(i))
         continue;                /* a browser-only row, in game */
      if (y + FE_FONT_H <= SET_VIEW_TOP - 2 || y >= SET_VIEW_BOT + 2)
         continue;                /* wholly outside the scissor */
      if (set_rows[i].header)
      {
         int lx = 20 + vid_text_w(tr(set_rows[i].label)) + FE_FONT_W;
#ifdef VITA
         if (g_pcfg.theme != 1)
         {
            /* a section: its name in sentence case, quiet, no rule */
            char t[40];
            hm_sentence(t, sizeof(t), tr(set_rows[i].label));
            if (i == SET_HDR_RA)
               snprintf(t, sizeof(t), "RetroAchievements");   /* its name */
            vs_text(VS_LABEL, 40, (float)(y * 2) - 2, t, HC_TEXT3);
            if (i == SET_HDR_VID)
            {
               char tag[16];
               /* Whose look these rows edit: the console's, or the
                * running game's own (THIS GAME > Display settings). */
               snprintf(tag, sizeof(tag), "%s",
                        g_pgame.on && g_pgame.override &&
                        pcfg_display_console() == g_pgame.console
                        ? tr("settings.value.this_game")
                        : pcfg_console_tag(pcfg_display_console()));
               hm_chip(40 + vs_text_w(VS_LABEL, t) + 12, (float)(y * 2) - 6,
                       tag, VS_ALPHA(hm_tint(pcfg_display_console(), 255),
                                     80), HC_TEXT);
            }
            continue;
         }
#endif
         vid_text(20, y, tr(set_rows[i].label), C_ACCENT);
         if (i == SET_HDR_VID)
         {
            /* Which profile these rows edit, in that console's own accent
             * -- the colour its browser badge wears. */
            char tag[12];
            int tx = 20 + vid_text_w(tr(set_rows[i].label)) + 6;
            snprintf(tag, sizeof(tag), "(%s)",
                     pcfg_console_tag(pcfg_display_console()));
            vid_text(tx, y, tag, skin_of(pcfg_display_console())->accent);
            lx = tx + vid_text_w(tag) + FE_FONT_W;
         }
         vid_rect(lx, y + FE_FONT_H / 2, 440 - lx, 1, C_ACCENT_DK, 120);
         continue;
      }
#ifdef VITA
      /* The row's box, cut to the viewport: a row half under the edge is
       * touchable only where it shows. */
      if (set_row_enabled(i))
      {
         /* 80 px of touch on a 64 px row: the hit box runs past the art
          * (neighbours overlap a little; the later row wins the overlap) */
         int ty = y - (SET_HIT_H - FE_FONT_H) / 2, th = SET_HIT_H;
         if (ty < SET_VIEW_TOP - 2) { th -= SET_VIEW_TOP - 2 - ty; ty = SET_VIEW_TOP - 2; }
         if (ty + th > SET_VIEW_BOT + 2) th = SET_VIEW_BOT + 2 - ty;
         UI_TCH_ROW(i, 0, ty, SET_BAND_W, th);
      }
#endif
      switch (i)
      {
#ifdef VITA
      case SET_NAME:
         set_item_raw(y, g_cursor == i, 1, tr(set_rows[i].label), g_pcfg.nick);
         break;
      case SET_CONN:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  conn_name(g_pcfg.net_conn));
         break;
      case SET_DELAY:
      {
         char d[16];
         if (g_pcfg.link_delay)
            snprintf(d, sizeof(d), g_pcfg.link_delay == 1 ? tr("settings.value.frame")
                     : tr("settings.value.frames"), g_pcfg.link_delay);
         else
            snprintf(d, sizeof(d), tr("settings.value.auto"));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), d);
         break;
      }
#endif
      case SET_ROOM:
      {
         char lbl[ROOM_LABEL_CAP];
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  room_label(g_pcfg.group, lbl, sizeof(lbl)));
         break;
      }
      case SET_LINKMODE:
         set_item(y, g_cursor == i, set_row_enabled(i), tr(set_rows[i].label),
                  linkmode_value());
         break;
      case SET_OSD:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             g_pcfg.osd_wireless ? tr("settings.value.shown") : tr("settings.value.hidden"));
         break;
      case SET_SHARE:
      {
         char lbl[ROOM_LABEL_CAP], v[96];   /* a translation's bytes: Japanese is 3 a character */
         snprintf(v, sizeof(v), tr("settings.value.host_saves_and_states_on"),
                  room_label(g_pcfg.group, lbl, sizeof(lbl)));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_JOIN:
#ifdef VITA
      {
         char lbl[ROOM_LABEL_CAP], v[96];
         snprintf(v, sizeof(v), tr("settings.value.the_one_on"),
                  room_label(g_pcfg.group, lbl, sizeof(lbl)));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
#else
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), NULL);
         break;
#endif
#ifdef VITA
      case SET_ONLINE_JOIN:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), tr("settings.value.type_a_room_code"));
         break;
      case SET_SNES_TWO:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), tr("settings.value.host_or_join"));
         break;
#endif
      case SET_FASTLINK:
         set_item(y, g_cursor == i, set_row_enabled(i), tr(set_rows[i].label),
                  !set_row_enabled(i) ? tr("settings.value.gba_link_cable_only")
                  : g_pcfg.fast_link ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_SCALE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             vid_scale_name(g_pcfg.scale));
         break;
      case SET_FILTER:
#ifdef VITA
         /* Never greyed: at the integer scales (2x, 3x, 4x crop) nearest,
          * bilinear and sharp all draw the same exact pixels, but "LCD grid"
          * still adds its grid, so the row always has something to choose. */
         /* Under Original: what is drawn, not Auto's stored filter. */
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             vid_filter_name(g_pcfg.quality == PCFG_QUALITY_ORIGINAL
                             ? VID_FILTER_SHARP : g_pcfg.filter));
#else
         /* 2x samples nearest whatever this says; say so. */
         set_item(y, g_cursor == i, g_pcfg.scale != VID_SCALE_INT2,
             tr(set_rows[i].label),
             g_pcfg.scale == VID_SCALE_INT2 ? "sharp (2x)"
                                            : vid_filter_name(g_pcfg.filter));
#endif
         break;
      case SET_AMBIENT:
#ifdef VITA
      {
         char v[8];
         snprintf(v, sizeof(v), "%d", g_pcfg.glow);
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.glow ? v : tr("settings.value.off"));
         break;
      }
#else
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             pcfg_ambient_name(g_pcfg.ambient));
         break;
#endif
      case SET_FFMULT:
#ifdef VITA
      {
         char v[40];
         const int snd = ff_steps[ff_step_now()].sound;
         snprintf(v, sizeof(v), "%s%s", pcfg_ff_name(),
                  snd == 2 ? tr("settings.value.normal_pitch") : snd ? tr("settings.value.with_sound") : "");
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
#else
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), pcfg_ff_name());
         break;
#endif
      case SET_FFMODE:
      {
         /* Names the button it is about, which is no longer always
          * Square; with the default binding this reads exactly as 3.0. */
         char lbl[48], b[32];
         unsigned ffb = g_pcfg.controls.bind[CTL_SC_FF];
         if (ffb == CTL_SQUARE)
            snprintf(lbl, sizeof(lbl), "%s", tr(set_rows[i].label));
         else
         {
            ctl_format(ffb, b, sizeof(b), CTL_UI_NAMES, "none");
            snprintf(lbl, sizeof(lbl), tr("settings.value.ff_button"), b);
         }
         set_item(y, g_cursor == i, 1, lbl,
             g_pcfg.ff_hold ? tr("ui.hold") : tr("ui.toggle"));
         break;
      }
#ifdef VITA
      case SET_COLOR:
         /* the NES has a television, not an LCD */
         set_item(y, g_cursor == i, set_row_enabled(i),
                  pcfg_display_console() == FE_CONSOLE_NES ? tr("settings.value.ntsc_colours")
                                                           : tr(set_rows[i].label),
                  pcfg_color_name(pcfg_display_console(), g_pcfg.color));
         break;
      case SET_SCREEN:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.screen == 1 ? tr("settings.value.oled_pch_1000")
                  : g_pcfg.screen == 2 ? tr("settings.value.lcd_pch_2000")
                  : g_pcfg.screen == 3 ? "PS TV" : tr("settings.value.auto"));
         break;
      case SET_LANGUAGE:
      {
         char v[64];
         if (g_pcfg.language == I18N_AUTO)
            snprintf(v, sizeof(v), "%s (%s)", tr("settings.value.automatic"), i18n_native[i18n_current()]);
         else
            snprintf(v, sizeof(v), "%s", i18n_native[g_pcfg.language]);
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_TEXTSIZE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.text_large ? tr("settings.value.large") : tr("settings.value.normal"));
         break;
      case SET_CONTRAST:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.contrast ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_BLEND:
      case SET_GRID:
      case SET_LCDGRID:
      case SET_CRT:
      case SET_CURVE:
      {
         char v[8];
         const int n = i == SET_BLEND ? g_pcfg.ghost
                     : i == SET_GRID ? g_pcfg.scan
                     : i == SET_CURVE ? g_pcfg.curve
                     : i == SET_CRT ? g_pcfg.crt : g_pcfg.grid;
         snprintf(v, sizeof(v), "%d", n);
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), n ? v : tr("settings.value.off"));
         break;
      }
      case SET_NESWIDE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.nes_wide == 1 ? tr("settings.value.on") : g_pcfg.nes_wide == 2 ? tr("settings.value.off") : tr("settings.value.auto"));
         break;
      case SET_NESPAL:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.nes_pal_smooth ? tr("settings.value.smooth_50_hz") : tr("settings.value.true_50_hz"));
         break;
      case SET_WSBLEND:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.ws_blend ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_WSROT:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  pcfg_ws_rotation_name(g_pgame.ws_rotation));
         break;
      case SET_WSVPLAY:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pgame.ws_vplay ? tr("settings.value.turn_the_vita") : tr("settings.value.upright"));
         break;
      case SET_WSPAL:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pgame.ws_palette ? tr("settings.value.classic_lcd_tint") : tr("settings.value.greyscale"));
         break;
      case SET_CAMERA:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  pcfg_camera_name(g_pgame.camera));
         break;
      case SET_PRINTER:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.gb_printer ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_GBTYPE:
      {
         int k = gbtype_now();
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  k == 1 ? "Game Boy" : k == 2 ? "Game Boy Color" : tr("settings.value.auto"));
         break;
      }
      case SET_EXPORT:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_export_dest ? tr("settings.value.plain_sav") : tr("settings.value.for_retroarch"));
         break;
      case SET_IMPORT:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), "");
         break;
      case SET_ABOUT_UPDATE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.update_check ? tr("settings.value.daily") : tr("settings.value.off"));
         break;
      case SET_ABOUT_CORE4:
         /* "in use", "not available" or "off" (core4_status, handoff_glue.h) */
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), ui_host_core4_status());
         break;
      case SET_OVERLAY:
      {
         char v[64];
         const char *n = ui_host_overlay_name();
         const char *own = ui_host_overlay_choice();
         if (!ui_host_overlay_on() || !strcmp(own, "off"))
            snprintf(v, sizeof(v), "%s", tr("settings.value.off"));
         else if (own[0])
            snprintf(v, sizeof(v), "%.48s", own);
         else if (n && n[0])
            snprintf(v, sizeof(v), tr("settings.value.on_2"), n);
         else
            snprintf(v, sizeof(v), tr("settings.value.on_none_in_overlays"));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_BEZELFIT:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  ui_host_bezel_fit() ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_SHOTDIR:
      {
         const char *d = ui_host_shot_dir();
         set_item_raw(y, g_cursor == i, 1, tr(set_rows[i].label),
                      d && d[0] ? d : "screenshots/");
         break;
      }
      case SET_WIDE:
         set_item(y, g_cursor == i, set_row_enabled(i), tr(set_rows[i].label),
                  pcfg_wide_modes(pcfg_display_console())
                  ? pcfg_wide_name(g_pcfg.wide) : "-");
         break;
      case SET_WFILL:
         set_item(y, g_cursor == i, set_row_enabled(i), tr(set_rows[i].label),
                  set_row_enabled(i) ? pcfg_wide_fill_name(g_pcfg.wide_fill)
                                     : "-");
         break;
      case SET_REWIND:
      {
         char d[16];
         if (!g_pcfg.rewind)
            snprintf(d, sizeof(d), "%s", tr("settings.value.off"));
         else if (g_pcfg.rewind < 60)
            snprintf(d, sizeof(d), "%d s", g_pcfg.rewind);
         else
            snprintf(d, sizeof(d), tr("settings.value.min"), g_pcfg.rewind / 60);
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), d);
         break;
      }
#endif
#ifdef VITA
   case SET_ABSWAP:
      {
         char v[40];
         snprintf(v, sizeof(v), "%s%s",
                  ui_host_ab_circle() ? tr("settings.value.circle_is_a") : tr("settings.value.cross_is_a"),
                  g_pcfg.ab_buttons < 0 ? tr("settings.value.as_the_vita") : "");
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_STICKRW:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.stick_rewind ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_TAPMENU:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.tap_menu ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_SHOTCOMBO:
      {
         char v[40];
         unsigned sb = g_pcfg.controls.bind[CTL_SC_SHOT];
         if (!sb)
            snprintf(v, sizeof(v), "%s", tr("settings.value.off"));
         else if (sb == (CTL_L | CTL_R | CTL_SELECT))
            snprintf(v, sizeof(v), tr("settings.value.on_l_r_select"));
         else
            ctl_value(sb, v, sizeof(v));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
#endif
      case SET_CONTROLS:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             ctl_is_default(&g_pcfg.controls)
                ? tr("settings.value.default") : tr("settings.value.custom"));
         break;
      case SET_THEME:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             g_pcfg.theme ? tr("settings.value.light") : tr("settings.value.dark"));
         break;
      case SET_SHELL:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
#ifdef VITA
             g_pcfg.ui_home ? tr("settings.value.home") :
#endif
             g_pcfg.ui_shell ? tr("settings.value.marquee") : tr("settings.value.shelf"));
         break;
#ifdef VITA
      case SET_PREVIEW:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             g_pcfg.previews ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_QUALITY:
      {
         /* Auto says what it is doing when the look governor eased it */
         const char *eased = g_pcfg.quality == PCFG_QUALITY_AUTO
                             ? ui_host_look_label() : NULL;
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  eased ? eased : pcfg_quality_name(g_pcfg.quality));
         break;
      }
      case SET_REFRESH:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), tr("settings.value.scan_now"));
         break;
      case SET_COVERS:
      {
         char v[80];
         int seen = 0, total = 0, have = 0;
         if (ui_cover_progress(&seen, &total, &have))
            snprintf(v, sizeof(v), tr("settings.value.checking_of_have_covers"), seen, total, have);
         else if (total)
            snprintf(v, sizeof(v), tr("settings.value.of_games_have_covers"), have, total);
         else
            snprintf(v, sizeof(v), "%s", tr("settings.value.not_checking"));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
#endif
      case SET_FPS:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             g_pcfg.show_fps ? tr("settings.value.on") : tr("settings.value.off"));
         break;
#ifdef VITA
      case SET_CPU:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             ui_host_cpu_fast() ? tr("settings.value.500_mhz_fast") : tr("settings.value.444_mhz_standard"));
         break;
      case SET_STEADY:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.steady_pacing ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_QUICK:
      {
         const int q = g_pcfg.quick_response < 0 ? app_quick_default(pcfg_display_console()) : g_pcfg.quick_response;
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  q == 0 ? tr("settings.value.off") : q == 1 ? tr("settings.value.auto") : tr("settings.value.on"));
         break;
      }
      case SET_REARTOUCH:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.rear_touch ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_REARGAME:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pgame.rear < 0 ? tr("settings.value.settings") : g_pgame.rear ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_PORT2:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pgame.nes_port2 == PCFG_PORT2_ZAPPER ? tr("settings.value.zapper")
                  : g_pgame.nes_port2 == PCFG_PORT2_PAD ? tr("settings.value.controller") : tr("settings.value.auto"));
         break;
      case SET_BTNTEST:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), "");
         break;
      case SET_GBCORE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.gb_core ? tr("settings.value.accurate") : tr("settings.value.standard"));
         break;
      case SET_GBCOREGAME:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pgame.gb_core < 0 ? tr("settings.value.settings") : g_pgame.gb_core ? tr("settings.value.accurate") : tr("settings.value.standard"));
         break;
      case SET_QUICKGAME:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pgame.quick < 0 ? tr("settings.value.settings") : g_pgame.quick == 0 ? tr("settings.value.off")
                  : g_pgame.quick == 1 ? tr("settings.value.auto") : tr("settings.value.on"));
         break;
      case SET_HANDOFF:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.smooth_handoff ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_CORE4:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.core4_off ? tr("settings.value.off") : tr("settings.value.auto"));
         break;
      case SET_SPEED:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             g_pcfg.full_speed ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_SGB:
      {
         int en = set_row_enabled(i);
         set_item(y, g_cursor == i, en, tr(set_rows[i].label),
                  !en ? tr("settings.value.gb_only") : g_pcfg.sgb_border ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      }
      case SET_RA_ACCOUNT:
      {
         char nm[64], v[80];
         int st = ra_account(nm, sizeof(nm));
         if (st == RA_ACCT_IN)
            snprintf(v, sizeof(v), "%s", nm);
         else if (st == RA_ACCT_BUSY)
            snprintf(v, sizeof(v), tr("settings.value.signing_in"));
         else
            snprintf(v, sizeof(v), tr("settings.value.sign_in"));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_RA_HARDCORE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  ra_hardcore_pref() ? tr("settings.value.on_from_the_next_game") : tr("settings.value.off"));
         break;
      case SET_RA_INDIC:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  ra_indicators_pref() ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      case SET_RA_LIST:
      {
         unsigned have = 0, total = 0;
         char v[32];
         ra_summary(&have, &total, NULL, NULL, NULL);
         snprintf(v, sizeof(v), tr("settings.value.of"), have, total);
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_COVERPIC:
         set_item(y, g_cursor == i, g_cover_row != 0, tr(set_rows[i].label),
                  g_cover_row == 2 ? tr("settings.value.your_own") :
                  g_cover_row == 1 ? tr("settings.value.automatic") : tr("settings.value.no_game"));
         set_row_trace(g_cursor == i, "cover", tr(set_rows[i].label));
         break;
      case SET_BUBBLE:
         set_item(y, g_cursor == i, g_bubble_row != 0, tr(set_rows[i].label),
                  g_bubble_row == 2 ? tr("settings.value.added") :
                  g_bubble_row == 1 ? tr("settings.value.none") : tr("settings.value.no_game"));
         set_row_trace(g_cursor == i, "bubble", tr(set_rows[i].label));
         break;
      case SET_FOLDERS:
      {
         char v[96];
         int k, n = ui_host_extra_roots();
         if (!n)
            snprintf(v, sizeof(v), tr("settings.value.only_roms"));
         else
         {
            size_t u = (size_t)snprintf(v, sizeof(v), "roms/");
            for (k = 0; k < n && u < sizeof(v); k++)
               u += (size_t)snprintf(v + u, sizeof(v) - u, ", %s",
                                     ui_host_extra_root(k));
         }
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_SYNCRA:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  ui_host_sync_ra_on() ? tr("settings.value.on") : tr("settings.value.off"));
         set_row_trace(g_cursor == i, "sync", tr(set_rows[i].label));
         break;
      case SET_NAMES:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pcfg.lib_names ? tr("settings.value.file_name") : tr("settings.value.game_title"));
         break;
      case SET_SORT:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             g_pcfg.lib_sort == 1 ? tr("settings.value.last_played_first") :
             g_pcfg.lib_sort == 2 ? tr("settings.value.most_played_first") : tr("settings.value.by_name"));
         break;
      case SET_OWN_LOOK:
      {
         char v[48];
         if (g_pgame.override)
            snprintf(v, sizeof(v), tr("settings.value.just_this_game"));
         else
            snprintf(v, sizeof(v), tr("settings.value.all_games"),
                     pcfg_console_tag(pcfg_display_console()));
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_MOTION:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  pcfg_sensor_mode_name(g_pgame.sensor_mode));
         break;
      case SET_SENS:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  pcfg_sens_name(g_pgame.sensor_sens));
         break;
      case SET_REVERSE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  g_pgame.sensor_rev ? tr("settings.value.reversed") : tr("settings.value.normal"));
         break;
      case SET_LEVEL:
         set_item(y, g_cursor == i, set_row_enabled(i), tr(set_rows[i].label),
                  g_pgame.level_set ? tr("settings.value.set") : tr("settings.value.as_held_at_the_start"));
         break;
      case SET_SUN:
      {
         char v[40];
         if (g_pgame.sunlight == PCFG_SUN_CLOCK)
            snprintf(v, sizeof(v), tr("settings.value.follows_the_clock"));
         else if (g_pgame.sunlight == 0)
            snprintf(v, sizeof(v), tr("settings.value.none_shade"));
         else
            snprintf(v, sizeof(v), tr("settings.value.of_10"), g_pgame.sunlight,
                     g_pgame.sunlight == 10 ? tr("settings.value.full_sun") : "");
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label), v);
         break;
      }
      case SET_SAVETYPE:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  pcfg_save_type_name(g_pgame.save_type));
         break;
      case SET_CLOCK:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
                  pcfg_rtc_mode_name(g_pgame.rtc_mode));
         break;
#endif
#ifdef REWIND
      case SET_REWIND:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
             g_pcfg.rewind ? tr("settings.value.on_from_the_next_game")
                           : "off");
         break;
      case SET_REWIND_MB:
      {
         /* A name, not a number of seconds: the history target is off in
          * this build (psp_rewind_product), so how far back a megabyte
          * reaches depends on the scene.  The megabytes are in the footer
          * while the cursor is here. */
         set_item(y, g_cursor == i, g_pcfg.rewind, tr(set_rows[i].label),
                  pcfg_rewind_mb_name(g_pcfg.rewind_mb));
         break;
      }
#endif
      case SET_STICK:
         set_item(y, g_cursor == i, 1, tr(set_rows[i].label),
#ifdef VITA
             g_pcfg.stick == CTL_STICK_MOVE ? "D-pad" :
             g_pcfg.stick == CTL_STICK_CUSTOM ? "Custom"
                                              : tr("settings.value.off"));
#else
             g_pcfg.stick == CTL_STICK_MOVE ? "moves (as the d-pad)" :
             g_pcfg.stick == CTL_STICK_CUSTOM ? "custom (see Button mapping)"
                                              : "off");
#endif
         break;
      case SET_GBPAL:
      {
         int gp = g_pcfg.gb_palette < fe_host_gb_palette_count()
                  ? g_pcfg.gb_palette : 0;
         int en = set_row_enabled(i);
         set_item(y, g_cursor == i, en, tr(set_rows[i].label),
             en ? fe_host_gb_palette_name(gp) : tr("settings.value.gb_gbc_only"));
         if (en)
            gbpal_swatch(440 - vid_text_w(fe_host_gb_palette_name(gp)) - 8,
                         y, gp);
         break;
      }
      }
   }
   /* The relaunch-to-apply footer went with the Media Engine row: nothing
    * sets g_profile_changed any more, so the branch could never be taken and
    * the text advertised a setting that no longer exists.  The mechanism
    * itself stays for the next setting that needs a reboot. */
   vid_clip_off();
   ov_scrollbar(470, SET_VIEW_TOP, SET_VIEW_BOT - SET_VIEW_TOP, g_set_scroll,
                SET_VIEW_BOT - SET_VIEW_TOP,
                set_row_bot(set_row_y(set_last_shown())) - SET_VIEW_TOP);
#ifdef VITA
   /* the bezel rows show it in small, on the half of the list away from
    * the cursor */
   if (g_cursor == SET_OVERLAY || g_cursor == SET_BEZELFIT)
      ui_host_overlay_preview(240 - 80,
                              set_row_y(g_cursor) - g_set_scroll <
                                 (SET_VIEW_TOP + SET_VIEW_BOT) / 2
                                 ? SET_VIEW_BOT - 94 : SET_VIEW_TOP + 3,
                              160, 91);
   set_help_draw(set_help(g_cursor));
   footer(g_cursor == SET_LEVEL
          ? tr("hint.x_set_level_now_dpad_move")
          : g_cursor == SET_EXPORT
          ? tr("hint.x_export_dpad_move_choose_o")
          : g_cursor == SET_NAME || g_cursor == SET_CONTROLS ||
            g_cursor == SET_BTNTEST || g_cursor == SET_IMPORT
          ? tr("hint.x_open_dpad_move_o_back")
          : g_cursor == SET_COVERS
          ? tr("hint.x_retry_missing_dpad_move_o")
          : g_cursor == SET_COVERPIC || g_cursor == SET_BUBBLE
          ? tr("hint.x_open_dpad_move_o_back")
          : g_cursor == SET_ABOUT_UPDATE
          ? tr("hint.x_check_now_dpad_change_o")
          : tr("hint.x_change_dpad_move_change_o"));
#else
   if (g_cursor == SET_FASTLINK)
      footer("For a strong connection. The host's setting is used.");
#ifdef REWIND
   else if (g_cursor == SET_REWIND_MB)
      /* What each length is, and what the largest needs.  Nothing is
       * refused on a PSP-1000: it gets what its memory can give. */
      footer(pcfg_rewind_mb_snap(g_pcfg.rewind_mb) == PCFG_REWIND_MB_SHORT
                ? "Short: 1 MB of history. The lightest on memory."
             : pcfg_rewind_mb_snap(g_pcfg.rewind_mb) == PCFG_REWIND_MB_MEDIUM
                ? "Medium: 2 MB of history."
                : "Long: 4 MB. Needs the extra memory of a PSP-2000, 3000 or Go.");
#endif
   else
      footer("DPAD move/change   \x81 select   \x80 back");
#endif
   return UI_ACT_NONE;
}

/* ----- controls screen (Settings > Controls) ------------------------------
 *
 * docs/CONTROL-REMAP.md.  MODEL AND VIEW ARE SEPARATE: every rule -- what an
 * action may be bound to, the conflict rule, the defaults, CONFIG.INI -- is
 * ctl_map.c, which the host test exercises.  This section only walks rows,
 * captures a press and draws, in the overlay's language (docs/UI-OVERLAY.md):
 * two labelled columns, GAME BUTTONS and SHORTCUTS, each binding a row of
 * CHIPS; the fixed chords are locked chips the cursor skips; what the page
 * has to SAY (capture, a conflict, a refusal) is a plate where the footer
 * was.
 *
 * LOCKOUT SAFETY.  Nothing on this page goes through a game binding: it is
 * driven by the fixed menu keys (d-pad, X, O, and Square/Triangle as page
 * actions), and it is opened through START+SELECT, which no binding can
 * take.  Any mapping, however wrong, can be undone from here. */

enum { CR_ACT, CR_FIXED, CR_RESET, CR_MENU, CR_TURBO };
typedef struct
{
   unsigned char kind;
   unsigned char col;      /* 0 GAME BUTTONS, 1 SHORTCUTS                   */
   signed char   act;      /* CR_ACT: the ctl_map action                    */
   const char   *label;    /* CR_FIXED / CR_RESET                           */
   const char   *chord;    /* CR_FIXED: its one locked chip, forever        */
} ctl_row;

/* In CURSOR order, which is column-major: down the game buttons, then down
 * the shortcuts -- the same sequence the single list had, so UP/DOWN walk
 * every row exactly as before (and the harness walker's arithmetic holds).
 * LEFT/RIGHT cross between the columns. */
static const ctl_row CTL_ROWS[] = {
   { CR_ACT, 0, CTL_GAME_A, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_B, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_L, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_R, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_START, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_SELECT, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_UP, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_DOWN, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_LEFT, NULL, NULL },
   { CR_ACT, 0, CTL_GAME_RIGHT, NULL, NULL },
   /* The four turbo actions have a rate and a mode each, which a chip row
    * cannot hold, and the columns are full: this row opens their own page
    * (screen_turbo), still SCR_CONTROLS. */
   { CR_TURBO, 0, -1, TR_KEY("ui.turbo_buttons"), NULL },
   { CR_ACT, 1, CTL_SC_FF, NULL, NULL },
#ifdef VITA
   { CR_ACT, 1, CTL_SC_REWIND, NULL, NULL },
#endif
   { CR_ACT, 1, CTL_SC_VIDEO, NULL, NULL },
   { CR_ACT, 1, CTL_SC_SAVE, NULL, NULL },
   { CR_ACT, 1, CTL_SC_LOAD, NULL, NULL },
   { CR_ACT, 1, CTL_SC_SHOT, NULL, NULL },
   { CR_ACT, 1, CTL_SC_PAUSE, NULL, NULL },
   { CR_ACT, 1, CTL_SC_MGIFT, NULL, NULL },
   { CR_ACT, 1, CTL_SC_CATCH, NULL, NULL },     /* bisect builds only */
#ifdef REWIND
   { CR_ACT, 1, CTL_SC_REWIND, NULL, NULL },
#endif
   /* The menu button is a TOGGLE, not a binding: START+SELECT (hold) or HOME
    * (docs/CONTROL-REMAP.md section 10).  Nothing else can ever be chosen,
    * so no value of it can lock the player out of this page. */
#ifdef VITA
   /* The Vita's PS button belongs to the system and an application cannot
    * read it, so the menu button is not a choice here: the toggle row and
    * the "Home" row are hidden, and one fixed row says how the menu opens
    * (ctl_load_ini pins menu_button to start_select). */
   { CR_FIXED, 1, -1, TR_KEY("ui.menu"), "START+SELECT" },
#else
   { CR_MENU, 1, -1, "Menu", NULL },
   /* Fixed.  Its words follow the menu row: with the menu on HOME, what a
    * player needs to read here is how to QUIT (ctl_fixed_row). */
   { CR_FIXED, 1, -1, "Home", "HOME" },
#endif
   { CR_RESET, 1, -1, TR_KEY("ui.reset_to_defaults"), NULL },
};
#define CTL_ROWS_N ((int)(sizeof(CTL_ROWS) / sizeof(CTL_ROWS[0])))

/* The two columns: x, width, title (the design's numbers). */
static const struct { int x, w; const char *title; } CTL_COLS[2] = {
   {  20, 170, TR_KEY("ui.game_buttons") },
   { 206, 254, TR_KEY("ui.shortcuts") },
};
/* Column titles at CTL_COL_Y; rows from CTL_ROW_Y0.  The design's 19 px
 * pitch fits its eight rows a column; the real table has ten (the d-pad is
 * remappable, and so is the pause screen), so the titles sit higher and the
 * pitch is whatever lands the last row's chip by CTL_LAST_Y + CHIP_H --
 * 18 px for ten rows, 19 at most, clear of the plate at 252. */
#define CTL_COL_Y   48
#define CTL_ROW_Y0  (CTL_COL_Y + 20)
#define CTL_LAST_Y  230
#define CTL_PITCH_MAX 19
/* Capture gives up after ~5 s with nothing pressed.  A press is the only
 * way to finish, because every button -- O included -- is a legal answer. */
#define CTL_CAP_TIMEOUT 300
/* The capture chip's pulse: alpha 255 -> 96 -> 255 every 48 frames. */
#define CTL_PULSE_FRAMES 48

static struct { int on, act, phase, timer; unsigned got; } g_cap;
static int  g_ctl_reset_armed;
static char g_ctl_note[112];
/* The Turbo buttons page: open, and its cell cursor (row = which turbo
 * action, col = button / rate / mode). */
static struct { int on, row, col; } g_tp;
/* A link or wireless session is up: turbo buttons do nothing (main_psp.c
 * turbo_frame), and both pages say so in the Cheats page's words. */
static int g_turbo_locked;
#define TURBO_LOCK_MSG \
   tr("ui.turbo_is_off_during_link_play")

#ifdef GPSP_PERF_RIG
/* Harness `ui_turbo_lock = 1`: the pages as a link session shows them, for a
 * screenshot (one PPSSPP cannot hold a session). */
static int g_turbo_lock_force;
void ui_turbo_lock_inject(int on) { g_turbo_lock_force = on ? 1 : 0; }
#else
#define g_turbo_lock_force 0
void ui_turbo_lock_inject(int on) { (void)on; }
#endif

void ui_set_turbo_locked(int on)
{
   g_turbo_locked = (on || g_turbo_lock_force) ? 1 : 0;
}

int ui_capturing(void)
{
   return g_cap.on;
}

static int ctl_cap_timer(void)
{
   return g_cap.on ? g_cap.timer : -1;
}

static void ctl_page_reset(void)
{
   g_cap.on = 0;
   g_ctl_reset_armed = 0;
   g_ctl_note[0] = '\0';
   g_tp.on = 0;
}

static int ctl_row_shown(int i)
{
#ifdef VITA
   /* No Mystery Gift station in this build: no shortcut for it either. */
   if (CTL_ROWS[i].kind == CR_ACT && CTL_ROWS[i].act == CTL_SC_MGIFT &&
       !ui_host_mgift_available())
      return 0;
#endif
   return CTL_ROWS[i].kind != CR_ACT || ctl_available(CTL_ROWS[i].act);
}

static int ctl_row_stop(int i)
{
   return ctl_row_shown(i) &&
          (CTL_ROWS[i].kind == CR_ACT || CTL_ROWS[i].kind == CR_RESET ||
           CTL_ROWS[i].kind == CR_MENU || CTL_ROWS[i].kind == CR_TURBO);
}

/* Index of row i within its column, counting shown rows only. */
static int ctl_row_pos(int idx)
{
   int i, n = 0;
   for (i = 0; i < idx; i++)
      if (CTL_ROWS[i].col == CTL_ROWS[idx].col && ctl_row_shown(i))
         n++;
   return n;
}

static int ctl_pitch(void)
{
   int n[2] = { 0, 0 }, i, most, p;
   for (i = 0; i < CTL_ROWS_N; i++)
      if (ctl_row_shown(i))
         n[CTL_ROWS[i].col]++;
   most = n[0] > n[1] ? n[0] : n[1];
   if (most < 2)
      return CTL_PITCH_MAX;
   p = (CTL_LAST_Y - CTL_ROW_Y0) / (most - 1);
   return p < CTL_PITCH_MAX ? p : CTL_PITCH_MAX;
}

static void ctl_cursor_step(int dir)
{
   int n = 0;
   do
      g_cursor = (g_cursor + CTL_ROWS_N + dir) % CTL_ROWS_N;
   while (!ctl_row_stop(g_cursor) && ++n < CTL_ROWS_N);
}

/* LEFT/RIGHT: the other column, same row -- or the nearest stop to it,
 * preferring the one above (the fixed rows are not stops). */
static void ctl_cursor_cross(void)
{
   int col = !CTL_ROWS[g_cursor].col, pos = ctl_row_pos(g_cursor);
   int best = -1, best_d = 1 << 20, i;
   for (i = 0; i < CTL_ROWS_N; i++)
   {
      int d;
      if (CTL_ROWS[i].col != col || !ctl_row_stop(i))
         continue;
      d = ctl_row_pos(i) - pos;
      d = d < 0 ? -2 * d : 2 * d + 1;
      if (d < best_d)
      {
         best_d = d;
         best = i;
      }
   }
   if (best >= 0)
      g_cursor = best;
}

static void ctl_value(unsigned mask, char *b, size_t n)
{
   ctl_format(mask, b, n, CTL_UI_NAMES, "none");
}

/* The button names of `mask`, in ctl_button_order() order -- the order
 * ctl_format() spells a chord in, so a chip row reads as the CONFIG.INI
 * value does. */
static int chord_parts(unsigned mask, const char **out)
{
   int i, n = 0;
   for (i = 0; i < CTL_NBUTTONS; i++)
      if (mask & ctl_button_order(i))
         out[n++] = CTL_UI_NAMES[i];
   return n;
}

/* The visible half of the conflict rule: whatever moved is said in words,
 * on the plate.  A plain rebind needs no words -- its chip shows it. */
static void ctl_note_result(int a, unsigned mask, int err, int stolen)
{
   char v[40];
   const char *lbl = tr(ctl_info(a)->label);
   ctl_value(mask, v, sizeof(v));
   if (err != CTL_OK)
      snprintf(g_ctl_note, sizeof(g_ctl_note), tr("ui.unchanged"), lbl,
               ctl_error_text(err));
   else if (stolen >= 0)
      snprintf(g_ctl_note, sizeof(g_ctl_note),
               tr("ui.was_is_now_blank_disabled"), v,
               tr(ctl_info(stolen)->label), tr(ctl_info(stolen)->label));
   else
      g_ctl_note[0] = '\0';
}

/* THE ONE-TIME NOTE.  Quick save or Quick load on a stick direction alone
 * is the player's call -- and the one binding a console tossed on a bed can
 * fire by itself.  Said once, in the owner's words, never again
 * (CONFIG.INI `stick_warned`). */
static int g_ctl_warn;
#ifdef GPSP_PERF_RIG
/* Harness `ui_ctl_warn = 1`: put the note up, for a screenshot. */
void ui_ctl_warn_inject(int on) { g_ctl_warn = on ? 1 : 0; }
#else
void ui_ctl_warn_inject(int on) { (void)on; }
#endif
/* The warning is one text (lang/en.txt ui.quick_warn); its lines break at \n. */
#define CTL_WARN_MAXL 8
static int ctl_warn_lines(const char *lines[], int len[])
{
   const char *t = tr("ui.quick_warn"), *e;
   int n = 0;
   while (*t && n < CTL_WARN_MAXL)
   {
      e = strchr(t, '\n');
      lines[n] = t;
      len[n] = e ? (int)(e - t) : (int)strlen(t);
      n++;
      t += len[n - 1] + (e ? 1 : 0);
   }
   return n;
}

static void ctl_warn_draw(void)
{
   const int lh = FE_FONT_H + 2;
   const char *wl[CTL_WARN_MAXL];
   int wn[CTL_WARN_MAXL], WN = ctl_warn_lines(wl, wn);
   const int w = 400, h = 16 + WN * lh + 10 + lh + 12;
   const int x = (VID_SCR_W - w) / 2, y = (VID_SCR_H - h) / 2;
   int i;
   vid_rect(0, 0, VID_SCR_W, VID_SCR_H, C_BG_BOT, 120);
   vid_rect(x, y, w, h, C_BG_BOT, 245);
   vid_rect(x, y, w, 1, C_ACCENT, 255);
   vid_rect(x, y + h - 1, w, 1, C_ACCENT_DK, 255);
   for (i = 0; i < WN; i++)
   {
      char one[160];
      snprintf(one, sizeof(one), "%.*s", wn[i] < 159 ? wn[i] : 159, wl[i]);
      vid_text_center(y + 16 + i * lh, one, C_ITEM);
   }
   vid_text_center(y + 16 + WN * lh + 10, tr("ui.x_ok"), C_SEL);
}

static void ctl_apply(int a, unsigned mask, const char *via)
{
   int stolen = -1, err = ctl_assign(&g_pcfg.controls, a, mask, &stolen);
   ctl_note_result(a, mask, err, stolen);
   if (err == CTL_OK)
      g_settings_dirty = 1;
   if (err == CTL_OK && (a == CTL_SC_SAVE || a == CTL_SC_LOAD) &&
       ctl_stick_only(mask) && !g_pcfg.stick_warned)
      g_ctl_warn = 1;
   FE_EVT_ONLY(via);
   fe_evt("ctl_bind key=%s mask=0x%04x err=%d stolen=%s via=%s",
          ctl_info(a)->key, mask, err,
          stolen >= 0 ? ctl_info(stolen)->key : "none", via);
}

static void ctl_capture_begin(int a)
{
   g_cap.on = 1;
   g_cap.act = a;
   g_cap.phase = 0;
   g_cap.timer = 0;
   g_cap.got = 0;
   g_ctl_note[0] = '\0';
   fe_evt("ctl_capture key=%s", ctl_info(a)->key);
}

/* One frame of capture.  Phase 0 waits for the X that opened it to come up;
 * phase 1 listens; phase 2 collects every button held until ALL are released
 * -- so a chord is captured whatever order its buttons went down in. */
static void ctl_capture_step(unsigned pad)
{
   unsigned p = pad & CTL_ALL;

   if (g_cap.phase == 0)
   {
      if (!p)
         g_cap.phase = 1;
   }
   else if (g_cap.phase == 1)
   {
      if (p)
      {
         g_cap.phase = 2;
         g_cap.got = p;
      }
   }
   else
      g_cap.got |= p;

   if (g_cap.phase == 2)
   {
      /* Refused at once rather than on release: holding START+SELECT for
       * 1.5 s is also the fixed "end the run" gesture (ADR-0057). */
      if ((g_cap.got & CTL_MENU_CHORD) == CTL_MENU_CHORD)
      {
         ctl_note_result(g_cap.act, g_cap.got, CTL_E_RESERVED, -1);
         g_cap.on = 0;
      }
      else if (!p)
      {
         ctl_apply(g_cap.act, g_cap.got, "capture");
         g_cap.on = 0;
      }
      return;
   }
   if (++g_cap.timer >= CTL_CAP_TIMEOUT)
   {
      snprintf(g_ctl_note, sizeof(g_ctl_note), tr("ui.unchanged_nothing_pressed"),
               tr(ctl_info(g_cap.act)->label));
      g_cap.on = 0;
   }
}

/* The capture chip's outline alpha this frame: a triangle wave from 255
 * down to 96 and back, starting at full.  Steady while a chord is held. */
static int ctl_pulse(void)
{
   int t = g_cap.timer % CTL_PULSE_FRAMES, half = CTL_PULSE_FRAMES / 2;
   int tri = t < half ? t * 256 / half : (CTL_PULSE_FRAMES - t) * 256 / half;
   if (g_cap.phase == 2)
      return 255;
   return 255 - ((255 - 96) * tri >> 8);
}

/* The capture plate.  Centred on the 5-second wording so the countdown's
 * digit changing cannot shift the line a pixel. */
static void ctl_capture_plate(void)
{
   const ctl_action_info *in = ctl_info(g_cap.act);
   char t[112], v[40];
   int secs = (CTL_CAP_TIMEOUT - g_cap.timer + 59) / 60;
   const char *ask = (in->flags & (CTL_F_GAME | CTL_F_TURBO))
                                              ? tr("ui.press_a_button_for")
                                              : tr("ui.press_a_button_or_combo_for");
   vid_rect(0, OV_PLATE_Y, VID_SCR_W, FTR_H, C_ACCENT, 40);
   if (g_cap.phase == 2)
   {
      ctl_value(g_cap.got, v, sizeof(v));
      snprintf(t, sizeof(t), tr("ui.let_go_to_set"), v);
      vid_text_center(OV_PLATE_Y + 2, t, C_SEL);
      return;
   }
   /* "O cancel" is not offered: O is a legal answer (A is on O by
    * default), so capture ends on any press or on the timeout. */
   snprintf(t, sizeof(t), tr("ui.cancels_in_5_s"), ask, tr(in->label));
   {
      int x = (VID_SCR_W - vid_text_w(t)) / 2;
      snprintf(t, sizeof(t), tr("ui.cancels_in_s"), ask, tr(in->label),
               secs);
      vid_text(x, OV_PLATE_Y + 2, t, C_SEL);
   }
}

/* A fixed row's label, chip and tag.  The "Home" row says what HOME does,
 * which the menu toggle changes: with the menu on HOME it becomes the row
 * that says how to QUIT, because the system's exit dialog is not on HOME in
 * game any more.  Returns the label; chip/tag may be NULL. */
static const char *ctl_fixed_row(const ctl_row *ri, const char **chip,
                                 const char **tag)
{
   int quit = g_pcfg.controls.menu_home && ri->chord &&
              strcmp(ri->chord, "HOME") == 0;
   if (chip)
      *chip = quit ? "START+SELECT" : ri->chord;
   if (tag)
      *tag = quit ? tr("ui.hold_1_5_s") : "fixed";
#ifdef VITA
   if (tag)
      *tag = tr("ui.hold_tag");   /* the one fixed row is the menu chord */
#endif
   return quit ? tr("ui.quit") : tr(ri->label);
}

/* ----- the Turbo buttons page (docs/CONTROL-REMAP.md section 13) -----------
 * Four rows, three cells each: the BUTTON (a chip, captured exactly as a
 * game button is), the RATE and the MODE.  The d-pad moves the cell cursor;
 * the page keys are the Controls page's own: X changes the cell (rebind /
 * next rate / other mode), Triangle puts it back to its default, Square
 * blanks a button, O returns to the Controls page.  It is drawn by
 * screen_controls, so capture, the plate and both ways in (in game, from the
 * browser) are the ones that page already has. */
#define TP_ROW_Y0  92
#define TP_PITCH   22
#define TP_HELP_Y  188
static const struct { int xr; const char *head; } TP_CELLS[3] = {
   { 250, TR_KEY("ui.button") }, { 350, TR_KEY("ui.rate") }, { 450, TR_KEY("ui.mode") },
};
static const char *const TP_HELP[3][2] = {
   { TR_KEY("ui.a_turbo_button_presses_a_or"),
     TR_KEY("ui.each_of_the_four_has_its") },
   { TR_KEY("ui.presses_a_second_10_15_or"),
     TR_KEY("ui.counted_in_game_frames_so_fast") },
   { TR_KEY("ui.hold_fires_for_as_long_as"),
     TR_KEY("ui.toggle_press_to_start_press_again") },
};

static int tp_bound_count(void)
{
   int i, n = 0;
   for (i = 0; i < CTL_TURBO_N; i++)
      if (g_pcfg.controls.bind[CTL_TURBO_FIRST + i])
         n++;
   return n;
}

static void tp_set(int i, int half, int toggle)
{
   ctl_map *m = &g_pcfg.controls;
   if (m->turbo_half[i] == half && m->turbo_toggle[i] == toggle)
      return;
   m->turbo_half[i] = (uint8_t)half;
   m->turbo_toggle[i] = (uint8_t)toggle;
   g_settings_dirty = 1;
   fe_evt("ctl_turbo key=%s rate=%d mode=%s",
          ctl_info(CTL_TURBO_FIRST + i)->key, ctl_turbo_rate(half),
          ctl_turbo_mode_name(toggle));
}

static ui_action screen_turbo(unsigned edges)
{
   ctl_map *m = &g_pcfg.controls;
   const char *parts[CTL_NBUTTONS];
   int i, c, a;

   if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT))
      g_ctl_note[0] = '\0';       /* read; the plate gives the footer back */
   if (edges & PSP_CTRL_UP)
      g_tp.row = (g_tp.row + CTL_TURBO_N - 1) % CTL_TURBO_N;
   if (edges & PSP_CTRL_DOWN)
      g_tp.row = (g_tp.row + 1) % CTL_TURBO_N;
   if (edges & PSP_CTRL_LEFT)
      g_tp.col = (g_tp.col + 2) % 3;
   if (edges & PSP_CTRL_RIGHT)
      g_tp.col = (g_tp.col + 1) % 3;
   if (edges & PSP_CTRL_CIRCLE)
   {
      g_tp.on = 0;                /* back to the row that opened it */
      g_ctl_note[0] = '\0';
      return screen_controls(0, 0);
   }
   i = g_tp.row;
   a = CTL_TURBO_FIRST + i;
   if (g_tp.col == 0)
   {
      if (edges & PSP_CTRL_CROSS)
         ctl_capture_begin(a);
      else if (edges & PSP_CTRL_SQUARE)
         ctl_apply(a, 0, "none");
      else if (edges & PSP_CTRL_TRIANGLE)
         ctl_apply(a, ctl_default(a), "default");
   }
   else if (g_tp.col == 1)
   {
      if (edges & PSP_CTRL_CROSS)
         tp_set(i, ctl_turbo_half_step(m->turbo_half[i], +1),
                m->turbo_toggle[i]);
      else if (edges & PSP_CTRL_TRIANGLE)
         tp_set(i, CTL_TURBO_HALF_DEF, m->turbo_toggle[i]);
   }
   else
   {
      if (edges & PSP_CTRL_CROSS)
         tp_set(i, m->turbo_half[i], !m->turbo_toggle[i]);
      else if (edges & PSP_CTRL_TRIANGLE)
         tp_set(i, m->turbo_half[i], 0);
   }

   ov_backdrop(OV_SCRIM_DENSE);
   ov_head(NULL, tr("ui.controls"));
   {
      int lx = 20 + vid_text_w(tr("ui.turbo_buttons_2")) + FE_FONT_W;
      vid_text(20, CTL_COL_Y, tr("ui.turbo_buttons_2"), C_ACCENT);
      vid_rect(lx, CTL_COL_Y + FE_FONT_H / 2, 450 - lx, 1, C_ACCENT_DK, 120);
   }
   for (c = 0; c < 3; c++)
      ov_text_right(TP_CELLS[c].xr, CTL_COL_Y + 20, tr(TP_CELLS[c].head), C_DIM);
   for (i = 0; i < CTL_TURBO_N; i++)
   {
      int y = TP_ROW_Y0 + i * TP_PITCH, sel = (i == g_tp.row);
      int cy = vid_band_y(y, CHIP_H);
      char rate[16];
      a = CTL_TURBO_FIRST + i;
      if (sel)
      {
         int by = vid_band_y(y, TP_PITCH);
         vid_rect(12, by, 446, TP_PITCH, C_ACCENT, 40);
         vid_rect(12, by, 3, TP_PITCH, C_ACCENT, 255);
      }
      vid_text(24, y, tr(ctl_info(a)->label), sel ? C_SEL : C_ITEM);
      for (c = 0; c < 3; c++)
      {
         int xr = TP_CELLS[c].xr, w, n;
         if (c == 0 && g_cap.on && g_cap.act == a)
         {
            if (g_cap.phase == 2 && g_cap.got)
               n = chord_parts(g_cap.got, parts);
            else
            {
               parts[0] = tr("ui.press");
               n = 1;
            }
            w = combo_right(xr, y, parts, n, CHIP_CAPTURE, ctl_pulse());
         }
         else if (c == 0)
         {
            n = chord_parts(m->bind[a], parts);
            w = combo_right(xr, y, parts, n,
                            g_turbo_locked ? CHIP_LOCKED : CHIP_BOUND, 255);
         }
         else
         {
            const char *v = rate;
            if (c == 1)
               snprintf(rate, sizeof(rate), tr("ui.sec"),
                        ctl_turbo_rate(m->turbo_half[i]));
            else
               v = m->turbo_toggle[i] ? tr("ui.toggle") : tr("ui.hold");
            w = chip_w(v);
            chip(xr - w, y, v, CHIP_BOUND, 255);
         }
         /* The cell the keys act on: an outline two pixels off its chip. */
         if (sel && c == g_tp.col && !g_cap.on)
            ov_outline(xr - w - 2, cy - 2, w + 4, CHIP_H + 4, C_ACCENT, 255);
      }
   }
   vid_text(24, TP_HELP_Y, tr(TP_HELP[g_tp.col][0]), C_DIM);
   vid_text(24, TP_HELP_Y + FE_FONT_H + 2, tr(TP_HELP[g_tp.col][1]), C_DIM);

   if (g_cap.on)
      ctl_capture_plate();
   else if (g_ctl_note[0])
      ov_plate(g_ctl_note);
   else if (g_turbo_locked)
      ov_plate(TURBO_LOCK_MSG);
   else if (g_tp.col == 0)
      footer(tr("hint.x_rebind_sq_none_tri_default")

);
   else
      footer(tr("hint.x_change_tri_default_o_back")
);
   return UI_ACT_NONE;
}

static ui_action screen_controls(unsigned edges, unsigned pad)
{
   const ctl_row *r;
   const char *parts[CTL_NBUTTONS];
   int i, c, pitch;

   if (g_ctl_warn)
   {
      /* The note owns the pad: X (or O) puts it away for good. */
      if (edges & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE))
      {
         g_ctl_warn = 0;
         g_pcfg.stick_warned = 1;
         g_settings_dirty = 1;
         fe_evt("ctl_stick_warned");
      }
      edges = 0;
   }
   else if (g_cap.on)
   {
      ctl_capture_step(pad);
      edges = 0;                  /* capture owns the pad this frame */
   }
#ifdef VITA
   else if (tch_rows(&g_cursor, &edges) || g_tch.hover_row != TCH_NONE)
   {
      g_ctl_reset_armed = g_ctl_reset_armed && CTL_ROWS[g_cursor].kind ==
                                               CR_RESET;
      if (g_tch.hover_row != TCH_NONE)
         g_ctl_note[0] = '\0';
   }
#endif
   if (g_tp.on && !g_ctl_warn)
      return screen_turbo(edges);
   if (!ctl_row_stop(g_cursor))
      ctl_cursor_step(+1);
   if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT))
   {
      g_ctl_reset_armed = 0;
      g_ctl_note[0] = '\0';       /* read; the plate gives the footer back */
   }
   if (edges & PSP_CTRL_UP)
      ctl_cursor_step(-1);
   if (edges & PSP_CTRL_DOWN)
      ctl_cursor_step(+1);
   if (edges & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT))
      ctl_cursor_cross();
   r = &CTL_ROWS[g_cursor];

   if (edges & PSP_CTRL_CIRCLE)
   {
      screen_to(SCR_SETTINGS);    /* saves the bindings if they changed */
      g_cursor = SET_CONTROLS;
      return screen_settings(0);
   }
   if (r->kind == CR_ACT)
   {
      if (edges & PSP_CTRL_CROSS)
         ctl_capture_begin(r->act);
      else if (edges & PSP_CTRL_SQUARE)
         ctl_apply(r->act, 0, "none");
      else if (edges & PSP_CTRL_TRIANGLE)
         ctl_apply(r->act, ctl_default(r->act), "default");
   }
   else if (r->kind == CR_MENU &&
            (edges & (PSP_CTRL_CROSS | PSP_CTRL_TRIANGLE)))
   {
      int was = g_pcfg.controls.menu_home;
      g_pcfg.controls.menu_home = (edges & PSP_CTRL_CROSS)
         ? (uint8_t)!was : (uint8_t)CTL_MENU_START_SELECT;
      if (g_pcfg.controls.menu_home != was)
         g_settings_dirty = 1;
      snprintf(g_ctl_note, sizeof(g_ctl_note), "%s",
               g_pcfg.controls.menu_home
                  ? tr("ui.in_game_home_opens_the_menu")
                  : tr("ui.start_select_hold_opens_the_menu"));
      fe_evt("ctl_menu_button value=%s",
             ctl_menu_name(g_pcfg.controls.menu_home));
   }
   else if (r->kind == CR_TURBO && (edges & PSP_CTRL_CROSS))
   {
      g_tp.on = 1;
      g_tp.row = 0;
      g_tp.col = 0;
      g_ctl_note[0] = '\0';
      fe_evt("ctl_turbo_page");
      return screen_turbo(0);
   }
   else if (r->kind == CR_RESET && (edges & PSP_CTRL_CROSS))
   {
      if (!g_ctl_reset_armed)
      {
         g_ctl_reset_armed = 1;
         snprintf(g_ctl_note, sizeof(g_ctl_note),
                  tr("ui.press_x_again_to_reset_every"));
      }
      else
      {
         ctl_reset(&g_pcfg.controls);
         g_ctl_reset_armed = 0;
         g_settings_dirty = 1;
         snprintf(g_ctl_note, sizeof(g_ctl_note),
                  tr("ui.every_control_is_back_to_its"));
         fe_evt("ctl_reset");
      }
   }

   ov_backdrop(OV_SCRIM_DENSE);
   ov_head(NULL, tr("ui.controls"));
   pitch = ctl_pitch();
   for (c = 0; c < 2; c++)
   {
      int cx = CTL_COLS[c].x, cw = CTL_COLS[c].w;
      int lx = cx + vid_text_w(tr(CTL_COLS[c].title)) + FE_FONT_W;
      vid_text(cx, CTL_COL_Y, tr(CTL_COLS[c].title), C_ACCENT);
      vid_rect(lx, CTL_COL_Y + FE_FONT_H / 2, cx + cw - 10 - lx, 1,
               C_ACCENT_DK, 120);
      for (i = 0; i < CTL_ROWS_N; i++)
      {
         const ctl_row *ri = &CTL_ROWS[i];
         int y, sel = (i == g_cursor), xr = cx + cw - 10, n, w;
         if (ri->col != c || !ctl_row_shown(i))
            continue;
         y = CTL_ROW_Y0 + ctl_row_pos(i) * pitch;
         if (sel)
         {
            int by = vid_band_y(y, pitch + 1);
            vid_rect(cx - 8, by, cw + 6, pitch + 1, C_ACCENT, 40);
            vid_rect(cx - 8, by, 3, pitch + 1, C_ACCENT, 255);
         }
#ifdef VITA
         if (ctl_row_stop(i))
            UI_TCH_ROW(i, cx - 8, vid_band_y(y, pitch + 1), cw + 6, pitch);
#endif
         vid_text(cx + 4, y,
                  ri->kind == CR_ACT ? tr(ctl_info(ri->act)->label) :
                  ri->kind == CR_FIXED ? ctl_fixed_row(ri, NULL, NULL)
                                       : tr(ri->label),
                  ri->kind == CR_FIXED ? C_DIM : (sel ? C_SEL : C_ITEM));
         switch (ri->kind)
         {
         case CR_FIXED:
         {
            const char *tag;
            ctl_fixed_row(ri, &parts[0], &tag);
            w = combo_right(xr, y, parts, 1, CHIP_LOCKED, 255);
            ov_text_right(xr - w - 8, y, tag, C_DIM);
            break;
         }
         case CR_MENU:
            parts[0] = g_pcfg.controls.menu_home ? "HOME" : "START+SELECT";
            w = combo_right(xr, y, parts, 1, CHIP_BOUND, 255);
            ov_text_right(xr - w - 8, y,
                          g_pcfg.controls.menu_home ? tr("ui.in_game") : tr("ui.hold_tag"),
                          C_DIM);
            break;
         case CR_TURBO:
         {
            /* How many are set; the page behind the row has the rest. */
            char t[20];
            n = tp_bound_count();
            snprintf(t, sizeof(t), tr("ui.set"), n);
            parts[0] = t;
            combo_right(xr, y, parts, n ? 1 : 0,
                        g_turbo_locked ? CHIP_LOCKED : CHIP_BOUND, 255);
            break;
         }
         case CR_ACT:
            if (g_cap.on && g_cap.act == ri->act)
            {
               if (g_cap.phase == 2 && g_cap.got)
                  n = chord_parts(g_cap.got, parts);
               else
               {
                  parts[0] = tr("ui.press");
                  n = 1;
               }
               combo_right(xr, y, parts, n, CHIP_CAPTURE, ctl_pulse());
            }
            else
            {
               n = chord_parts(g_pcfg.controls.bind[ri->act], parts);
               combo_right(xr, y, parts, n, CHIP_BOUND, 255);
            }
            break;
         default:
            break;
         }
      }
   }
   /* An empty chip is never ambiguous: "blank = disabled" is in every
    * footer, and the plates say why a chip just went blank. */
   if (g_ctl_warn)
      ctl_warn_draw();            /* its own OK: no footer under it */
   else if (g_cap.on)
      ctl_capture_plate();
   else if (g_ctl_note[0])
      ov_plate(g_ctl_note);
   else if (r->kind == CR_TURBO && g_turbo_locked)
      ov_plate(TURBO_LOCK_MSG);
   else if (r->kind == CR_TURBO)
      footer(tr("hint.x_open_o_back_auto_fire")
);
   else if (r->kind == CR_RESET)
      footer(tr("hint.x_reset_o_back_blank_disabled"));
   else if (r->kind == CR_MENU)
      footer(tr("hint.x_change_tri_default_o_back")
);
   else
      footer(tr("hint.x_rebind_sq_none_tri_default")

);
   return UI_ACT_NONE;
}

/* ----- wireless screens --------------------------------------------------- */
/* docs/GBA-LINK-UI.md (the design: builds/linkmode-mockups).  Three games,
 * three menus, one layout: the Host row's value is the mode it will use,
 * and the two explainer lines name the game and say the one thing the
 * player must know.  Only a game that links both ways asks (SCR_HOST). */

#ifndef VITA
enum { WL_HOST, WL_SCAN, WL_JOINCODE, WL_MGIFT, WL_FAST, WL_BACK, WL_COUNT };
enum { WLS_DISCONNECT, WLS_BACK, WLS_COUNT };
#endif

/* One wireless-family row: 22 px pitch from y=120, the band 300 wide,
 * the value right-aligned at its end. */
#define WL_ROW_Y0 120
#define WL_STATUS_ROW_Y0 136     /* hosting / linked: under three lines  */
static void wl_row_at_w(int y, int w, int sel, int enabled, const char *label,
                        const char *value)
{
   if (sel)
      ov_band(y, w, 24);
   vid_text(18, y, label, enabled ? (sel ? C_SEL : C_ITEM) : C_DIM);
   if (value)
      ov_text_right(w, y, value, enabled ? C_ACCENT_DK : C_DIM);
}

#ifndef VITA      /* the Vita's pages use vw_row */
static void wl_row_at(int y, int sel, int enabled, const char *label,
                      const char *value)
{
   wl_row_at_w(y, 300, sel, enabled, label, value);
}

static void wl_row(int i, int sel, const char *label, const char *value)
{
   wl_row_at(WL_ROW_Y0 + i * 22, sel, 1, label, value);
}
#endif

#ifndef VITA
/* The Wireless screen's rows for this console: GB/GBC has no Mystery Gift
 * (a GBA cartridge feature).  Returns the count; ids[] gets WL_* in order. */
static int wl_rows(int ids[WL_COUNT])
{
   int n = 0;
   ids[n++] = WL_HOST;
   ids[n++] = WL_SCAN;
   ids[n++] = WL_JOINCODE;
   if (g_pcfg.console == FE_CONSOLE_GBA)
      ids[n++] = WL_MGIFT;
   /* Fast link: GBA only (it does nothing for the GB link), and above Back
    * only, so Host / Join keep the rows the rig's menu scripts count. */
   if (g_pcfg.console == FE_CONSOLE_GBA)
      ids[n++] = WL_FAST;
   ids[n++] = WL_BACK;
   return n;
}
#endif

/* A sentence with one %s for a game's name (lang/en.txt), the name clipped so
 * the line fits `px`. */
static void wl_line_name(char *out, size_t cap, const char *fmt,
                         const char *name, int px)
{
   char nm[64], pre[160], suf[160];
   const char *at = strstr(fmt, "%s");
   int room;
   snprintf(pre, sizeof(pre), "%.*s", at ? (int)(at - fmt) : 0, fmt);
   snprintf(suf, sizeof(suf), "%s", at ? at + 2 : "");
   room = px - vid_text_w(pre) - vid_text_w(suf);
   snprintf(nm, sizeof(nm), "%s", name && name[0] ? name : tr("ui.this_game"));
   if (room < 40)
      room = 40;
   clip_title(nm, room);
   snprintf(out, cap, "%s%s%s", pre, nm, suf);
}

#ifndef VITA   /* ---- the PSP's Wireless screens, down to screen_host ---- */
/* The two explainer lines and the Host row's value, by what Host will do. */
static void wl_explain(char *l1, size_t c1, char *l2, size_t c2,
                       const char **host_value)
{
   int ov = fe_linkmode_get(&g_lm, g_game_key);
   if (g_pcfg.console != FE_CONSOLE_GBA)
   {
      wl_line_name(l1, c1, "Link Cable game. The other Vita needs ",
                   own_game_name(), ",", 436);
      snprintf(l2, c2, "or receives it over the link.");
      *host_value = "Link Cable";
      return;
   }
   switch (ui_host_mode())
   {
   case UI_HOST_CABLE:
      wl_line_name(l1, c1, "Link Cable game: both Vitas need ",
                   own_game_name(), " open.", 436);
      snprintf(l2, c2, "%s", ov == FE_LM_CABLE
               ? "Link mode: Link Cable (set in Settings).  2 players."
               : "This game has no Wireless Adapter mode.  2 players.");
      *host_value = "Link Cable";
      break;
   case UI_HOST_ASK:
      snprintf(l1, c1, "This game links two ways. The host chooses; Join follows."
);
      snprintf(l2, c2, "Both Vitas must be in the same room.");
      *host_value = "Link Cable / Wireless Adapter";
      break;
   default:
      snprintf(l1, c1, "Wireless Adapter game. Both Vitas need the same room."
);
      snprintf(l2, c2, "%s", ov == FE_LM_ADAPTER
               ? "Link mode: Wireless Adapter (set in Settings)."
               : "The game decides who plays with whom.");
      *host_value = "Wireless Adapter";
      break;
   }
}

/* Join room N (the Settings room).  A game that can only enter one kind of
 * room joins that room's exact name; a game that can enter both (and every
 * GB/GBC console, whose host's name carries ITS cartridge) scans first --
 * screen_scan with g_scan_room set, which ends in scan_resolve_room: one
 * found = join it, both = ask (owner, 2026-10-03), none = not found. */
static int g_scan_room = -1;

static ui_action wl_join_room(void)
{
   char grp[9];
   int nn = room_number(g_pcfg.group), cab = join_can_cable(),
       ada = join_can_adapter(), gba = g_pcfg.console == FE_CONSOLE_GBA;
   if (nn < 0)
   {
      /* a hand-edited group: join it verbatim, as 3.1 did */
      snprintf(g_join_group, sizeof(g_join_group), "%s", g_pcfg.group);
      screen_to(SCR_MENU);
      return UI_ACT_NET_JOIN;
   }
   if (gba && cab != ada)
   {
      char code[5];
      room_code_gba(g_game_code, code);
      room_make(cab ? ROOM_CABLE_GBA : ROOM_ADAPTER, nn, code, grp,
                sizeof(grp));
      snprintf(g_join_group, sizeof(g_join_group), "%s", grp);
      screen_to(SCR_MENU);
      return UI_ACT_NET_JOIN;
   }
   g_scan_count = -1;
   screen_to(SCR_SCAN);
   g_scan_room = nn;
   return UI_ACT_NONE;
}

/* The scan Join room N asked for is in: decide (see wl_join_room). */
static ui_action scan_resolve_room(int nn, int n)
{
   char found_c[9] = "", found_a[9] = "", lbl[ROOM_LABEL_CAP];
   int i, cab = join_can_cable(), ada = join_can_adapter(),
       gba = g_pcfg.console == FE_CONSOLE_GBA;
   room_label(g_pcfg.group, lbl, sizeof(lbl));
   for (i = 0; i < n; i++)
   {
      char code[5];
      int num, k = room_parse(g_scan_groups[i], &num, code);
      if (num != nn)
         continue;
      if (gba && k == ROOM_CABLE_GBA && cab && !strcmp(code, g_game_code))
         snprintf(found_c, sizeof(found_c), "%.8s", g_scan_groups[i]);
      else if (gba && k == ROOM_ADAPTER && ada)
         snprintf(found_a, sizeof(found_a), "%.8s", g_scan_groups[i]);
      else if (!gba && k == ROOM_CABLE_GB && !found_c[0])
         snprintf(found_c, sizeof(found_c), "%.8s", g_scan_groups[i]);
      else if (!gba && k == ROOM_ADAPTER)
         snprintf(found_a, sizeof(found_a), "%.8s", g_scan_groups[i]);
   }
   /* GB/GBC: a GB room wins; an older build's GPSPnn is tried after. */
   if (!gba && found_c[0])
      found_a[0] = '\0';
   fe_evt("wl_join_room room=%d scan=%d cable=%s adapter=%s", nn, n,
          found_c[0] ? found_c : "-", found_a[0] ? found_a : "-");
   if (found_c[0] && found_a[0])
   {
      snprintf(g_ask_group[0], sizeof(g_ask_group[0]), "%s", found_c);
      snprintf(g_ask_group[1], sizeof(g_ask_group[1]), "%s", found_a);
      screen_to(SCR_JOINASK);
      return UI_ACT_NONE;
   }
   if (!found_c[0] && !found_a[0])
   {
      osd_toast("%s not found - is the host still there?", lbl);
      screen_to(SCR_WIRELESS);
      g_cursor = WL_JOINCODE;
      return UI_ACT_NONE;
   }
   snprintf(g_join_group, sizeof(g_join_group), "%s",
            found_c[0] ? found_c : found_a);
   screen_to(SCR_MENU);
   return UI_ACT_NET_JOIN;
}

/* Wireless while a session is up (or a cable host waits): the status where
 * the explainer sits, then Stop hosting / Disconnect and Back. */
static ui_action wl_session(unsigned edges, const char *session_info)
{
   int hosting = g_link.state == UI_LINK_HOSTING;
   char l2[96], l3[96];
   if (edges & PSP_CTRL_UP)
      g_cursor = (g_cursor + WLS_COUNT - 1) % WLS_COUNT;
   if (edges & PSP_CTRL_DOWN)
      g_cursor = (g_cursor + 1) % WLS_COUNT;
   if (edges & PSP_CTRL_CIRCLE)
      screen_to(SCR_MENU);
   if (edges & PSP_CTRL_CROSS)
   {
      screen_to(SCR_MENU);
      if (g_cursor == WLS_DISCONNECT)
         return UI_ACT_NET_DISCONNECT;
   }
   l2[0] = l3[0] = '\0';
   if (hosting)
   {
      snprintf(l2, sizeof(l2), "Hosting %s by Link Cable. Waiting for the other Vita."
, g_link.room);
      wl_line_name(l3, sizeof(l3), "They open ", own_game_name(),
                   ", then Wireless > Join.", 436);
   }
   else if (g_link.state == UI_LINK_LINKED && g_link.cable)
   {
      if (g_link.player)
         snprintf(l2, sizeof(l2), "Link Cable, %s, Player %d.", g_link.room,
                  g_link.player);
      else
         snprintf(l2, sizeof(l2), "Link Cable, %s.", g_link.room);
      snprintf(l3, sizeof(l3), "The other Vita is linked. Only buttons cross the air."
);
   }
   else if (g_link.state == UI_LINK_LINKED)
   {
      if (g_link.player == 1)
      {
         snprintf(l2, sizeof(l2), "Hosting %s by Wireless Adapter.",
                  g_link.room);
         snprintf(l3, sizeof(l3), "The game decides who plays with whom.");
      }
      else
      {
         snprintf(l2, sizeof(l2), "Wireless Adapter, %s.", g_link.room);
         snprintf(l3, sizeof(l3), "The other Vita is in the room.");
      }
   }
   else
      snprintf(l2, sizeof(l2), "%s",
               session_info && session_info[0] ? session_info
                                               : "session active");
   ov_backdrop(OV_SCRIM);
   ov_head(NULL, "WIRELESS");
   vid_text(22, 72, "Status", C_DIM);
   vid_text(22, 72 + FE_FONT_H + 2, l2, C_VALUE);
   if (l3[0])
      vid_text(22, 72 + 2 * (FE_FONT_H + 2), l3, C_DIM);
   wl_row_at(WL_STATUS_ROW_Y0, g_cursor == WLS_DISCONNECT, 1,
             hosting ? "Stop hosting" : "Disconnect", NULL);
   wl_row_at(WL_STATUS_ROW_Y0 + 22, g_cursor == WLS_BACK, 1, "Back", NULL);
   /* Fast link as THIS session runs it, greyed: it cannot change now, and
    * for a guest it is the host's choice, not this console's setting. */
   if (g_link.state == UI_LINK_LINKED && g_link.cable && g_link.fast >= 0)
      wl_row_at(WL_STATUS_ROW_Y0 + 44, 0, 0, "Fast link",
                g_link.fast_src == FE_GBLINK_FL_HOST
                   ? (g_link.fast ? "on (host)" : "off (host)")
                : g_link.fast_src == FE_GBLINK_FL_OLD_PEER
                   ? "off (other PSP: older version)"
                   : (g_link.fast ? tr("settings.value.on") : tr("settings.value.off")));
   footer("\x81 select   \x80 back");
   return UI_ACT_NONE;
}

static ui_action screen_wireless(unsigned edges, int session_active,
                                 const char *session_info)
{
   int ids[WL_COUNT], n = wl_rows(ids), i, id;
   char l1[96], l2[96], lbl[ROOM_LABEL_CAP];
   const char *host_value = NULL;

   if (session_active || g_link.state != UI_LINK_OFF)
      return wl_session(edges, session_info);

   if (g_cursor >= n)
      g_cursor = 0;
   if (edges & PSP_CTRL_UP)
      g_cursor = (g_cursor + n - 1) % n;
   if (edges & PSP_CTRL_DOWN)
      g_cursor = (g_cursor + 1) % n;
   id = ids[g_cursor];
   if (id == WL_JOINCODE)
   {
      if (edges & PSP_CTRL_LEFT)
         settings_adjust(SET_ROOM, -1);
      if (edges & PSP_CTRL_RIGHT)
         settings_adjust(SET_ROOM, +1);
   }
   /* Fast link: left / right / X all flip it; greyed (and inert) for a game
    * that only links by Wireless Adapter. */
   if (id == WL_FAST && ui_host_mode() != UI_HOST_ADAPTER &&
       (edges & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT | PSP_CTRL_CROSS)))
      settings_adjust(SET_FASTLINK, +1);
   if (edges & PSP_CTRL_CIRCLE)
      screen_to(SCR_MENU);
   if (edges & PSP_CTRL_CROSS)
   {
      switch (id)
      {
      case WL_HOST:
         if (ui_host_mode() == UI_HOST_ASK)
         {
            screen_to(SCR_HOST);
            return UI_ACT_NONE;
         }
         g_host_cable = ui_host_mode() == UI_HOST_CABLE;
         snprintf(g_join_group, sizeof(g_join_group), "%s", g_pcfg.group);
         screen_to(SCR_MENU);
         return UI_ACT_NET_HOST;
      case WL_SCAN:
         g_scan_count = -1;
         g_scan_room = -1;
         screen_to(SCR_SCAN);
         return UI_ACT_NONE;
      case WL_JOINCODE:
         return wl_join_room();
      case WL_MGIFT:
         /* Navigate only.  The Mystery Gift screen starts the radio, because
          * the player has to pick WHICH saved network to join first -- see the
          * comment on MGF_NET. */
         screen_to(SCR_MGIFT);
         return UI_ACT_NONE;
      case WL_BACK:
         screen_to(SCR_MENU);
         return UI_ACT_NONE;
      }
   }

   wl_explain(l1, sizeof(l1), l2, sizeof(l2), &host_value);
   if (id == WL_FAST)
   {
      /* the two lines under the title explain the highlighted row */
      snprintf(l1, sizeof(l1), "%s", FASTLINK_HINT1);
      snprintf(l2, sizeof(l2), "%s", FASTLINK_HINT2);
   }
   ov_backdrop(OV_SCRIM);
   ov_head(NULL, "WIRELESS");
   vid_text(22, 72, l1, C_DIM);
   vid_text(22, 72 + FE_FONT_H + 2, l2, C_DIM);
   for (i = 0; i < n; i++)
   {
      switch (ids[i])
      {
      case WL_HOST:
         wl_row(i, g_cursor == i, "Host", host_value);
         break;
      case WL_SCAN:
         wl_row(i, g_cursor == i, "Join: scan for rooms", NULL);
         break;
      case WL_JOINCODE:
         wl_row(i, g_cursor == i, "Join room",
                room_label(g_pcfg.group, lbl, sizeof(lbl)));
         break;
      case WL_MGIFT:
         wl_row(i, g_cursor == i, "Mystery Gift", "phone");
         break;
      case WL_FAST:
         if (ui_host_mode() == UI_HOST_ADAPTER)
            wl_row_at(WL_ROW_Y0 + i * 22, g_cursor == i, 0, "Fast link",
                      "Link Cable only");
         else
            wl_row(i, g_cursor == i, "Fast link",
                   g_pcfg.fast_link ? tr("settings.value.on") : tr("settings.value.off"));
         break;
      default:
         wl_row(i, g_cursor == i, "Back", NULL);
         break;
      }
   }
   if (id == WL_FAST)
      footer("DPAD change   \x80 back");
   else
      footer("\x81 select   DPAD change room   \x80 back");
   return UI_ACT_NONE;
}

#else  /* VITA */
static ui_action play_host_go(int cable);   /* vita/ui_vita_play.h */
#endif /* !VITA */

/* HOST, for a game that links both ways: the one question, asked once. */
static ui_action screen_host(unsigned edges)
{
   enum { HC_CABLE, HC_ADAPTER, HC_BACK, HC_COUNT };
#ifdef VITA
   (void)tch_rows(&g_cursor, &edges);
#endif
   if (edges & PSP_CTRL_UP)
      g_cursor = (g_cursor + HC_COUNT - 1) % HC_COUNT;
   if (edges & PSP_CTRL_DOWN)
      g_cursor = (g_cursor + 1) % HC_COUNT;
   if (edges & PSP_CTRL_CIRCLE)
   {
      screen_to(SCR_WIRELESS);
      return UI_ACT_NONE;
   }
   if (edges & PSP_CTRL_CROSS)
   {
      if (g_cursor == HC_BACK)
      {
         screen_to(SCR_WIRELESS);
         return UI_ACT_NONE;
      }
#ifdef VITA
      /* Ad hoc explains the system's screen first; otherwise the room
       * opens and the menu stays on its waiting page. */
      return play_host_go(g_cursor == HC_CABLE);
#else
      g_host_cable = g_cursor == HC_CABLE;
      snprintf(g_join_group, sizeof(g_join_group), "%s", g_pcfg.group);
      screen_to(SCR_MENU);
      return UI_ACT_NET_HOST;
#endif
   }
   ov_backdrop(OV_SCRIM);
   ov_head(g_ov_title, tr("ui.host_title"));
   vid_text(22, 72, tr("ui.how_will_the_other_vita_connect"), C_ITEM);
   /* 460 wide, not the Wireless rows' 300: "Wireless Adapter" and its note
    * do not both fit in 300 px (the design's own render overlapped them). */
   wl_row_at_w(104, 460, g_cursor == HC_CABLE, 1, tr("ui.link_cable"),
               tr("ui.both_vitas_need_this_game"));
   wl_row_at_w(126, 460, g_cursor == HC_ADAPTER, 1, tr("ui.wireless_adapter"),
               tr("ui.the_game_s_wireless_mode"));
   wl_row_at_w(148, 460, g_cursor == HC_BACK, 1, tr("ui.back"), NULL);
   UI_TCH_BAND(HC_CABLE, 104, 460);
   UI_TCH_BAND(HC_ADAPTER, 126, 460);
   UI_TCH_BAND(HC_BACK, 148, 460);
   footer(tr("hint.x_host_o_back"));
   return UI_ACT_NONE;
}

#ifndef VITA
/* Join room N found BOTH a Link Cable and a Wireless Adapter Room N: ask
 * (owner, 2026-10-03). */
static ui_action screen_joinask(unsigned edges)
{
   enum { JA_CABLE, JA_ADAPTER, JA_BACK, JA_COUNT };
   char lbl[ROOM_LABEL_CAP], q[64];
   if (edges & PSP_CTRL_UP)
      g_cursor = (g_cursor + JA_COUNT - 1) % JA_COUNT;
   if (edges & PSP_CTRL_DOWN)
      g_cursor = (g_cursor + 1) % JA_COUNT;
   if (edges & PSP_CTRL_CIRCLE)
   {
      screen_to(SCR_WIRELESS);
      return UI_ACT_NONE;
   }
   if (edges & PSP_CTRL_CROSS)
   {
      if (g_cursor == JA_BACK)
      {
         screen_to(SCR_WIRELESS);
         return UI_ACT_NONE;
      }
      snprintf(g_join_group, sizeof(g_join_group), "%s",
               g_ask_group[g_cursor == JA_CABLE ? 0 : 1]);
      screen_to(SCR_MENU);
      return UI_ACT_NET_JOIN;
   }
   room_label(g_ask_group[0], lbl, sizeof(lbl));
   snprintf(q, sizeof(q), "%s is open two ways. Which one?", lbl);
   ov_backdrop(OV_SCRIM);
   ov_head(g_ov_title, "JOIN");
   vid_text(22, 72, q, C_ITEM);
   wl_row_at_w(104, 460, g_cursor == JA_CABLE, 1, "Link Cable",
               own_game_name());
   wl_row_at_w(126, 460, g_cursor == JA_ADAPTER, 1, "Wireless Adapter",
               "the game's wireless mode");
   wl_row_at_w(148, 460, g_cursor == JA_BACK, 1, "Back", NULL);
   footer("\x81 join   \x80 back");
   return UI_ACT_NONE;
}
#endif /* !VITA */

/* ----- Mystery Gift ------------------------------------------------------
 *
 * A separate screen from the wireless one because it is a separate radio mode
 * with a separate failure surface (no stored network profile, wrong hotspot,
 * WLAN switch off) and because the transfer has PROGRESS worth watching.  The
 * two status lines are built by the frontend (mgift_ui_line1/2) so nothing
 * about the wire protocol leaks into the menu code.
 */
/* WHY THERE IS A NETWORK ROW HERE.
 *
 * sceNetApctlConnect() takes a STORED profile index -- one of the connections
 * set up once in XMB Settings > Network Settings.  It does not scan and it does
 * not prompt.  So the player does NOT have to leave the emulator or reconnect
 * anything: we associate on demand, mid-game, when they start Mystery Gift.
 * But "the first profile that exists" is the wrong guess the moment somebody
 * has their home Wi-Fi saved as profile 1 and the phone hotspot as profile 2 --
 * we would join the house and then wait forever for a phone that is not on it.
 * Hence: pick the profile, by name, before starting. */
enum { MGF_NET, MGF_START, MGF_BACK, MGF_COUNT };

/* 0 = AUTOMATIC: select/create the open Mystery Gift hotspot profile.
 * A nonzero selection overrides this with a saved PSP connection. */
static int g_mg_conf;

int ui_mgift_conf(void) { return g_mg_conf; }

#ifndef VITA   /* the Vita's: vita/ui_vita_play.h */
static ui_action screen_mgift(unsigned edges)
{
   const char *l1 = mgift_ui_line1();
   const char *l2 = mgift_ui_line2();
   int  running   = mgift_ui_active();
   int  nconf     = mgnet_config_count();
   static char cname[36];

#ifdef VITA
   (void)tch_rows(&g_cursor, &edges);
#endif
   if (edges & PSP_CTRL_UP)
      g_cursor = (g_cursor + MGF_COUNT - 1) % MGF_COUNT;
   if (edges & PSP_CTRL_DOWN)
      g_cursor = (g_cursor + 1) % MGF_COUNT;

   /* The profile can only be changed while stopped -- changing it under a live
    * association would mean tearing the radio down mid-transfer. */
   if (!running && g_cursor == MGF_NET)
   {
      /* 0..nconf, wrapping: 0 is Automatic and is always offered, even when the
       * console has no saved connections at all -- which is exactly the case
       * Automatic exists for. */
      if (edges & PSP_CTRL_LEFT)
         g_mg_conf = (g_mg_conf <= 0) ? nconf : g_mg_conf - 1;
      if (edges & PSP_CTRL_RIGHT)
         g_mg_conf = (g_mg_conf >= nconf) ? 0 : g_mg_conf + 1;
   }

   /* O backs out but deliberately does NOT stop the listener: a gift can be
    * arriving, and the player may well want to watch the game while it does.
    * Stopping is an explicit choice, or happens on its own when the session
    * ends. */
   if (edges & PSP_CTRL_CIRCLE)
      screen_to(SCR_WIRELESS);
   if (edges & PSP_CTRL_CROSS)
   {
      if (g_cursor == MGF_START)
      {
         /* Starting blocks for seconds while the radio associates, so leave the
          * menu open: the frontend draws its own progress frame and this screen
          * narrates the result when we come back to it. */
         return running ? UI_ACT_NET_MGIFT_STOP : UI_ACT_NET_MGIFT;
      }
      if (g_cursor == MGF_BACK)
         screen_to(SCR_WIRELESS);
   }

   ov_backdrop(OV_SCRIM);
   ov_head(NULL, "MYSTERY GIFT");
   ov_status_right(running ? "LISTENING" : "OFF");
   /* The station's two lines where the wireless explainer sits. */
   vid_text(22, 72, l1 && l1[0] ? l1 : "Station not started", C_VALUE);
   if (l2 && l2[0])
      vid_text(22, 72 + FE_FONT_H + 2, l2, C_ITEM);

   /* WHAT TO SET THE PHONE TO.  The connection profile is made for us, so the
    * only thing the player has to get right is the hotspot itself -- and the
    * one place they will be looking when it does not connect is this screen.
    * Spelling it out here beats a README they do not have on them. */
   if (!running)
   {
#ifdef VITA
      /* The Vita has no connection profile an application can create or
       * pick: the player joins the hotspot in the system's own Settings,
       * and the listener uses whatever Wi-Fi the console is on. */
      vid_text(22, 196, "Phone hotspot:  Mystery Gift   (open, 2.4 GHz)",
               C_DIM);
      vid_text(22, 196 + FE_FONT_H + 2, "Join it first in the Vita's Settings > Network."
, C_DIM);
#else
      vid_text(22, 196, "Phone: Mobile Hotspot named  Mystery Gift", C_DIM);
      vid_text(22, 196 + FE_FONT_H + 2, "Security: Open    Band: 2.4 GHz",
               C_DIM);
#endif
   }

   /* Name the profile, so "which network is this going to join" is answered on
    * screen instead of guessed.  No profiles at all is the one failure worth
    * spelling out in full -- it is a trip to XMB, not a retry. */
#ifdef VITA
   /* One network: the one the console is on (see the hotspot lines above). */
   g_mg_conf = 0;
   snprintf(cname, sizeof(cname), "the Vita's Wi-Fi");
#else
   if (g_mg_conf == 0)
      snprintf(cname, sizeof(cname), "Automatic (Mystery Gift)");
   else if (mgnet_config_name(g_mg_conf, cname, sizeof(cname)) != 0 || !cname[0])
      snprintf(cname, sizeof(cname), "connection %d", g_mg_conf);
#endif

   wl_row_at(WL_ROW_Y0, g_cursor == MGF_NET, !running, "Network", cname);
   wl_row(1, g_cursor == MGF_START,
          running ? "Stop listening" : "Start listening", NULL);
   wl_row(2, g_cursor == MGF_BACK, "Back", NULL);
   UI_TCH_BAND(MGF_NET, WL_ROW_Y0, 300);
   UI_TCH_BAND(MGF_START, WL_ROW_Y0 + 22, 300);
   UI_TCH_BAND(MGF_BACK, WL_ROW_Y0 + 44, 300);

   if (running)
      footer("\x81 select   \x80 back (keeps listening)");
   else if (g_mg_conf == 0)
      footer("SELECT+DOWN toggles in game.  \x81 start   \x80 back"
);
   else
      footer("DPAD pick network   \x81 start   \x80 back"
);
   return UI_ACT_NONE;
}

#endif /* !VITA */

#ifndef VITA   /* ---- the PSP's blocking scan list (the Vita: SCR_JOIN) ---- */
/* The scan list: three columns, room / mode / game (docs/GBA-LINK-UI.md).
 * A row this game can join is lit; the others are dimmed but still listed,
 * so "my friend's room is there, why can't I join" is answered on the spot:
 * X on a dimmed row puts the reason on a plate where the footer was, and
 * the next d-pad press clears it.  Join room N comes through here too when
 * it must look first (g_scan_room). */
#define SCAN_X_MODE  96
#define SCAN_X_TITLE 226
#define SCAN_X_END   456

/* Harness `ui_scan_fake = GPSP07,GC07BPEE,...`: the scan answers with these
 * group names instead of the radio, so every scan-list state of the design
 * can be photographed on one console (docs/GBA-LINK-UI.md).  "-" = none. */
static char g_scan_fake[96];
void ui_scan_fake_set(const char *csv)
{
   snprintf(g_scan_fake, sizeof(g_scan_fake), "%s", csv ? csv : "");
}

static int scan_fake_fill(void)
{
   const char *p = g_scan_fake;
   int n = 0;
   if (!strcmp(g_scan_fake, "-"))
      return 0;
   while (*p && n < 8)
   {
      int k = 0;
      while (*p && *p != ',' && k < 8)
         g_scan_groups[n][k++] = *p++;
      g_scan_groups[n][k] = '\0';
      while (*p && *p != ',')
         p++;
      if (*p == ',')
         p++;
      if (k)
         n++;
   }
   return n;
}

static ui_action screen_scan(unsigned edges)
{
   int rows = (g_scan_count > 0 ? g_scan_count : 0) + 1;
   int i;

   if (g_scan_count < 0)
   {
      /* Draw one "scanning" frame; the blocking scan runs on the NEXT
       * frame so the message is visible during the wait. */
      static int drew_notice;
      ov_backdrop(OV_SCRIM);
      ov_head(NULL, "WIRELESS");
      ov_status_right("SCANNING");
      if (g_scan_room >= 0)
      {
         char lbl[ROOM_LABEL_CAP], t[48];
         snprintf(t, sizeof(t), "Looking for %s (10 s)...",
                  room_label(g_pcfg.group, lbl, sizeof(lbl)));
         vid_text(22, 72, t, C_ITEM);
      }
      else
         vid_text(22, 72, "Searching for rooms (10 s)...", C_ITEM);
      vid_rect(22, 72 + FE_FONT_H + 8, 200, 3, C_ACCENT_DK, 200);
      if (drew_notice)
      {
         int n = g_scan_fake[0] ? scan_fake_fill()
                                : adhoc_transport_scan(g_scan_groups, 8, 0);
         g_scan_count = (n < 0) ? 0 : n;
         g_scan_note[0] = '\0';
         fe_evt("wl_scan result=%d rc_stage=%s", n, adhoc_transport_stage());
         for (i = 0; i < g_scan_count; i++)
            fe_evt("wl_scan_room i=%d group=%s", i, g_scan_groups[i]);
         drew_notice = 0;
         if (n == ADHOC_ERR_WLAN_OFF)
         {
            osd_toast(UI_RADIO_OFF);
            g_scan_room = -1;
         }
         if (g_scan_room >= 0)
         {
            int nn = g_scan_room;
            g_scan_room = -1;
            return scan_resolve_room(nn, g_scan_count);
         }
      }
      else
         drew_notice = 1;
      return UI_ACT_NONE;
   }

   if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT))
      g_scan_note[0] = '\0';         /* read; the footer comes back */
   if (edges & PSP_CTRL_UP)
      g_cursor = (g_cursor + rows - 1) % rows;
   if (edges & PSP_CTRL_DOWN)
      g_cursor = (g_cursor + 1) % rows;
   if (edges & PSP_CTRL_CIRCLE)
      screen_to(SCR_WIRELESS);
   else if (edges & PSP_CTRL_CROSS)
   {
      if (g_scan_count > 0 && g_cursor < g_scan_count)
      {
         scan_row r;
         scan_row_decide(g_scan_groups[g_cursor], &r);
         if (r.ok)
         {
            snprintf(g_join_group, sizeof(g_join_group), "%s",
                     g_scan_groups[g_cursor]);
            screen_to(SCR_MENU);
            return UI_ACT_NET_JOIN;
         }
         snprintf(g_scan_note, sizeof(g_scan_note), "%s", r.plate);
         fe_evt("wl_scan_refused group=%s why=\"%s\"",
                g_scan_groups[g_cursor], r.plate);
      }
      else
         screen_to(SCR_WIRELESS);
   }
   if (g_screen != SCR_SCAN)
      return UI_ACT_NONE;

   ov_backdrop(OV_SCRIM);
   ov_head(NULL, "WIRELESS");
   ov_status_right(g_scan_count ? "ROOMS FOUND" : "NO ROOMS");
   if (g_scan_count > 0)
   {
      /* Up to eight rooms + Back from y=72: the explainer has nothing to
       * say here, so the list takes its place. */
      for (i = 0; i < g_scan_count; i++)
      {
         char lbl[ROOM_LABEL_CAP], t[64];
         scan_row r;
         int y = 72 + i * 20, sel = g_cursor == i;
         scan_row_decide(g_scan_groups[i], &r);
         if (sel)
            ov_band(y, 460, 24);
         vid_text(18, y, room_label(g_scan_groups[i], lbl, sizeof(lbl)),
                  r.ok ? (sel ? C_SEL : C_ITEM) : C_DIM);
         if (r.mode[0])
            vid_text(SCAN_X_MODE, y, r.mode, r.ok ? C_ACCENT_DK : C_DIM);
         if (r.title[0])
         {
            snprintf(t, sizeof(t), "%s", r.title);
            clip_title(t, SCAN_X_END - SCAN_X_TITLE);
            vid_text(SCAN_X_TITLE, y, t, r.ok ? C_ITEM : C_DIM);
         }
      }
      wl_row_at(72 + g_scan_count * 20, g_cursor == g_scan_count, 1, "Back",
                NULL);
   }
   else
   {
      vid_text(22, 72, "No rooms answered the scan.", C_DIM);
      vid_text(22, 72 + FE_FONT_H + 2,
               "Have the other Vita host first, then rescan.", C_DIM);
      wl_row(0, 1, "Back", NULL);
   }
   if (g_scan_note[0])
      ov_plate(g_scan_note);
   else
      footer("\x81 join   \x80 back");
   return UI_ACT_NONE;
}
#else  /* VITA */
/* The harness key has nothing to fake here: rooms come from the hooks. */
void ui_scan_fake_set(const char *csv) { (void)csv; }
#endif /* !VITA */

#ifdef GPSP_CHEATS
/* ----- cheats (docs/CHEATS.md) ---------------------------------------------
 *
 * ONE PAGE, TWO DOORS: the in-game menu's Cheats row (the running game) and
 * RIGHT in the ROM browser (the highlighted game, before it is launched).
 * Model and view are separate, as on the Controls page: what a cheat file
 * means, which codes are acceptable and which entries are on is fe_cheats.c
 * (host-tested); this section finds the file, walks rows and draws.
 *
 * THE FILES.  <app>/cheats/<rom name minus extension>.cht (or .txt, for a
 * file made in a text editor that insists on it) is the list; it is only
 * ever READ.  <same name>.on beside it is the player's choice, rewritten on
 * each change -- a few hundred bytes, like favourites.txt.
 *
 * MEMORY.  Nothing here allocates and nothing uses stdio: with a game loaded
 * there is no heap left (heap-exhausted-by-design).  The file is read with
 * sceIo straight into fe_cheats' static buffer. */
#define CHT_ROWS      10                 /* rows in the viewport            */
#define CHT_ROW_Y0    SET_VIEW_TOP
#define CHT_PITCH     FE_FONT_H
#define CHT_NAME_X    36
#define CHT_VALUE_XR  440

static char g_cht_dir[160];              /* <app>/cheats                    */
static char g_cht_stem[PSP_ROM_REL_PATH_CAP];
static char g_cht_file[PSP_FILE_PATH_CAP]; /* the file read, "" = none      */
static char g_cht_state[FE_CHEATS_STATE_MAX];
static int  g_cht_cur, g_cht_top;        /* cursor row, first visible row   */
static int  g_cht_ask;                   /* "all off?" is on the plate      */
static char g_cht_note[72];              /* the plate, until the next key   */

/* Read up to cap bytes; *more = the file is longer.  -1 = no such file. */
static int cht_read(const char *path, char *buf, int cap, int *more)
{
   SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
   int n;
   char one;
   if (more)
      *more = 0;
   if (fd < 0)
      return -1;
   n = sceIoRead(fd, buf, cap);
   if (n == cap && more && sceIoRead(fd, &one, 1) == 1)
      *more = 1;
   sceIoClose(fd);
   return n < 0 ? 0 : n;
}

static int cht_path(char *out, size_t cap, const char *ext)
{
   int n = snprintf(out, cap, "%s/%s%s", g_cht_dir, g_cht_stem, ext);
   return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* The player's choices, to <name>.on.  0 = written. */
static int cht_state_save(void)
{
   char path[PSP_FILE_PATH_CAP];
   size_t n = fe_cheats_state_serialise(g_cht_state, sizeof(g_cht_state));
   SceUID fd;
   int rc = 0;
   if (n >= sizeof(g_cht_state) || cht_path(path, sizeof(path), ".on") != 0)
      return -1;
   fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
   if (fd < 0 || sceIoWrite(fd, g_cht_state, (int)n) != (int)n)
      rc = -1;
   if (fd >= 0)
      sceIoClose(fd);
   fe_evt("cheats_save on=%u rc=%d", fe_cheats_enabled_count(), rc);
   return rc;
}

int ui_cheats_load(const char *rom_path, int console, int attach)
{
   extern char g_dir_base[];
   const char *b;
   char *dot;
   int n = -1, more = 0, sn = 0;
   int sys = console == FE_CONSOLE_GBA ? FE_CHEATS_SYS_GBA : FE_CHEATS_SYS_GB;
   unsigned t0 = sceKernelGetSystemTimeLow();
   FE_EVT_ONLY(t0);

   fe_cheats_reset();
   g_cht_file[0] = '\0';
   g_cht_stem[0] = '\0';
   if (!rom_path)
      return 0;
   snprintf(g_cht_dir, sizeof(g_cht_dir), "%s/cheats", g_dir_base);
   b = strrchr(rom_path, '/');
   snprintf(g_cht_stem, sizeof(g_cht_stem), "%s", b ? b + 1 : rom_path);
   dot = strrchr(g_cht_stem, '.');
   if (dot && dot != g_cht_stem)
      *dot = '\0';

   if (cht_path(g_cht_file, sizeof(g_cht_file), ".cht") == 0)
      n = cht_read(g_cht_file, fe_cheats_buffer(), FE_CHEATS_FILE_MAX, &more);
   if (n < 0 && cht_path(g_cht_file, sizeof(g_cht_file), ".txt") == 0)
      n = cht_read(g_cht_file, fe_cheats_buffer(), FE_CHEATS_FILE_MAX, &more);
   if (n < 0)
      g_cht_file[0] = '\0';
   else
   {
      char path[PSP_FILE_PATH_CAP];
      fe_cheats_parse((size_t)n, sys, more);
      if (cht_path(path, sizeof(path), ".on") == 0 &&
          (sn = cht_read(path, g_cht_state, sizeof(g_cht_state), NULL)) > 0)
         fe_cheats_state_parse(g_cht_state, (size_t)sn);
   }
   fe_cheats_attach(attach);
   fe_evt("cheats_load game=\"%s\" sys=%d file=%d bytes=%d trunc=%d listed=%u "
          "found=%u usable=%u on=%u attach=%d us=%u", g_cht_stem, sys,
          n >= 0, n, more, fe_cheats_count(), fe_cheats_found(),
          fe_cheats_usable_count(), fe_cheats_enabled_count(), attach,
          (unsigned)(sceKernelGetSystemTimeLow() - t0));
   return (int)fe_cheats_enabled_count();
}

void ui_cheats_unload(void)
{
   fe_cheats_reset();
   g_cht_file[0] = '\0';
}

static void cht_page_reset(void)
{
   g_cht_cur = g_cht_top = 0;
   g_cht_ask = 0;
   g_cht_note[0] = '\0';
   /* A list that was cut says so as the page opens (the browser's lesson:
    * a cap that is hit silently reads as "broken", not "full"). */
   if (fe_cheats_found() > fe_cheats_count())
      snprintf(g_cht_note, sizeof(g_cht_note), tr("ui.showing_of_cheats"),
               fe_cheats_count(), fe_cheats_found());
   else if (fe_cheats_truncated())
      snprintf(g_cht_note, sizeof(g_cht_note),
               tr("ui.the_file_is_over_kb_showing"),
               FE_CHEATS_FILE_MAX / 1024, fe_cheats_count());
}

/* The words the Cheats row of the in-game menu carries. */
static const char *cht_menu_value(char *out, size_t cap)
{
   unsigned on = fe_cheats_enabled_count();
   if (fe_cheats_status() != FE_CHEATS_LOADED)
      return tr("ui.none_for_this_game");
   if (fe_cheats_locked())
      return on ? tr("ui.paused_for_link_play") : tr("ui.off_for_link_play");
   if (!on)
      return tr("ui.all_off");
   snprintf(out, cap, tr("ui.on"), on);
   return out;
}

static void cht_row(int y, int sel, const fe_cheat *e, int locked)
{
   char t[96];
   const char *val;
   int usable = !e->error, live = usable && !locked;
   uint16_t cn, cv;
   int vw;

   if (sel)
      ov_band(y, SET_BAND_W, SET_BAND_H);
   if (e->error)
   {
      val = fe_cheats_error_name(e->error);
      cn = cv = C_DIM;
   }
   else if (e->enabled)
   {
      val = "ON";
      cn = live ? C_SEL : C_DIM;
      cv = live ? C_CON : C_DIM;
   }
   else
   {
      val = "off";
      cn = live ? (sel ? C_SEL : C_ITEM) : C_DIM;
      cv = live ? C_ACCENT_DK : C_DIM;
   }
   /* The marker: what is on reads down the left edge without reading a
    * word.  Filled in the console colour = on; an outline = off; nothing =
    * a cheat this build cannot run. */
   if (usable)
   {
      int my = vid_band_y(y, 8);
      if (e->enabled)
         vid_rect(22, my, 8, 8, live ? C_CON : C_DIM, 255);
      else
         ov_outline(22, my, 8, 8, C_DIM, 160);
   }
   vw = vid_text_w(val);
   snprintf(t, sizeof(t), "%s", e->name);
   clip_title(t, CHT_VALUE_XR - vw - 14 - CHT_NAME_X);
   vid_text(CHT_NAME_X, y, t, cn);
   ov_text_right(CHT_VALUE_XR, y, val, cv);
}

/* No list to show: say where a cheat file goes, with this game's own file
 * name, so it can be typed off the screen. */
static void cht_empty(void)
{
   char t[PSP_FILE_PATH_CAP + 8];
   int have_file = g_cht_file[0] != '\0';
   const char *head = have_file ? tr("ui.no_cheats_in_this_game_s")
                                : tr("ui.no_cheats_for_this_game_yet");
   vid_text_hd((VID_SCR_W - vid_text_hd_w(head)) / 2, 84, head, C_SEL);
   if (have_file)
   {
      vid_text_center(118, tr("ui.nothing_in_it_reads_as_a"), C_ITEM);
      snprintf(t, sizeof(t), "%s", g_cht_file);
   }
   else
   {
      vid_text_center(118, tr("ui.put_a_cheat_file_on_the"), C_ITEM);
      snprintf(t, sizeof(t), "%s/", g_cht_dir);
   }
   if (vid_text_w(t) > 440)
      snprintf(t, sizeof(t), "%s", have_file ? "cheats/" : tr("ui.cheats_in_the_gbadhoc_folder"));
   vid_text_center(140, t, C_VALUE);
   if (!have_file)
   {
      snprintf(t, sizeof(t), "%s.cht", g_cht_stem);
      clip_title(t, 440);
      vid_text_center(158, t, C_VALUE);
   }
   vid_text_center(184, tr("ui.a_text_file_a_name_on"),
                   C_DIM);
   vid_text_center(202, fe_cheats_system() == FE_CHEATS_SYS_GBA
                           ? tr("ui.gba_codebreaker_codes_e_g_82025bc4")
                           : tr("ui.gb_gbc_gameshark_codes_e_g"),
                   C_DIM);
}

/* One frame of the page.  Returns 1 when the player left it (O). */
static int screen_cheats(unsigned edges, const char *game)
{
   int n = (int)fe_cheats_count(), i, locked = fe_cheats_locked();
   int leave;
   char st[40];

   if (n > 0)
   {
      if (g_cht_ask)
      {
         /* The question holds the page: X answers it, any other key keeps
          * the cheats (and is not acted on, as on the Save states page). */
         if (edges & PSP_CTRL_CROSS)
         {
            fe_cheats_all_off();
            snprintf(g_cht_note, sizeof(g_cht_note),
                     cht_state_save() == 0 ? tr("ui.all_cheats_are_off")
                                           : tr("ui.all_off_could_not_save_that"));
            fe_evt("cheats_all_off");
         }
         if (edges)
            g_cht_ask = 0;
         edges = 0;
      }
      if (edges)
         g_cht_note[0] = '\0';
      if (edges & PSP_CTRL_UP)
         g_cht_cur = (g_cht_cur + n - 1) % n;
      if (edges & PSP_CTRL_DOWN)
         g_cht_cur = (g_cht_cur + 1) % n;
      if (edges & PSP_CTRL_LTRIGGER)
         g_cht_cur = g_cht_cur >= CHT_ROWS ? g_cht_cur - CHT_ROWS : 0;
      if (edges & PSP_CTRL_RTRIGGER)
         g_cht_cur = g_cht_cur + CHT_ROWS < n ? g_cht_cur + CHT_ROWS : n - 1;
      if (edges & PSP_CTRL_CROSS)
      {
         const fe_cheat *e = fe_cheats_get((unsigned)g_cht_cur);
         if (locked)
            ;                    /* the plate below already says why */
         else if (e->error)
            snprintf(g_cht_note, sizeof(g_cht_note), "%s",
                     e->error == 6 /* CheatErrorGameShark */
                        ? tr("ui.choose_a_format_gs1_ar3_gs1raw")
                     : e->error == 7 /* CheatErrorRegion */ ||
                       e->error == FE_CHEAT_ERR_GB_REGION
                        ? tr("ui.only_codes_that_write_the_game")
                     : e->error == FE_CHEAT_ERR_GB_GENIE
                        ? tr("ui.game_genie_codes_patch_the_rom")
                     : e->error == FE_CHEAT_ERR_GB_TYPE
                        ? tr("ui.only_gameshark_codes_that_start_01")
                        : tr("ui.this_code_is_not_one_gbadhoc"));
         else
         {
            int want = !e->enabled;
            int err = fe_cheats_set((unsigned)g_cht_cur, want);
            int rc = cht_state_save();
            if (err)
               snprintf(g_cht_note, sizeof(g_cht_note),
                        tr("ui.too_many_cheats_on_at_once"));
            else if (rc != 0)
               snprintf(g_cht_note, sizeof(g_cht_note),
                        tr("ui.changed_but_the_choice_could_not"));
            fe_evt("cheats_set i=%d on=%d err=%d now_on=%u hash=%08lx",
                   g_cht_cur, want, err, fe_cheats_enabled_count(),
                   (unsigned long)e->hash);
         }
      }
      if ((edges & PSP_CTRL_SQUARE) && !locked && fe_cheats_enabled_count())
         g_cht_ask = 1;
   }
   /* O leaves -- after this frame is drawn, so the page never blinks. */
   leave = (edges & PSP_CTRL_CIRCLE) != 0;

   /* keep the cursor in the viewport */
   if (g_cht_cur < g_cht_top)
      g_cht_top = g_cht_cur;
   if (g_cht_cur >= g_cht_top + CHT_ROWS)
      g_cht_top = g_cht_cur - CHT_ROWS + 1;
   if (g_cht_top > n - CHT_ROWS)
      g_cht_top = n > CHT_ROWS ? n - CHT_ROWS : 0;

   ov_backdrop(OV_SCRIM_DENSE);
   if (n <= 0)
   {
      ov_head(game, tr("ui.cheats"));
      cht_empty();
      footer(tr("hint.o_back"));
      return leave;
   }
   /* Line 2: the game's name, clipped short of the count ("3 of 12 on") and
    * of the room when a session has put it there.  Locked, the plate says
    * why, so the count gives its place back to the name. */
   ov_head(NULL, tr("ui.cheats"));
   {
      char t[100];
      int right = g_ov_room2_w ? 460 - g_ov_room2_w - 14 : 460;
      st[0] = '\0';
      if (!locked)
      {
         snprintf(st, sizeof(st), tr("ui.of_on"), fe_cheats_enabled_count(),
                  n);
         ov_status_right(st);
         right -= vid_text_w(st) + 14;
      }
      snprintf(t, sizeof(t), "%.99s", game ? game : "");
      clip_title(t, right - 22);
      vid_text(22, 48, t, C_DIM);
   }
   for (i = g_cht_top; i < n && i < g_cht_top + CHT_ROWS; i++)
      cht_row(CHT_ROW_Y0 + (i - g_cht_top) * CHT_PITCH, i == g_cht_cur,
              fe_cheats_get((unsigned)i), locked);
   ov_scrollbar(470, CHT_ROW_Y0, CHT_ROWS * CHT_PITCH, g_cht_top * CHT_PITCH,
                CHT_ROWS * CHT_PITCH, n * CHT_PITCH);
   if (locked)
      ov_plate(tr("ui.cheats_are_off_during_link_play"));
   else if (g_cht_ask)
   {
      char q[72];
      unsigned on = fe_cheats_enabled_count();
      if (on == 1)
         snprintf(q, sizeof(q), tr("ui.x_switch_it_off_o_keep")
);
      else
         snprintf(q, sizeof(q), tr("ui.x_switch_all_off_o_keep")
, on);
      ov_plate(q);
   }
   else if (g_cht_note[0])
      ov_plate(g_cht_note);
   else
      footer(fe_cheats_enabled_count()
                ? tr("hint.x_on_off_sq_all_off")

                : tr("hint.x_on_off_o_back"));
   return leave;
}
#endif /* GPSP_CHEATS */

/* ----- main menu ---------------------------------------------------------- */

/* M_GAMELIST sits after Settings so the demo script's fixed row counts for
 * rows 0-3 stay valid (it never navigates past Settings).  Save and load are
 * one row and one page since 3.5 (docs/UI-OVERLAY.md section 13). */
#ifdef VITA
/* THE VITA'S MENU: "Wireless" is Play together, Cheats has a row, and so
 * has Save clip.  Eight cards in a row (ui_vita_menu.h draws them). */
enum { M_RESUME, M_SAVESTATES, M_WIRELESS, M_CHEATS, M_SETTINGS,
       M_CLIP,      /* 2.0: Save clip, the last ten seconds as an animated PNG */
       M_GAMELIST, M_EXIT, M_COUNT };
#define M_ROW_Y(i) (80 + (i) * 24)
static char g_menu_note[80];         /* the menu's plate, until the next key */

#include "ui_vita_play.h"
#include "ui_vita_online.h"
#include "ui_vita_snes.h"
#include "ui_vita_md.h"
#include "ui_vita_cheats.h"
#include "ui_vita_btntest.h"
#include "ui_vita_ra.h"
#include "ui_vita_menu.h"
#else
/* Cheats (docs/CHEATS.md) sits after Settings for the same reason: rows 0-3
 * keep their positions; quit_demo_script takes one more DOWN. */
enum { M_RESUME, M_SAVESTATES, M_WIRELESS, M_SETTINGS,
#ifdef GPSP_CHEATS
       M_CHEATS,
#endif
       M_GAMELIST, M_EXIT, M_COUNT };
#endif

static ui_action screen_menu(unsigned edges, int session_active)
{
   const char *labels[M_COUNT] = {
#ifdef VITA
      tr("ui.resume"), tr("ui.save_states"), tr("ui.play_together"), tr("ui.cheats_2"), tr("ui.settings_2"),
      tr("ui.save_clip"), tr("ui.quit_to_game_list"), tr("ui.exit_vitadhoc")
#else
      "Resume", "Save states", "Wireless", "Settings",
#ifdef GPSP_CHEATS
      "Cheats",
#endif
      "Quit to game list", "Exit"
#endif
   };
   int i, k, fade, dy;

#ifdef VITA
   if (g_menu_ask)
   {
      /* The question is modal: the rows under it do not answer. */
      int ask = g_menu_ask, dummy = g_cursor;
      (void)tch_rows(&dummy, &edges);
      if (edges)
         g_menu_ask = 0;
      if (edges & PSP_CTRL_CROSS)
      {
         fe_evt("menu_leave confirmed=%s", ask == M_EXIT ? "exit" : "list");
         return ask == M_EXIT ? UI_ACT_EXIT : UI_ACT_GAMELIST;
      }
      edges = 0;
   }
   else
      (void)tch_rows(&g_cursor, &edges);
   if (edges)
      g_menu_note[0] = '\0';
#endif
#ifdef VITA
   /* the control centre's cards run sideways; UP / DOWN still work */
   if (edges & (PSP_CTRL_UP | PSP_CTRL_LEFT))
      g_cursor = (g_cursor + M_COUNT - 1) % M_COUNT;
   if (edges & (PSP_CTRL_DOWN | PSP_CTRL_RIGHT))
      g_cursor = (g_cursor + 1) % M_COUNT;
#else
   if (edges & PSP_CTRL_UP)
      g_cursor = (g_cursor + M_COUNT - 1) % M_COUNT;
   if (edges & PSP_CTRL_DOWN)
      g_cursor = (g_cursor + 1) % M_COUNT;
#endif
   if (edges & PSP_CTRL_CIRCLE)
      return UI_ACT_RESUME;
   if (edges & PSP_CTRL_CROSS)
   {
      switch (g_cursor)
      {
      case M_RESUME:    return UI_ACT_RESUME;
      case M_SAVESTATES:
         if (session_active)
         {
#ifdef VITA
            /* On the page's plate, where the eye is: a toast would sit on
             * the wordmark. */
            snprintf(g_menu_note, sizeof(g_menu_note), tr("ui.save_states_are_off_while_linked")
);
#else
            osd_toast("Savestates locked during wireless session");
#endif
            break;
         }
         g_state_slot = 1;
         screen_to(SCR_STATE_SLOTS);
         return screen_state_slots(0);   /* draw this frame as the new page */
#ifdef VITA
      case M_WIRELESS:
         screen_to(SCR_WIRELESS);
         play_net(1);
         break;
      case M_CHEATS:
         ch_open();
         return screen_cheats(0, 0);
#else
      case M_WIRELESS:  screen_to(SCR_WIRELESS); break;
#endif
      case M_SETTINGS:  screen_to(SCR_SETTINGS); break;
#ifdef VITA
      case M_CLIP:
      {
         /* On the page's plate, like the other notes: the answer of the
          * save itself is a toast when the file is written. */
         int rc = ui_host_clip_save();
         ui_local_state ls;
         memset(&ls, 0, sizeof(ls));
         ui_host_local_state(&ls);
         /* nothing recorded: say which of the three reasons it is (the
          * recording is the previews', and a link keeps none) */
         snprintf(g_menu_note, sizeof(g_menu_note), "%s",
                  rc == 0 ? tr("ui.saving_the_last_ten_seconds_as")
                  : rc == 1 && !g_pcfg.previews
                     ? tr("ui.turn_on_game_previews_in_settings")
                  : rc == 1 && (session_active || ls.active)
                     ? tr("ui.clips_are_off_while_linked")
                  : rc == 1 ? tr("ui.no_clip_yet_play_for_a")
                  : rc == 2 ? tr("ui.a_clip_is_still_being_saved")
                  : tr("ui.a_clip_could_not_be_saved"));
         break;
      }
      case M_GAMELIST:
      case M_EXIT:
         g_menu_ask = g_cursor;
         break;
#else
#ifdef GPSP_CHEATS
      case M_CHEATS:
         /* Open during a link session too: the page then says why every
          * cheat is off, which a locked row could not. */
         screen_to(SCR_CHEATS);
         screen_cheats(0, g_ov_title);   /* draw this frame as the new page */
         return UI_ACT_NONE;
#endif
      case M_GAMELIST:  return UI_ACT_GAMELIST;
      case M_EXIT:      return UI_ACT_EXIT;
#endif
      }
   }

   /* THE OPENING: over OV_OPEN_FRAMES frames the scrim comes up from 0 to
    * 170 and the rows rise 8 px into place, their colour walked out of the
    * background (the GE has no text alpha -- see mix565).  The selection
    * band lands on the last frame. */
   if (g_ov_open_k < OV_OPEN_FRAMES)
      g_ov_open_k++;
   k    = g_ov_open_k;
   fade = 256 * (OV_OPEN_FRAMES - k) / OV_OPEN_FRAMES;
   dy   = 8 * (OV_OPEN_FRAMES - k) / OV_OPEN_FRAMES;

#ifdef VITA
   /* The control centre (vita/ui_vita_menu.h). */
   (void)labels; (void)i; (void)fade; (void)dy;
   cc_draw(session_active, k);
   if (g_menu_ask)
   {
      cc_plate(g_menu_ask, session_active, NULL);
      return UI_ACT_NONE;
   }
   if (g_menu_note[0])
      cc_plate(0, session_active, g_menu_note);
   else if (vid_smooth_note())
      cc_plate(0, session_active, tr(vid_smooth_note()));
   return UI_ACT_NONE;
#endif
   ov_backdrop(OV_SCRIM * k / OV_OPEN_FRAMES);
   ov_head(g_ov_title, NULL);
   for (i = 0; i < M_COUNT; i++)
   {
      int y = M_ROW_Y(i) + dy;
      int enabled = !(i == M_SAVESTATES && session_active);
      uint16_t c = !enabled ? C_DIM : (i == g_cursor ? C_SEL : C_ITEM);
      if (i == g_cursor && k >= OV_OPEN_FRAMES)
         ov_band(y, vid_text_w(labels[i]) + 44, 24);
      vid_text(18, y, labels[i], mix565(c, C_BG_BOT, fade));
#ifdef VITA
      /* The row is touchable well past its words: 75 mm wide. */
      UI_TCH_ROW(i, 0, vid_band_y(M_ROW_Y(i), 24), 320, 24);
      if (i == M_WIRELESS)
      {
         /* The session in a few words: what, where, who. */
         char st[64];
         ui_local_state ls;
         memset(&ls, 0, sizeof(ls));
         ui_host_local_state(&ls);
         st[0] = '\0';
         if (ls.active)
            snprintf(st, sizeof(st), tr("ui.two_players_on_this"));
         else if (g_link.state == UI_LINK_HOSTING)
            snprintf(st, sizeof(st), tr("ui.hosting_waiting"), g_link.room);
         else if (g_link.state == UI_LINK_LINKED && g_link.player)
            snprintf(st, sizeof(st), tr("ui.linked_player"), g_link.player);
         else if (g_link.state == UI_LINK_LINKED || session_active)
            snprintf(st, sizeof(st), "%s", tr("ui.status_linked"));
         if (st[0])
            vid_text(18 + vid_text_w(labels[i]) + 12, y, st,
                     mix565(C_ACCENT_DK, C_BG_BOT, fade));
         continue;
      }
      if (i == M_CHEATS)
      {
         char st[32];
         vid_text(18 + vid_text_w(labels[i]) + 12, y,
                  cheats_suspended() == 2 ? tr("ui.off_in_hardcore")
                  : cheats_suspended() ? tr("ui.off_while_linked")
                                     : ch_summary(st, sizeof(st)),
                  mix565(C_ACCENT_DK, C_BG_BOT, fade));
         continue;
      }
#endif
      /* The Wireless row carries the session's mode where it used to
       * say "linked" (docs/GBA-LINK-UI.md); a cable host waiting says so. */
      if (i == M_WIRELESS && (session_active || g_link.state))
         vid_text(18 + vid_text_w(labels[i]) + 12, y,
                  g_link.state == UI_LINK_HOSTING ? tr("ui.status_hosting") :
                  g_link.state == UI_LINK_LINKED
                     ? (g_link.cable ? tr("ui.link_cable") : tr("ui.wireless_adapter"))
                     : tr("ui.status_linked"),
                  mix565(C_ACCENT_DK, C_BG_BOT, fade));
      /* Save states: how many slots hold a state (the open-time stat). */
      if (i == M_SAVESTATES && enabled)
      {
         char used[24];
         snprintf(used, sizeof(used), tr("ui.of_used"), g_ov_used,
                  PSP_STATE_SLOT_COUNT);
         vid_text(18 + vid_text_w(labels[i]) + 12, y, used,
                  mix565(C_ACCENT_DK, C_BG_BOT, fade));
      }
#ifdef GPSP_CHEATS
      /* Cheats: how many are on, or why none can be. */
      if (i == M_CHEATS)
      {
         char cv[24];
         vid_text(18 + vid_text_w(labels[i]) + 12, y,
                  cht_menu_value(cv, sizeof(cv)),
                  mix565(C_ACCENT_DK, C_BG_BOT, fade));
      }
#endif
   }
#ifdef VITA
   if (g_menu_ask)
   {
      char q[96];
      /* What is at stake, in the question: the link for both players, or
       * whatever the game has not saved. */
      snprintf(q, sizeof(q), tr("ui.x_o_stay")
,
               session_active ? tr("ui.this_ends_the_link_for_both")
                              : tr("ui.progress_the_game_has_not_saved"),
               g_menu_ask == M_EXIT ? tr("ui.verb_exit") : tr("ui.verb_quit"));
      tch_modal(PSP_CTRL_CIRCLE);    /* a tap anywhere else stays */
      ov_plate(q);
      return UI_ACT_NONE;
   }
   if (g_menu_note[0])
   {
      ov_plate(g_menu_note);
      return UI_ACT_NONE;
   }
#endif
   footer(tr("hint.x_select_o_resume"));
   return UI_ACT_NONE;
}

/* DELETE A SAVE STATE (docs/CONTROL-REMAP.md section 11).  The three names
 * come from psp_state_delete_paths(), which can only ever produce the slot's
 * .stN, its .stN.thumb, .stN.shot and .stN.meta -- never the ROM, the .sav or
 * another slot -- and the previews go only once the state itself is gone (or
 * was never there), so a refused remove cannot leave a state without its
 * picture.  0 = the slot is now empty. */
static int state_delete(const char *slot1_path, unsigned slot)
{
   char st[PSP_FILE_PATH_CAP], th[PSP_STATE_THUMB_PATH_CAP];
   char sh[PSP_STATE_SHOT_PATH_CAP], mt[PSP_FILE_PATH_CAP + 8];
   SceIoStat sst;
   int rc;
   if (psp_state_delete_paths_m(st, sizeof(st), th, sizeof(th), sh, sizeof(sh),
                                mt, sizeof(mt), slot1_path, slot) != 0)
   {
      fe_evt("state_delete slot=%u rc=bad_path", slot);
      return -1;
   }
   if (fe_host_state_locked(st))
   {
      fe_evt("state_delete slot=%u refused=locked", slot);
      return -2;                  /* a locked slot is never deleted */
   }
   /* A leftover replacement backup must not resurrect a deleted slot. */
   {
      char old[PSP_FILE_PATH_CAP + 4];
      snprintf(old, sizeof(old), "%s.old", st);
      (void)sceIoRemove(old);
      if (sceIoGetstat(old, &sst) >= 0)
         return -1;
   }
   /* Success is judged by the file being GONE, not by the return code:
    * PPSSPP returns 0 from sceIoRemove whenever the file existed, removed
    * or not (its case-folding retry can miss a FAT short name such as
    * FIRERED.st0), and a report that says "deleted" over a state still on
    * the stick would be worse than no feature. */
   rc = sceIoRemove(st);
   if (sceIoGetstat(st, &sst) >= 0)
   {
      FE_EVT_ONLY(rc);
      fe_evt("state_delete slot=%u rc=0x%08X", slot, (unsigned)rc);
      return -1;
   }
   (void)sceIoRemove(th);      /* an "old" state never had one */
   (void)sceIoRemove(sh);      /* nor a 3.1 one this */
   (void)sceIoRemove(mt);      /* the player kit's .meta: no name for an empty slot */
   fe_host_state_forget_undo(st);   /* ...and no undo copy of a deleted one */
   fe_evt("state_delete slot=%u file=%s", slot, st);
   return 0;
}

/* One state's preview into slot i's texture: the compact .thumb the save
 * path writes beside it (state_slots.h), validated exactly as the browser's
 * state shelf validates it.  0 = a preview is there. */
static int state_thumb_read(const char *state_path, uint16_t *dst)
{
   char thumb_path[PSP_STATE_THUMB_PATH_CAP];
   unsigned char hdr[PSP_STATE_THUMB_HEADER_SIZE];
   size_t bytes = (size_t)PSP_STATE_THUMB_WIDTH * PSP_STATE_THUMB_HEIGHT * 2;
   SceUID fd;
   int ok;
   if (psp_state_thumb_path(thumb_path, sizeof(thumb_path), state_path) != 0)
      return -1;
   fd = sceIoOpen(thumb_path, PSP_O_RDONLY, 0);
   if (fd < 0)
      return -1;
   ok = sceIoRead(fd, hdr, sizeof(hdr)) == sizeof(hdr) &&
        memcmp(hdr, PSP_STATE_THUMB_MAGIC, 4) == 0 &&
        hdr[4] == PSP_STATE_THUMB_WIDTH && hdr[5] == 0 &&
        hdr[6] == PSP_STATE_THUMB_HEIGHT && hdr[7] == 0 &&
        hdr[8] == PSP_STATE_THUMB_WIDTH && hdr[9] == 0 &&
        sceIoRead(fd, dst, bytes) == (int)bytes;
   sceIoClose(fd);
   return ok ? 0 : -1;
}

/* "3 Oct 2026, 14:32" from a stat's st_mtime: the six fields as the kernel
 * stamped them from the console's own clock (the RTC quirks are time()'s,
 * memory rtc-wallclock-psp; no libc time conversion is involved).  "" when
 * the fields are not a date. */
static void ov_stamp(char *out, size_t n, const ScePspDateTime *t)
{
   char date[40];
   if (!t || t->month < 1 || t->month > 12 || t->day < 1 || t->day > 31 ||
       t->hour > 23 || t->minute > 59)
   {
      out[0] = '\0';
      return;
   }
   i18n_date(date, sizeof(date), t->year, t->month, t->day);
   snprintf(out, n, "%s, %02d:%02d", date, t->hour, t->minute);
}

/* Which slots hold a state, and when each was saved: five stats.  Once per
 * menu open and once per page scan -- never per frame. */
static void ov_slots_stat_io(void)
{
   char path[PSP_FILE_PATH_CAP];
   SceIoStat st;
   int i;
   g_ov_used = 0;
   {
      char u[PSP_FILE_PATH_CAP + 8];
      snprintf(u, sizeof(u), "%s.undo", g_state_base);
      g_ov_undo_load = g_state_base[0] && sceIoGetstat(u, &st) >= 0;
   }
   for (i = 0; i < PSP_STATE_SLOT_COUNT; i++)
   {
      g_ov_slot[i] = 0;
      g_ov_lock[i] = g_ov_bak[i] = 0;
      g_ov_stamp[i][0] = '\0';
      if (!g_state_base[0] ||
          psp_state_path_for_slot(path, sizeof(path), g_state_base,
                                  (unsigned)i + 1) != 0)
         continue;
      {
         char side[PSP_FILE_PATH_CAP + 8];
         snprintf(side, sizeof(side), "%s.lock", path);
         g_ov_lock[i] = sceIoGetstat(side, &st) >= 0;
         snprintf(side, sizeof(side), "%s.bak", path);
         g_ov_bak[i] = sceIoGetstat(side, &st) >= 0;
      }
      if (sceIoGetstat(path, &st) < 0)
      {
         char old[PSP_FILE_PATH_CAP + 4];
         snprintf(old, sizeof(old), "%s.old", path);
         if (sceIoGetstat(old, &st) < 0) continue;
      }
      g_ov_slot[i] = 1;
      g_ov_used++;
      ov_stamp(g_ov_stamp[i], sizeof(g_ov_stamp[i]), &st.sce_st_mtime);
   }
}

static void ov_slots_stat(void)
{
   pwr_hold("ss_read");
   ov_slots_stat_io();
   pwr_release();
}

/* Once, as the slots screen opens (and after a save or a delete on it):
 * which slots hold a state, their times, and their previews into the
 * thumbnail textures.  Five stats and at most five 5 KiB reads, with the
 * core paused -- never inside the draw loop.  The full preview is forgotten:
 * the slot it showed may have just changed, and it is read again on dwell. */
static void ov_slots_scan_io(void)
{
   char path[PSP_FILE_PATH_CAP];
   int i;
   ov_slots_stat();
   for (i = 0; i < PSP_STATE_SLOT_COUNT; i++)
   {
      g_ov_shot_none[i] = 0;
      if (g_ov_slot[i] && g_ov_thumbs &&
          psp_state_path_for_slot(path, sizeof(path), g_state_base,
                                  (unsigned)i + 1) == 0 &&
          state_thumb_read(path, g_ov_thumbs + (size_t)i *
                           PSP_STATE_THUMB_WIDTH *
                           PSP_STATE_THUMB_TEX_HEIGHT) == 0)
         g_ov_slot[i] = 2;
      /* What the page will draw for the slot (0 none, 1 state, 2 state +
       * thumbnail) and its time: the GE model's input (tools/ui_model). */
      fe_evt("ss_slot n=%d have=%d stamp=%s", i + 1, g_ov_slot[i],
             g_ov_stamp[i]);
   }
   if (g_ov_thumbs)
      sceKernelDcacheWritebackRange(g_ov_thumbs, PSP_STATE_SLOT_COUNT *
                                    PSP_STATE_THUMB_WIDTH *
                                    PSP_STATE_THUMB_TEX_HEIGHT * 2);
   g_ov_shot_slot = -1;
   g_ov_dwell = 0;
   g_slots_dirty = 0;
}

static void ov_slots_scan(void)
{
   pwr_hold("ss_read");
   ov_slots_scan_io();
   pwr_release();
}

/* Slot i's .shot into the VRAM texture: open, the 16-byte header checked
 * (state_slots.h psp_state_shot_check), then h rows of 256 texels in 4 KiB
 * reads through a stack buffer, copied in through the uncached alias.  One
 * open, at most 82 KiB, one close; nothing allocated.  0 = the texture now
 * holds slot i (g_ov_shot_slot); -1 = it holds nothing usable. */
static int ov_shot_read_io(int i)
{
   char path[PSP_FILE_PATH_CAP], shot[PSP_STATE_SHOT_PATH_CAP];
   unsigned char hdr[PSP_STATE_THUMB_HEADER_SIZE];
   uint16_t buf[8 * PSP_STATE_SHOT_STRIDE];             /* 4 KiB, 8 rows */
   unsigned w, h, y;
   SceUID fd;
   int ok;
   g_ov_shot_slot = -1;
   if (i < 0 || i >= PSP_STATE_SLOT_COUNT || !vid_shot_tex() ||
       !g_state_base[0] ||
       psp_state_path_for_slot(path, sizeof(path), g_state_base,
                               (unsigned)i + 1) != 0 ||
       psp_state_shot_path(shot, sizeof(shot), path) != 0)
      return -1;
   fd = sceIoOpen(shot, PSP_O_RDONLY, 0);
   if (fd < 0)
      return -1;
   ok = sceIoRead(fd, hdr, sizeof(hdr)) == (int)sizeof(hdr) &&
        psp_state_shot_check(hdr, &w, &h) == 0;
   for (y = 0; ok && y < h; y += 8)
   {
      unsigned n = h - y < 8 ? h - y : 8;
      int bytes = (int)(n * PSP_STATE_SHOT_STRIDE * sizeof(uint16_t));
      ok = sceIoRead(fd, buf, (SceSize)bytes) == bytes;
      if (ok)
         vid_shot_rows((int)y, buf, (int)n);
   }
   sceIoClose(fd);
   if (!ok)
      return -1;
   g_ov_shot_slot = i;
   g_ov_shot_w = (int)w;
   g_ov_shot_h = (int)h;
   return 0;
}

static int ov_shot_read(int i)
{
   int rc;
   pwr_hold("ss_read");
   rc = ov_shot_read_io(i);
   pwr_release();
   return rc;
}

/* Harness `shot_probe = 1` (main_psp.c): the read priced once, four times in
 * a row on the first slot holding a .shot, as the page first opens -- one
 * EVT line each, so hardware can confirm OV_SHOT_DWELL's premise that the
 * read fits in a frame or two.  Then forgotten: the dwell reads as usual. */
void ui_shot_probe_arm(int on)
{
   g_shot_probe = on ? 1 : 0;
}

static void ov_shot_probe(void)
{
   int i, n;
   if (!g_shot_probe)
      return;
   g_shot_probe = 0;
   for (i = 0; i < PSP_STATE_SLOT_COUNT; i++)
      if (g_ov_slot[i])
         break;
   for (n = 1; n <= 4 && i < PSP_STATE_SLOT_COUNT; n++)
   {
      unsigned t0 = sceKernelGetSystemTimeLow();
      int rc = ov_shot_read(i);
      FE_EVT_ONLY(t0);
      FE_EVT_ONLY(rc);
      fe_evt("shot_read n=%d us=%u rc=%d slot=%d w=%d h=%d", n,
             (unsigned)(sceKernelGetSystemTimeLow() - t0), rc, i + 1,
             rc == 0 ? g_ov_shot_w : 0, rc == 0 ? g_ov_shot_h : 0);
   }
   g_ov_shot_slot = -1;
}

/* The main loop's answer to UI_ACT_SAVESTATE / UI_ACT_LOADSTATE.  A save
 * keeps the page open and says so on its plate (the next frame rescans: one
 * stat and one thumb read; the picture comes back on dwell); a load closes
 * the menu, back into the game -- or, if it failed, stays and says so.
 * Return 1 when the page reported it (no toast wanted). */
int ui_state_save_done(int rc)
{
   int s = g_slot_saving;
   g_slot_saving = 0;
   if (!g_active || g_screen != SCR_STATE_SLOTS || !s)
      return 0;
   snprintf(g_slot_note, sizeof(g_slot_note),
            rc == 0 ? tr("ui.slot_saved") : rc == -3 ? tr("ui.slot_is_locked")
                                                  : tr("ui.slot_could_not_be_saved"),
            s);
   g_slots_dirty = 1;
   return 1;
}

int ui_state_load_done(int rc)
{
   if (!g_active || g_screen != SCR_STATE_SLOTS)
      return 0;
   if (rc == 0)
   {
      ui_close();
      return 0;                  /* the toast says it, over the game */
   }
   if (rc == -2)
      snprintf(g_slot_note, sizeof(g_slot_note),
               tr("ui.hardcore_mode_states_cannot_be_loaded"));
   else
      snprintf(g_slot_note, sizeof(g_slot_note), tr("ui.slot_could_not_be_loaded"),
               g_state_slot);
   return 1;
}

/* THE SAVE STATES PAGE (docs/UI-OVERLAY.md section 13; Fable's direction A,
 * "Split", builds/savestate-mockups/README.md section 6).  One page for save
 * and load: the five slots on the left (the 64x42 thumbnail, the slot, its
 * time), the highlighted slot's picture 1:1 on the right.
 *
 *   X  load at once and back into the game     (empty: says so, plate)
 *   [] save; over a saved slot the plate asks first; the page stays open
 *   /\ delete, after the plate's question        (empty: nothing)
 *   O  back to the menu
 *
 * Only load is immediate, and it sits on the key that always meant "go"
 * here.  Both destructive actions have their own key AND a question, and
 * while a question is up X answers it and every other key keeps the slot,
 * so an X meant for "overwrite" or "delete" can never load instead. */
#define SS_ROW_Y(i)  (72 + 34 * (i))
#define SS_PX 228                /* the preview panel */
#define SS_PY 62
#define SS_PW 240
#define SS_PH 160

#ifdef VITA
#define SS_OLD_FRAME (g_pcfg.theme == 1)   /* the dark theme's is rounded */
#else
#define SS_OLD_FRAME 1
#endif
static void ss_panel(int i)
{
   const int x = SS_PX, y = SS_PY, w = SS_PW, h = SS_PH;
   const uint16_t *th = g_ov_thumbs ? g_ov_thumbs + (size_t)i *
                        PSP_STATE_THUMB_WIDTH * PSP_STATE_THUMB_TEX_HEIGHT
                                    : NULL;
#ifdef VITA
   if (g_pcfg.theme != 1)
   {
      /* a rounded frame round whatever the panel shows */
      vs_shadow((float)x * 2, (float)y * 2 + 6, (float)w * 2, (float)h * 2,
                18, 16, VS_HEX(0x000000, 120));
      vs_rrect((float)x * 2 - 6, (float)y * 2 - 6, (float)w * 2 + 12,
               (float)h * 2 + 12, 22, VS_HEX(0x1A2444, 240));
   }
   else
#endif
   vid_rect(x + 3, y + 3, w, h, C_SHADOW, 90);
   if (!g_ov_slot[i])
   {
      const char *l1 = tr("ui.nothing_saved_here");
      const char *l2 = tr("ui.x_save");
#ifdef VITA
      if (g_pcfg.theme != 1)
      {
         vs_icon(VS_I_SAVE, (float)(x + w / 2) * 2, (float)(y + h / 2) * 2 - 70,
                 44, HC_TEXT3);
         vid_text(x + (w - vid_text_w(l1)) / 2, y + h / 2 - 8, l1, C_DIM);
         vid_text(x + (w - vid_text_w(l2)) / 2, y + h / 2 + 12, l2, C_ITEM);
         return;
      }
#endif
      vid_rect(x, y, w, h, C_CARD, 230);
      ov_outline(x, y, w, h, C_ACCENT_DK, 120);
      vid_text(x + (w - vid_text_w(l1)) / 2, y + h / 2 - 18, l1, C_DIM);
      vid_text(x + (w - vid_text_w(l2)) / 2, y + h / 2 + 2, l2, C_ITEM);
      return;
   }
   if (g_ov_shot_slot == i)
   {
      /* 1:1, nearest: the frame exactly as the player saw it.  GB/GBC
       * (160x144) sits centred on a plate. */
      int sw = g_ov_shot_w, sh = g_ov_shot_h;
      if ((sw != w || sh != h) && SS_OLD_FRAME)
         vid_rect(x, y, w, h, C_CARD, 255);
      vid_shot_draw(x + (w - sw) / 2, y + (h - sh) / 2, sw, sh);
      if (SS_OLD_FRAME)
         ov_outline(x, y, w, h, C_ACCENT_DK, 120);
      return;
   }
   /* No full picture (yet): the 64x42 thumbnail at 2x, nearest -- while the
    * read has not landed, for a 3.1 state for good (captioned), and always
    * when VRAM had no room for the texture. */
   if (SS_OLD_FRAME)
   {
      vid_rect(x, y, w, h, C_CARD, 255);
      ov_outline(x, y, w, h, C_ACCENT_DK, 120);
   }
   if (g_ov_slot[i] == 2 && th)
      vid_image_nearest(x + (w - 128) / 2, y + (h - 84) / 2 - 6, 128, 84, th,
                        PSP_STATE_THUMB_WIDTH, PSP_STATE_THUMB_TEX_HEIGHT,
                        PSP_STATE_THUMB_WIDTH, PSP_STATE_THUMB_HEIGHT);
   else
   {
      const char *np = tr("ui.no_preview");
      vid_text(x + (w - vid_text_w(np)) / 2, vid_text_y_in(y, h) - 8, np,
               C_DIM);
   }
   if (g_ov_shot_none[i])
   {
      const char *cap = tr("ui.saved_by_3_1_small_preview");
      vid_text(x + (w - vid_text_w(cap)) / 2, y + h - 22, cap, C_DIM);
   }
}

/* A padlock, 9 x 11 logical px: the shackle's two posts and bar over a
 * body, in `c` -- the mark of a locked slot (a card's right edge, and the
 * preview's corner). */
static void ss_padlock(int x, int y, uint16_t c)
{
   vid_rect(x + 2, y, 5, 2, c, 255);       /* shackle: top bar            */
   vid_rect(x + 2, y + 2, 2, 3, c, 255);   /* ...left post                */
   vid_rect(x + 5, y + 2, 2, 3, c, 255);   /* ...right post               */
   vid_rect(x, y + 5, 9, 6, c, 255);       /* body                        */
   vid_rect(x + 4, y + 7, 1, 2, C_SHADOW, 255);   /* keyhole              */
}

#ifdef VITA
LARGE_WRAP(ui_action, screen_state_slots, (unsigned edges), (edges))
static ui_action screen_state_slots_page(unsigned edges)
#else
static ui_action screen_state_slots(unsigned edges)
#endif
{
   ui_action act = UI_ACT_NONE;
   int i, cur;

   if (g_slots_dirty)
      ov_slots_scan();           /* after a save: the slot's new files */

   /* A question on the plate (overwrite or delete): X answers it, any other
    * key keeps the slot, and no other key acts this frame. */
   if (g_slot_ask)
   {
      if (edges & PSP_CTRL_CROSS)
      {
         int s = g_slot_ask_n, ask = g_slot_ask;
         g_slot_ask = 0;
         if (ask == SLOT_ASK_UNDO)
         {
            /* X: undo the save of this slot when it has one (else the
             * load); Square, when both are offered, the load. */
            if (g_ov_bak[s - 1])
            {
               char sp[PSP_FILE_PATH_CAP];
               int urc = -1;
               if (psp_state_path_for_slot(sp, sizeof(sp), g_state_base,
                                           (unsigned)s) == 0)
                  urc = fe_host_state_undo_save(sp);
               snprintf(g_slot_note, sizeof(g_slot_note), urc == 0
                        ? tr("ui.slot_is_as_it_was_before") : urc == 1
                        ? tr("ui.slot_is_empty_again") : tr("ui.slot_could_not_be_undone"),
                        s);
               ov_slots_scan();
            }
            else
               act = UI_ACT_UNDOLOAD;
         }
         else if (ask == SLOT_ASK_DELETE)
         {
            int drc = state_delete(g_state_base, (unsigned)s);
            if (drc == 0)
               snprintf(g_slot_note, sizeof(g_slot_note), tr("ui.slot_deleted"),
                        s);
            else if (drc == -2)
               snprintf(g_slot_note, sizeof(g_slot_note),
                        tr("ui.slot_is_locked"), s);
            else
               snprintf(g_slot_note, sizeof(g_slot_note),
                        tr("ui.slot_could_not_be_deleted"), s);
            ov_slots_scan();
         }
         else
         {
            g_slot_saving = s;
            act = UI_ACT_SAVESTATE;
         }
      }
      else if (g_slot_ask == SLOT_ASK_UNDO && (edges & PSP_CTRL_SQUARE) &&
               g_ov_bak[g_slot_ask_n - 1] && g_ov_undo_load)
      {
         g_slot_ask = 0;
         act = UI_ACT_UNDOLOAD;
      }
      else if (edges)
         g_slot_ask = 0;
      edges = 0;
   }
#ifdef VITA
   {
      /* A finger SELECTS a slot and no more: loading is one tap further,
       * on the footer's "X load" -- a state must never load by a brush of
       * the screen. */
      int row = g_state_slot - 1;
      if (g_tch.hover_row != TCH_NONE)
         row = g_tch.hover_row;
      (void)tch_tapped_row(&row);
      if (row >= 0 && row < PSP_STATE_SLOT_COUNT && row != g_state_slot - 1)
      {
         g_state_slot = row + 1;
         g_ov_dwell = 0;
         g_slot_note[0] = '\0';
      }
   }
#endif
   if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_CIRCLE |
                PSP_CTRL_CROSS | PSP_CTRL_SQUARE | PSP_CTRL_TRIANGLE))
      g_slot_note[0] = '\0';

   if (edges & PSP_CTRL_CIRCLE)
   {
      screen_to(SCR_MENU);
      return screen_menu(0, g_ov_linked);
   }
   if (edges & (PSP_CTRL_UP | PSP_CTRL_DOWN))
   {
      if (edges & PSP_CTRL_UP)
         g_state_slot = g_state_slot > 1 ? g_state_slot - 1
                                          : PSP_STATE_SLOT_COUNT;
      else
         g_state_slot = g_state_slot < PSP_STATE_SLOT_COUNT
                           ? g_state_slot + 1 : 1;
      g_ov_dwell = 0;
   }
   cur = g_state_slot - 1;
   if (g_state_base[0])
   {
      if (edges & PSP_CTRL_CROSS)
      {
         if (g_ov_slot[cur])
            act = UI_ACT_LOADSTATE;
         else
         {
            /* (UX review G3: X on an empty slot only said "Slot 2 is
             * empty"; the natural press saves there, as Square does) */
            g_slot_saving = g_state_slot;
            act = UI_ACT_SAVESTATE;
         }
      }
      else if (edges & PSP_CTRL_SQUARE)
      {
         if (g_ov_lock[cur])
            snprintf(g_slot_note, sizeof(g_slot_note),
                     tr("ui.slot_is_locked_l_unlocks_it"), g_state_slot);
         else if (g_ov_slot[cur])
         {
            g_slot_ask = SLOT_ASK_OVERWRITE;
            g_slot_ask_n = g_state_slot;
         }
         else
         {
            g_slot_saving = g_state_slot;
            act = UI_ACT_SAVESTATE;
         }
      }
      else if ((edges & PSP_CTRL_TRIANGLE) && g_ov_slot[cur])
      {
         if (g_ov_lock[cur])
            snprintf(g_slot_note, sizeof(g_slot_note),
                     tr("ui.slot_is_locked_l_unlocks_it"), g_state_slot);
         else
         {
            g_slot_ask = SLOT_ASK_DELETE;
            g_slot_ask_n = g_state_slot;
         }
      }
      else if ((edges & PSP_CTRL_LTRIGGER) && g_ov_slot[cur])
      {
         /* L: lock or unlock; a locked slot is neither overwritten nor
          * deleted (and so neither by a quick save). */
         char sp[PSP_FILE_PATH_CAP];
         if (psp_state_path_for_slot(sp, sizeof(sp), g_state_base,
                                     (unsigned)g_state_slot) == 0 &&
             fe_host_state_set_lock(sp, !g_ov_lock[cur]) == 0)
         {
            g_ov_lock[cur] = !g_ov_lock[cur];
            snprintf(g_slot_note, sizeof(g_slot_note), g_ov_lock[cur]
                     ? tr("ui.slot_locked") : tr("ui.slot_unlocked"), g_state_slot);
         }
         else
            snprintf(g_slot_note, sizeof(g_slot_note),
                     tr("ui.slot_could_not_be_locked"), g_state_slot);
      }
      else if (edges & PSP_CTRL_RTRIGGER)
      {
         /* R: undo -- the save just made over this slot, and/or the last
          * state load; what is possible is what the plate offers. */
         if (g_ov_bak[cur] || g_ov_undo_load)
         {
            g_slot_ask = SLOT_ASK_UNDO;
            g_slot_ask_n = g_state_slot;
         }
         else
            snprintf(g_slot_note, sizeof(g_slot_note),
                     tr("ui.nothing_to_undo"));
      }
   }

   /* THE DWELL: the full picture is read once the cursor has rested
    * OV_SHOT_DWELL frames on a saved slot (this frame counts), with the core
    * paused, and kept until the cursor moves or the slot changes. */
   if (g_ov_dwell <= OV_SHOT_DWELL && ++g_ov_dwell == OV_SHOT_DWELL &&
       g_ov_slot[cur] && g_ov_shot_slot != cur && vid_shot_tex())
   {
      unsigned t0 = sceKernelGetSystemTimeLow();
      int rc = ov_shot_read(cur);
      if (rc != 0)
         g_ov_shot_none[cur] = 1;
      FE_EVT_ONLY(t0);
      fe_evt("shot_dwell slot=%d rc=%d us=%u", cur + 1, rc,
             (unsigned)(sceKernelGetSystemTimeLow() - t0));
   }

   ov_backdrop(OV_SCRIM);
   ov_head(g_ov_title, tr("ui.save_states_2"));
   psp_state_slot_top(cur, &g_ss_top);
   for (i = g_ss_top; i < PSP_STATE_SLOT_COUNT &&
                      i < g_ss_top + PSP_STATE_SLOTS_SHOWN; i++)
   {
      int y = SS_ROW_Y(i - g_ss_top), by = y + 1, sel = (i == cur);
      char lbl[16];
      /* The band is the drawer card's rule, card = text + 1: two lines,
       * 32 rows, bleeding off the left edge. */
      if (sel)
      {
#ifdef VITA
         if (g_pcfg.theme != 1)
         {
            vs_rrect(12, (float)(by * 2), 408, 64, 18, VS_HEX(0xFFFFFF, 40));
            vs_rrect_line(12, (float)(by * 2), 408, 64, 18, 2,
                          VS_HEX(0xFFFFFF, 150));
         }
         else
#endif
         {
         vid_rect(0, by, 212, 32, C_ACCENT, 40);
         vid_rect(0, by, 4, 32, C_ACCENT, 255);
         }
      }
      if (g_ov_slot[i] == 2)
         vid_image(20, by + 4, 36, 24,
                   g_ov_thumbs + (size_t)i * PSP_STATE_THUMB_WIDTH *
                      PSP_STATE_THUMB_TEX_HEIGHT,
                   PSP_STATE_THUMB_WIDTH, PSP_STATE_THUMB_TEX_HEIGHT,
                   PSP_STATE_THUMB_WIDTH, PSP_STATE_THUMB_HEIGHT, 255);
      else
#ifdef VITA
      if (g_pcfg.theme != 1)
         vs_rrect(40, (float)(by + 4) * 2, 72, 48, 8, VS_HEX(0xFFFFFF, 26));
      else
#endif
         vid_rect(20, by + 4, 36, 24, C_CARD, 255);
      snprintf(lbl, sizeof(lbl), tr("ui.slot"), i + 1);
      vid_text(64, y, lbl, sel ? C_SEL : C_ITEM);
      if (g_ov_lock[i])
         ss_padlock(192, y + 10, sel ? C_SEL : C_DIM);
      {
         /* Text size Large: the second line sits two rows lower */
         const int y2 = y + (vid_text_scope_large() ? 16 : 14);
         if (g_ov_slot[i])
            vid_text(64, y2, g_ov_stamp[i][0] ? g_ov_stamp[i] : tr("ui.slot_state_saved"),
                     sel ? C_VALUE : C_DIM);
         else
            vid_text(64, y2, tr("ui.slot_empty"), C_DIM);
      }
      UI_TCH_ROW(i, 0, by - 1, 212, 34);
   }
   ss_panel(cur);
   {
      char cap[48];
      snprintf(cap, sizeof(cap), tr("ui.slot_of"), cur + 1,
               PSP_STATE_SLOT_COUNT, !g_ov_slot[cur] ? tr("ui.slot_empty")
               : g_ov_stamp[cur][0] ? g_ov_stamp[cur] : tr("ui.slot_state_saved"),
               g_ov_lock[cur] ? tr("ui.locked") : "");
      clip_title(cap, VID_SCR_W - SS_PX - 10);   /* Text size Large: the date is long */
      vid_text(SS_PX, 228, cap, C_DIM);
   }
   if (g_slot_ask)
   {
      char q[72];
      if (g_slot_ask == SLOT_ASK_UNDO)
      {
         const int us = g_ov_bak[g_slot_ask_n - 1];
         if (us && g_ov_undo_load)
            snprintf(q, sizeof(q), tr("ui.undo_x_the_save_in_slot")

, g_slot_ask_n);
         else if (us)
            snprintf(q, sizeof(q), tr("ui.undo_the_save_in_slot_x")
,
                     g_slot_ask_n);
         else
            snprintf(q, sizeof(q), tr("ui.undo_the_last_load_x_undo")
);
      }
      else if (g_slot_ask == SLOT_ASK_DELETE)
         snprintf(q, sizeof(q), tr("ui.delete_slot_x_delete_o_keep")
, g_slot_ask_n);
      else
         snprintf(q, sizeof(q), tr("ui.overwrite_slot_x_overwrite_o_keep")
, g_slot_ask_n);
#ifdef VITA
      tch_modal(PSP_CTRL_CIRCLE);    /* a tap anywhere else keeps the slot */
#endif
      ov_plate(q);
   }
   else if (g_slot_note[0])
      ov_plate(g_slot_note);
   else if (g_ov_slot[cur])
      footer(tr("hint.x_load_sq_save_tri_delete")
);
   else
      footer(tr("hint.sq_save_r_undo_o_back"));
   return act;
}

/* ----- frame dispatcher --------------------------------------------------- */

#ifdef VITA
/* The start of every UI frame on the Vita, shared by ui_frame and the
 * browser's Settings loop: the page clock, the keyboard, the front panel.
 * Returns the frame's button edges -- the pad's, plus whatever footer hint
 * was tapped.  While the system keyboard is up it owns the pad AND the
 * panel: the page gets nothing, and what was held as it closed is not an
 * edge afterwards. */
static unsigned vita_frame_begin(unsigned *pad)
{
   unsigned edges;
   g_vframe++;
   if (ui_text_pump())
   {
      *pad = 0;
      g_prev_pad = 0xFFFFFFFFu;
      tch_reset();
      g_tch.down = 1;            /* a finger still on the glass is ignored */
      g_tch.dead = 1;            /* until it lifts                         */
      return 0;
   }
   edges = pad_edges(*pad);
   tch_poll();
   return edges | tch_buttons();
}
#endif

ui_action ui_frame(unsigned pad, int session_active, const char *session_info)
{
   unsigned edges;
   ui_action act = UI_ACT_NONE;

   if (!g_active)
      return UI_ACT_NONE;

   if (ui_demo_running())
      pad = demo_pad();
#ifdef VITA
   edges = vita_frame_begin(&pad);
#else
   edges = pad_edges(pad);
#endif
   g_ov_linked = session_active;

   vid_overlay_begin(1);
   switch (g_screen)
   {
   case SCR_SETTINGS:
      act = screen_settings(edges);
      break;
#ifdef VITA
   case SCR_WIRELESS:
      act = screen_play(edges, session_active, session_info);
      break;
   case SCR_JOIN:
      act = screen_join(edges);
      break;
   case SCR_ADDR:
      act = screen_addr(edges);
      break;
   case SCR_ONLINE_CODE:
      act = screen_online_code(edges);
      break;
   case SCR_ONLINE_CARD:
      act = screen_online_card(edges);
      break;
   case SCR_ADHOC:
      act = screen_adhoc(edges);
      break;
   case SCR_LOCAL:
      act = screen_local(edges);
      break;
   case SCR_CONN:
      act = screen_conn(edges);
      break;
   case SCR_HELP:
      act = screen_help(edges);
      break;
   case SCR_CHEATS:
      act = screen_cheats(edges, pad);
      break;
   case SCR_CHEAT_ADD:
      act = screen_cheat_add(edges);
      break;
   case SCR_CHEAT_SEARCH:
      act = screen_cheat_search(edges, pad);
      break;
   case SCR_RA:
      act = screen_ra(edges);
      break;
   case SCR_BTNTEST:
      act = screen_btntest(edges);
      break;
#else
   case SCR_WIRELESS:
      act = screen_wireless(edges, session_active, session_info);
      break;
   case SCR_SCAN:
      act = screen_scan(edges);
      break;
#endif
   case SCR_MGIFT:
      act = screen_mgift(edges);
      break;
   case SCR_HOST:
      act = screen_host(edges);
      break;
#ifndef VITA
   case SCR_JOINASK:
      act = screen_joinask(edges);
      break;
#endif
   case SCR_STATE_SLOTS:
      act = screen_state_slots(edges);
      break;
   case SCR_CONTROLS:
      act = screen_controls(edges, pad);
      break;
#ifdef GPSP_CHEATS
   case SCR_CHEATS:
      if (screen_cheats(edges, g_ov_title))
      {
         screen_to(SCR_MENU);
         g_cursor = M_CHEATS;
      }
      break;
#endif
   default:
      act = screen_menu(edges, session_active);
      break;
   }
   vid_overlay_end();
   demo_dump_flush();
   /* ui_demo: every frame of the menu's opening, for docs/UI-OVERLAY.md. */
   if (g_demo_on >= 0 && g_demo_steps == demo_script &&
       g_screen == SCR_MENU && g_ov_open_k < OV_OPEN_FRAMES &&
       g_ov_open_k > 0)
   {
      char nm[32];
      snprintf(nm, sizeof(nm), "ge_ui_open_%d", g_ov_open_k);
      demo_dump_named(nm);
   }

#ifdef VITA
   /* Host keeps the menu open on its waiting page (ui_host_hooks.h). */
   if (act == UI_ACT_RESUME || act == UI_ACT_EXIT || act == UI_ACT_NET_JOIN ||
       act == UI_ACT_ONLINE_OPEN_JOIN)
      ui_close();
#else
   if (act == UI_ACT_RESUME || act == UI_ACT_EXIT ||
       act == UI_ACT_NET_HOST || act == UI_ACT_NET_JOIN)
      ui_close();
#endif
   return act;
}

/* ----- ROM browser: game gallery ------------------------------------------ */

/* WHY A NAME POOL AND NOT AN ARRAY OF FIXED SLOTS.
 *
 * 2.0 shipped `char name[96]` x 64 and both numbers were wrong the same way:
 * they were sized against MY library.  The first bug report after release was
 * someone with a bit over 128 ROMs seeing exactly half of them, because the
 * scan stopped at 64 entries BEFORE the sort ran -- so the survivors were the
 * first 64 in FAT directory order, roughly the order the files were copied to
 * the stick.  That reads as random, which is the worst way to fail: it looks
 * like the emulator is broken rather than full.
 *
 * Fixed slots are also what forced the 96-character ceiling that silently
 * dropped long No-Intro names.  Pointers into one packed pool spend ~55 bytes
 * on a typical name instead of 96, and put the length limit somewhere no real
 * filename reaches.
 *
 * This is in BSS on purpose.  gpSP's init_gamepak_buffer() mallocs 1 MiB
 * blocks until malloc fails, so once a game is loaded there is no heap left
 * to allocate a list from: a dynamic list would work on the first boot and
 * fail when someone backed out to the game list mid-game, on a PSP-1000
 * only.  BSS is taken before that loop runs, and 112 KB of it costs at most
 * one of those 1 MiB blocks.
 *
 * ON THE VITA the library is not only roms/: the games of the extra folders
 * (ui_host_extra_roots) are listed after it, and one of those folders is
 * where a Mac-made card keeps nine hundred cartridges.  So twice the
 * entries, and a pool for names that are whole paths ("ux0:ROMS/GBA/..."):
 * 256 KB holds 2048 of them at 125 bytes.  The console has the room, the
 * PSP keeps its numbers.
 */
#ifdef VITA
#define BROWSER_MAX    2048
#define ROM_POOL_BYTES (256 * 1024)
#else
#define BROWSER_MAX    1024
#define ROM_POOL_BYTES (96 * 1024)
#endif
#define ROM_SCAN_DEPTH 3                /* roms/ plus two levels beneath it */

typedef struct {
   const char *name;    /* path relative to roms/, "Pokemon/Emerald.gba"; for
                         * a game from an extra folder (Vita) its whole
                         * path, "ux0:ROMS/GBA/Emerald.gba"                 */
   const char *base;    /* the filename alone: what the user reads, and what
                         * box art is keyed on, so art never has to mirror
                         * whatever folder layout the ROMs happen to use     */
   unsigned    size;
   signed char has_sav; /* -1 = not looked up yet; see rom_has_sav()         */
   signed char is_fav;  /* in favourites.txt; set by favs_mark(), and it
                         * sits in the padding beside has_sav, so the 1024
                         * entry table costs nothing more for it            */
   unsigned short scan_order; /* preserves traversal order for equal basenames */
#ifdef VITA
   /* play_log.h, stamped by favs_mark: when last played (local seconds,
    * 0 = never), how long, how many times */
   unsigned play_last, play_secs;
   unsigned short plays;
#endif
} rom_entry;

static rom_entry g_roms[BROWSER_MAX];
static char      g_rom_pool[ROM_POOL_BYTES];
static unsigned  g_rom_pool_used;
static int       g_rom_found;   /* matching ROM files seen, including names
                                 * skipped for path/storage limits; the browser
                                 * keeps this distinct from the usable-entry
                                 * count and says so out loud */
static char      g_rom_root[PSP_FILE_PATH_CAP];
static unsigned  g_rom_scan_path_errors;
#ifdef VITA
static unsigned  g_rom_scan_io_errors;
#endif

#ifdef VITA
/* The folder rom_scan_dir is walking: g_rom_root first (its entries are
 * named relative to it), then each extra folder in turn (g_scan_extra: its
 * entries are named by their whole path, so they carry their own folder).
 * Everything that makes a path of an entry goes through psp_rom_path_join
 * with g_rom_root or the browser's rom_dir, which hands such a name back
 * unchanged (psp/rom_paths.h). */
static char      g_scan_root[PSP_FILE_PATH_CAP];
static int       g_scan_extra;
#define SCAN_ROOT g_scan_root
/* One walk lists every console: while rom_scan walks the folders for the
 * console on screen, the other consoles' games go straight into their own
 * rom_cache (rom_side_add), so the first TRIANGLE to Game Boy is a cache hit
 * instead of walking the same folders again (on a card with 925 games in
 * ux0:ROMS/GBA that was 0.35 to 1.6 s with the screen frozen). */
static struct { int on, n, found; unsigned used, path_errors; } g_side[FE_CONSOLE_COUNT];
static unsigned  g_rom_rev_seq;      /* issues g_rom_view_revision values */
/* The key a game has in linkmode.txt: its name under roms/, or for a game
 * of an extra folder its file name (main_vita.c game_identity() does the
 * same for the running game, so the browser and the game agree). */
static const char *rom_link_key(const rom_entry *r)
{
   return psp_rom_name_is_absolute(r->name) ? r->base : r->name;
}
#else
#define SCAN_ROOT g_rom_root
#endif

/* ---- favourites ----------------------------------------------------------
 *
 * ONE GLOBAL LIST, roms/favourites.txt, one path relative to roms/ per line
 * -- the same key last_rom uses.  The browser only ever lists the ROMs whose
 * extension matches the active console, so the favourites VIEW is
 * per-console without a per-console list: a .gbc line is simply never in a
 * GB scan.  SQUARE toggles the highlighted game and rewrites the file at
 * once (it is a few hundred bytes); SELECT swaps the list for the tagged
 * subset and back.
 *
 * STATIC, like g_roms and for the same reason: the heap is gone once a game
 * has loaded, and this must work when the player backs out to the list. */
static fe_favs        g_favs;                   /* ~14 KB, BSS            */
static int            g_fav_count;              /* tagged entries in scan */
static unsigned short g_view_idx[BROWSER_MAX];  /* favourites view -> rom */
static int            g_view_n;
static int            g_browser_favs;           /* 1 = favourites view    */
#ifdef VITA
static unsigned       g_rom_view_revision;
static char           g_find[64];
static unsigned short g_find_idx[BROWSER_MAX];
static int            g_find_n;
#define BROWSER_FIND_BUTTON (1u << 24)
/* The Home's tabs by touch: Games, Starred, Recent (hm_topbar). */
#define BROWSER_TAB_BUTTON(k) (1u << (25 + (k)))
#define BROWSER_TAB_BUTTONS   (BROWSER_TAB_BUTTON(0) | BROWSER_TAB_BUTTON(1) | \
                               BROWSER_TAB_BUTTON(2))
/* Home: Title screen -- play without continuing where the game was left. */
#define BROWSER_FRESH_BUTTON  (1u << 28)
/* Home: the Cover button -- a picture of your own for the game
 * (vita/ui_vita_cover.h). */
#define BROWSER_COVER_BUTTON  (1u << 29)
/* Home: the house button -- the game's icon on the Vita's home screen
 * (vita/ui_vita_bubble.h).  The PSP's screen-off key: a Vita has none. */
#define BROWSER_BUBBLE_BUTTON (1u << 22)
/* Home: the console picker (2.0, ui_vita_home.h).  The top bar shows only
 * the console in use, as a pill; TRIANGLE or a tap on it drops a list of
 * every console down from it.  BROWSER_CON_BUTTON is any touch on the pill,
 * a row of the list or beside it (which one: the region the finger landed
 * on, g_tch.land_r). */
#define BROWSER_CON_BUTTON    (1u << 30)
/* Home: the Lists button -- the game's collections page (ui_vita_lists.h). */
#define BROWSER_LISTS_BUTTON  (1u << 31)
static int g_con_pick = -1;     /* the console the picker asks to be shown */
static int   g_pick_on;         /* the list is open (it takes the pad)      */
static int   g_pick_sel;        /* its highlighted row (hm_con_order)       */
static int   g_pick_idle;       /* frames since the highlight last moved    */
static float g_pick_a;          /* its fade and slide, 0 = gone, 1 = open   */
/* RECENT AND THE ORDERS.  The Recent tab (the Home's third: games played,
 * the latest first) and Settings > Game order (by name, last played first,
 * most played first) are one more permutation over the scan, under the
 * tab's own subset: g_roms itself stays in name order, which every per-game
 * cache is keyed on and the letter jumps (list_page) walk. */
static int            g_browser_recent;         /* 1 = the Recent tab     */
static int            g_swap_to = -1;           /* a tab asked for by touch */
static unsigned short g_order_idx[BROWSER_MAX];
static int            g_order_n, g_order_on, g_recent_n;
static int            g_scan_active;
static int            g_scan_stop;
static void           scan_ui_tick(void);
static int            scan_cancel_check(void);
#include "ui_vita_library.h"   /* collections, playlists, the automatic views */
#endif

static int scope_rom(int i)
{
#ifdef VITA
   if (g_order_on)
      return g_order_idx[i];
#endif
   return g_browser_favs ? g_view_idx[i] : i;
}

static int scope_count(int n_scan)
{
#ifdef VITA
   if (g_order_on)
      return g_order_n;
#endif
   return g_browser_favs ? g_view_n : n_scan;
}

#ifdef VITA
static int g_order_by;                          /* 1 last played, 2 most */
static int order_cmp(const void *a, const void *b)
{
   int i = *(const unsigned short *)a, j = *(const unsigned short *)b;
   unsigned ki, kj;
   if (g_order_by == 1)
      ki = g_roms[i].play_last, kj = g_roms[j].play_last;
   else
   {
      ki = g_roms[i].play_secs, kj = g_roms[j].play_secs;
      if (ki == kj)
         ki = g_roms[i].play_last, kj = g_roms[j].play_last;
   }
   if (ki != kj)
      return ki > kj ? -1 : 1;
   return i - j;                 /* then by name: the scan's own order */
}

/* The tab's subset in the order asked for.  Before every find (it is the
 * scope a search looks in). */
static void order_build(int n_scan)
{
   int i;
   g_recent_n = 0;
   for (i = 0; i < n_scan; i++)
      g_recent_n += g_roms[i].play_last != 0;
   g_order_on = g_browser_recent || g_pcfg.lib_sort != 0 ||
                (g_browser_favs && g_view_kind == VK_MOST);
   if (!g_order_on)
      return;
   g_order_n = 0;
   if (g_browser_recent)
   {
      for (i = 0; i < n_scan; i++)
         if (g_roms[i].play_last)
            g_order_idx[g_order_n++] = (unsigned short)i;
      g_order_by = 1;
   }
   else
   {
      if (g_browser_favs)
         for (i = 0; i < g_view_n; i++)
            g_order_idx[g_order_n++] = g_view_idx[i];
      else
         for (i = 0; i < n_scan; i++)
            g_order_idx[g_order_n++] = (unsigned short)i;
      /* Most played is always most played first, whatever the setting */
      g_order_by = g_browser_favs && g_view_kind == VK_MOST ? 2 : g_pcfg.lib_sort;
   }
   qsort(g_order_idx, (size_t)g_order_n, sizeof(g_order_idx[0]), order_cmp);
}

/* 0 Games, 1 Starred, 2 Recent, 3 any other view (lib_view_name). */
static int browser_tab(void)
{
   return g_browser_recent ? 2 : g_browser_favs
          ? (g_view_kind == VK_STAR ? 1 : 3) : 0;
}
#endif

/* Every displayed row resolves to the raw scan before it can be launched. */
static int view_rom(int i)
{
#ifdef VITA
   if (g_find[0])
      return g_find_idx[i];
#endif
   return scope_rom(i);
}

static int view_count(int n_scan)
{
#ifdef VITA
   if (g_find[0])
      return g_find_n;
#endif
   return scope_count(n_scan);
}

#ifdef VITA
static void rom_display_name(const rom_entry *r, char *out, size_t sz,
                             int cut_region);

static int browser_find_matches(const char *name, const char *query)
{
   size_t i, n = strlen(query);
   if (!n)
      return 1;
   for (; *name; name++)
   {
      for (i = 0; i < n && name[i]; i++)
      {
         unsigned char a = (unsigned char)name[i], b = (unsigned char)query[i];
         if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
         if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
         if (a != b)
            break;
      }
      if (i == n)
         return 1;
   }
   return 0;
}

/* What Find compares: lower case, accents off the Latin letters (a query
 * typed "pokemon" finds "Pokemon" spelt with its e-acute), apostrophes
 * dropped ("marios" finds "Mario's"), any other punctuation a space
 * ("mario kart" finds "Mario-Kart", "zelda minish" finds "Legend of Zelda,
 * The - The Minish Cap"), and a file's extension left out.  Other UTF-8
 * (Japanese titles) is kept byte for byte.  `out` ends up with single
 * spaces between words and one at each end, so " word" finds a word's
 * start. */
static void find_fold(const char *in, char *out, size_t cap, int is_file)
{
   static const char *const latin1 =   /* U+00C0..U+00FF, folded */
      "aaaaaaaceeeeiiiidnooooo ouuuuytsaaaaaaaceeeeiiiidnooooo ouuuuyty"
;
   const unsigned char *p = (const unsigned char *)in;
   const unsigned char *end = p + strlen(in);
   size_t n = 0;
   if (is_file)
   {
      const char *dot = strrchr(in, '.');
      if (dot && dot != in && !strchr(dot, '/'))
         end = (const unsigned char *)dot;
   }
   if (cap < 3)
   {
      if (cap) out[0] = '\0';
      return;
   }
   out[n++] = ' ';
   while (p < end && n + 3 < cap)
   {
      unsigned c = *p;
      if (c < 0x80)
      {
         p++;
         if (c == '\'')
            continue;
         if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
         if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            c = ' ';
         if (c == ' ' && out[n - 1] == ' ')
            continue;
         out[n++] = (char)c;
      }
      else if (c == 0xC3 && p + 1 < end && p[1] >= 0x80 && p[1] <= 0xBF)
      {
         /* U+00C0..U+00FF: the letter under the accent (x and division
          * signs become spaces; sharp s and ae ligature fold to one) */
         char f = latin1[(p[1] & 0x3F)];
         p += 2;
         if (f == ' ' && out[n - 1] == ' ')
            continue;
         out[n++] = f;
      }
      else if (c == 0xE2 && p + 2 < end && p[1] == 0x80 &&
               (p[2] == 0x98 || p[2] == 0x99))
         p += 3;                       /* curly apostrophes, like ' */
      else if ((c == 0xCC || (c == 0xCD && p + 1 < end && p[1] <= 0xAF)) &&
               p + 1 < end)
         p += 2;                       /* a combining accent: dropped */
      else
      {
         /* any other character, whole: kept as it is */
         size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
         if (p + len > end || n + len + 2 >= cap)
            break;
         memcpy(out + n, p, len);
         n += len;
         p += len;
      }
   }
   if (out[n - 1] != ' ')
      out[n++] = ' ';
   out[n] = '\0';
}

/* Every word of the (folded) query is somewhere in the (folded) name, in
 * any order: "emerald pokemon" finds "Pokemon - Emerald Version". */
static int find_words_match(const char *name, const char *query)
{
   const char *w = query;
   char word[sizeof(g_find) * 2 + 4];
   for (;;)
   {
      size_t len;
      while (*w == ' ')
         w++;
      if (!*w)
         return 1;
      len = strcspn(w, " ");
      if (len >= sizeof(word))
         len = sizeof(word) - 1;
      memcpy(word, w, len);
      word[len] = '\0';
      if (!strstr(name, word))
         return 0;
      w += len;
   }
}

/* Does the raw game `rom` match the query (`q`: g_find folded)? */
static int find_rom_hit(int rom, const char *q)
{
   char title[PSP_FILE_PATH_CAP], a[PSP_FILE_PATH_CAP + 4];
   rom_display_name(&g_roms[rom], title, sizeof(title), 0);
   if (!q[1])      /* only punctuation typed: look for it as it is */
      return browser_find_matches(g_roms[rom].base, g_find) ||
             browser_find_matches(title, g_find);
   find_fold(g_roms[rom].base, a, sizeof(a), 1);
   if (find_words_match(a, q))
      return 1;
   find_fold(title, a, sizeof(a), 0);
   return find_words_match(a, q);
}

static void browser_find_build(int n_scan)
{
   int i;
   char q[sizeof(g_find) * 2 + 4];
   order_build(n_scan);          /* the scope a search looks in, in order */
   g_find_n = 0;
   if (!g_find[0])
      return;
   find_fold(g_find, q, sizeof(q), 0);
   for (i = 0; i < scope_count(n_scan); i++)
      if (find_rom_hit(scope_rom(i), q))
         g_find_idx[g_find_n++] = (unsigned short)scope_rom(i);
}

/* How many of the console's games match, Starred or not: what a search
 * that found nothing among the starred ones would find in All games. */
static int browser_find_count_all(int n_scan)
{
   int i, n = 0;
   char q[sizeof(g_find) * 2 + 4];
   if (!g_find[0])
      return 0;
   find_fold(g_find, q, sizeof(q), 0);
   for (i = 0; i < n_scan && i < BROWSER_MAX; i++)
      n += find_rom_hit(i, q);
   return n;
}

static int browser_find_set(const char *query, int n_scan, int keep_rom)
{
   size_t len;
   int i, n;
   while (*query && (unsigned char)*query <= ' ')
      query++;
   len = strlen(query);
   while (len && (unsigned char)query[len - 1] <= ' ')
      len--;
   if (len >= sizeof(g_find))
   {
      len = sizeof(g_find) - 1;
      while (len && ((unsigned char)query[len] & 0xc0) == 0x80)
         len--;
   }
   memmove(g_find, query, len);
   g_find[len] = '\0';
   browser_find_build(n_scan);
   n = view_count(n_scan);
   fe_evt("browser_find active=%d shown=%d scope=%d", g_find[0] != '\0',
          n, scope_count(n_scan));
   for (i = 0; i < n; i++)
      if (view_rom(i) == keep_rom)
         return i;
   return 0;
}
#endif

static int favs_path(const char *rom_dir, char *out, size_t out_sz)
{
   int n = snprintf(out, out_sz, "%s/favourites.txt", rom_dir);
   return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

/* favourites.txt was not read whole (a read error): a save now would write
 * the part that was read over the list, so none is made until it is. */
static int g_favs_unread;

static int favs_side(const char *path, const char *suffix, char *out,
                     size_t cap)
{
   int n = snprintf(out, cap, "%s%s", path, suffix);
   return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* Read straight into the pool and split it in place: no second buffer.
 * A save cut short leaves favourites.txt.old and no list: it is the list. */
static void favs_load(const char *rom_dir)
{
   char path[PSP_FILE_PATH_CAP], side[PSP_FILE_PATH_CAP + 8];
   SceIoStat st;
   SceUID fd;
   int len = 0;
   fe_favs_clear(&g_favs);
   g_favs_unread = 0;
   if (favs_path(rom_dir, path, sizeof(path)) == 0)
   {
      /* (only "no such file" means that: a card that does not answer has a
       * list, which is then neither replaced here nor saved over) */
      const unsigned absent = 0x80010002u;
      if ((unsigned)sceIoGetstat(path, &st) == absent &&
          favs_side(path, ".old", side, sizeof(side)) == 0 &&
          sceIoGetstat(side, &st) >= 0)
         sceIoRename(side, path);
      if ((fd = sceIoOpen(path, PSP_O_RDONLY, 0)) >= 0)
      {
         len = sceIoRead(fd, g_favs.pool, FE_FAVS_POOL);
         sceIoClose(fd);
         if (len > 0)
            fe_favs_parse_pool(&g_favs, (size_t)len);
         else if (len < 0)
            g_favs_unread = 1;
      }
      else if ((unsigned)sceIoGetstat(path, &st) != absent)
         g_favs_unread = 1;
   }
   fe_evt("favs_load n=%u bytes=%d", g_favs.n, len);
}

static int favs_save(const char *rom_dir)
{
   char path[PSP_FILE_PATH_CAP];
   SceUID fd;
   unsigned i;
   int rc = 0;
   char tmp[PSP_FILE_PATH_CAP + 8], old[PSP_FILE_PATH_CAP + 8];
   SceIoStat st;
   int had;
   if (favs_path(rom_dir, path, sizeof(path)) != 0 ||
       favs_side(path, ".tmp", tmp, sizeof(tmp)) != 0 ||
       favs_side(path, ".old", old, sizeof(old)) != 0)
      return -1;
   if (g_favs_unread)
   {
      fe_evt("favs_save n=%u rc=-1 reason=unread", g_favs.n);
      return -1;
   }
   /* The new list in a file of its own, then the old one aside, the new
    * one in, the old one gone: a cut anywhere leaves a whole list. */
   fd = sceIoOpen(tmp, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
   if (fd < 0)
      rc = -1;
   for (i = 0; rc == 0 && i < g_favs.n; i++)
   {
      const char *s = g_favs.pool + g_favs.off[i];
      int len = (int)strlen(s);
      if (sceIoWrite(fd, s, len) != len || sceIoWrite(fd, "\n", 1) != 1)
         rc = -1;
   }
   if (fd >= 0 && sceIoClose(fd) < 0)
      rc = -1;
   had = sceIoGetstat(path, &st) >= 0;
   if (rc == 0 && had)
   {
      sceIoRemove(old);
      if (sceIoRename(path, old) < 0)
         rc = -1;
   }
   if (rc == 0 && sceIoRename(tmp, path) < 0)
   {
      rc = -1;
      if (had)
         sceIoRename(old, path);
   }
   if (rc == 0 && had)
      sceIoRemove(old);
   if (rc != 0)
      sceIoRemove(tmp);
   fe_evt("favs_save n=%u rc=%d", g_favs.n, rc);
   return rc;
}

/* Stamp is_fav on every scan entry and rebuild the favourites view.  Once
 * per scan and per toggle, never per frame: 1024 hashes of a filename is
 * nothing, 1024 strcmp per row per frame would not be. */
static void favs_build_view(int n_scan)
{
#ifdef VITA
   lib_view_build(n_scan);          /* Starred, or the other view shown */
   browser_find_build(n_scan);
#else
   int i;
   g_view_n = 0;
   for (i = 0; i < n_scan; i++)
      if (g_roms[i].is_fav)
         g_view_idx[g_view_n++] = (unsigned short)i;
#endif
}

static void favs_mark(int n_scan)
{
   int i;
   g_fav_count = 0;
   for (i = 0; i < n_scan; i++)
   {
      g_roms[i].is_fav = fe_favs_find(&g_favs, g_roms[i].name) >= 0;
      g_fav_count += g_roms[i].is_fav;
#ifdef VITA
      {
         /* and what play_log.h knows of it: Recent, the orders, the page */
         const play_rec *p = play_log_get(g_roms[i].name);
         g_roms[i].play_last = p ? p->last : 0;
         g_roms[i].play_secs = p ? p->secs : 0;
         g_roms[i].plays = p ? (unsigned short)(p->count > 0xFFFF ? 0xFFFF
                                                                  : p->count) : 0;
      }
#endif
   }
#ifdef VITA
   lib_mark(n_scan);                /* counts for the tabs; may reset the view */
#endif
   favs_build_view(n_scan);
}

/* ---- the console switch ---------------------------------------------------
 *
 * TRIANGLE is a moment, not a filter change.  The rows fan out to the right
 * (lower rows lagging) while the title, meta line and hero fade; the NEW
 * console's palette slides in from the left as K vertical bands, each two
 * frames behind the last, until the screen IS the palette -- the DMG's four
 * greens, the GBC's five shells, the GBA's three indigos -- with the
 * console's name on it.  The bands then leave to the right in the same
 * order and the new list slides in beneath them.  550 ms for GBA, 617 for
 * GB, 683 for GBC.
 *
 * THE RESCAN HAPPENS AT THE PEAK, when the bands cover everything.  Walking
 * roms/ is a directory read per folder and stalls the frame; behind an
 * opaque screen a stall is invisible.  A second TRIANGLE mid-flare finishes
 * it at once (rescanning if that has not happened yet) and starts the next.
 *
 * Every step is rects and text: K vid_rect for the bands, one for the
 * caption plate, text colours walked toward the background for the fades.
 * No allocation, no texture. */
#define SW_LAG     2          /* frames between one band and the next     */
#define SW_TRAVEL  9          /* frames a band takes to cross the screen  */
#define SW_OUT     12         /* frames the old rows take to fan out      */
#define SW_ROWS_IN 10         /* frames the new rows take to slide in     */

static struct {
   int active;
   int f;                    /* frames since the press                    */
   int to;                   /* the console being switched to             */
   int swapped;              /* the rescan has happened                   */
   int peak, exit_start, rows_in, end;
} g_sw;

/* Presentation modifiers the shells read.  All 0..256 fixed point. */
static int g_fx_out;         /* fan-out progress of the outgoing rows     */
static int g_fx_in;          /* frames since the new rows began arriving,
                              * -1 when they are not arriving             */
static int g_fx_badge;       /* badge scale, 256 = 1:1                    */
static int g_fx_fade;        /* list/title colour walked toward the bg    */
static int g_fx_dy;          /* list/title vertical shift, pixels         */

static void fx_reset(void)
{
   g_fx_out = 0;
   g_fx_in = -1;
   g_fx_badge = 256;
   g_fx_fade = 0;
   g_fx_dy = 0;
}

static int clamp256(int v)
{
   return v < 0 ? 0 : v > 256 ? 256 : v;
}

static int ease_out(int u)            /* 1 - (1-u)^3 */
{
   int v = 256 - clamp256(u);
   return 256 - (((v * v) >> 8) * v >> 8);
}

static int ease_in(int u)             /* u^2 */
{
   u = clamp256(u);
   return (u * u) >> 8;
}

/* Per-row offset and fade for list row `rel` (-3..3 around the cursor). */
static void row_fx(int rel, int *dx, int *fade)
{
   *dx = 0;
   *fade = g_fx_fade;
   if (g_fx_out > 0)
   {
      int e = ease_in(g_fx_out);
      *dx = (e * (56 + 12 * (rel + 3))) >> 8;
      *fade = g_fx_out;
   }
   else if (g_fx_in >= 0)
   {
      int p = ease_out(((g_fx_in - (rel + 3)) * 256) / SW_ROWS_IN);
      *dx = -((40 * (256 - p)) >> 8);
      *fade = 256 - p;
   }
}

static void switch_begin(int to)
{
   int k = skin_of(to)->pal_n;
   g_sw.active = 1;
   g_sw.f = 0;
   g_sw.to = to;
   g_sw.swapped = 0;
   g_sw.peak = 4 + (k - 1) * SW_LAG + SW_TRAVEL;
   g_sw.exit_start = g_sw.peak + 3;
   g_sw.rows_in = g_sw.exit_start + 2;
   g_sw.end = g_sw.exit_start + (k - 1) * SW_LAG + SW_TRAVEL;
   fx_reset();
}

/* Advance one frame and set the modifiers.  Returns 1 on the frame the
 * caller must perform the rescan. */
static int switch_step(void)
{
   int do_swap = 0;
   if (!g_sw.active)
      return 0;
   g_sw.f++;
   if (!g_sw.swapped)
   {
      g_fx_out = clamp256((g_sw.f * 256) / SW_OUT);
      g_fx_in = -1;
      if (g_sw.f >= g_sw.peak)
         do_swap = 1;
   }
   else
   {
      int bp = clamp256(((g_sw.f - g_sw.exit_start) * 256) / 10);
      g_fx_out = 0;
      g_fx_in = g_sw.f - g_sw.rows_in;
      /* Lands at 1.35x and settles: the badge is what changed. */
      g_fx_badge = 256 + ((90 * (((256 - bp) * (256 - bp)) >> 8)) >> 8);
      if (g_sw.f >= g_sw.end)
      {
         g_sw.active = 0;
         fx_reset();
      }
   }
   return do_swap;
}

/* The bands and the caption, over everything the shell drew. */
static void switch_draw(void)
{
   const ui_skin *s = skin_of(g_sw.to);
   int k, f = g_sw.f;
   if (!g_sw.active)
      return;
   for (k = 0; k < s->pal_n; k++)
   {
      int x0 = (k * 480) / s->pal_n, x1 = ((k + 1) * 480) / s->pal_n, x;
      int ep = clamp256(((f - 4 - k * SW_LAG) * 256) / SW_TRAVEL);
      int xp = clamp256(((f - g_sw.exit_start - k * SW_LAG) * 256) / SW_TRAVEL);
      if (ep <= 0)
         continue;
      if (xp > 0)
         x = x0 + ((480 * ease_in(xp)) >> 8);
      else
         x = x0 - ((480 * (256 - ease_out(ep))) >> 8);
      vid_rect(x, 0, x1 - x0 + 1, 272, s->pal[k], 255);
   }
   /* Caption: it names what you switched to, on a plate so it reads on the
    * yellow band as well as the dark green one.  Rises 6 px as it lands and
    * cuts the moment the first band starts to leave -- the motion hides the
    * cut, and text has no alpha to fade with. */
   if (f >= g_sw.peak - 5 && f < g_sw.exit_start + 2)
   {
      int tp = clamp256(((f - (g_sw.peak - 5)) * 256) / 6);
      int w = vid_text_hd_w(s->id), fw = vid_text_w(s->full), pw, py;
      if (fw > w)
         w = fw;
      pw = w + 36;
      py = 112 - ((6 * (256 - tp)) >> 8);
      vid_rect((480 - pw) / 2, py, pw, 52, 0x0000, (150 * tp) >> 8);
      vid_rect((480 - pw) / 2, py, 3, 52, 0xFFFF, (255 * tp) >> 8);
      if (tp >= 128)
      {
         vid_text_hd((480 - vid_text_hd_w(s->id)) / 2, py + 6, s->id, 0xFFFF);
         vid_text((480 - fw) / 2, py + 30, s->full, 0xCE59);
      }
   }
}

/* ---- the favourite star: tag, pop, sparks --------------------------------
 * Frames 0..13 after SQUARE.  Tagging: the star arrives large (the hd face's
 * star, 1.4x the row's) and settles to the row size at frame 10, while six
 * 2x2 sparks radiate and the selection edge flashes white.  Untagging: the
 * star dims, turns to its outline at frame 5, and is gone at 14.  The row
 * itself never moves. */
#define POP_FRAMES 14

static struct {
   int active;
   int f;
   int add;
   int view;                 /* the row's index in the current view      */
} g_pop;

static void pop_begin(int view, int add)
{
   g_pop.active = 1;
   g_pop.f = 0;
   g_pop.add = add;
   g_pop.view = view;
}

/* Returns 1 on the frame the pop finishes. */
static int pop_step(void)
{
   if (!g_pop.active)
      return 0;
   if (++g_pop.f >= POP_FRAMES)
   {
      g_pop.active = 0;
      return 1;
   }
   return 0;
}

/* `x` is the star column, `y_cur` the top of the cursor row this frame,
 * `row_h` the pitch: the pop stays with its row if the list moves on. */
static void browser_pop_draw(int x, int y_cur, int row_h, int cur)
{
   int f = g_pop.f, y, k;
   if (!g_pop.active)
      return;
   y = y_cur + (g_pop.view - cur) * row_h;
   if (g_pop.add)
   {
      /* Two sizes is what a bitmap font has: the hd star (1.4x) for the
       * overshoot, the row star once it settles.  The hd glyph is offset
       * so both share a centre. */
      if (f < 2)
         vid_text(x, y, VID_GLYPH_STAR_O, C_CON);
      else if (f < 10)
         vid_text_hd(x - 1, y - 3, VID_GLYPH_STAR, C_CON);
      else
         vid_text(x, y, VID_GLYPH_STAR, C_CON);
      for (k = 0; k < 6; k++)
      {
         /* Six sparks on a 60-degree fan, radius 4 -> 15, fading out.  A
          * sin/cos table for six fixed angles, in 256ths. */
         static const int sx[6] = { 245, 45, -200, -245, -45, 200 };
         static const int sy[6] = { 75, 252, 177, -75, -252, -177 };
         int r = 4 + ((11 * ease_out((f * 256) / POP_FRAMES)) >> 8);
         int a = 255 - (255 * f) / POP_FRAMES;
         vid_rect(x + 6 + ((sx[k] * r) >> 8) - 1, y + 9 + ((sy[k] * r) >> 8) - 1,
                  2, 2, C_CON, a);
      }
   }
   else
   {
      if (f < 5)
         vid_text(x, y, VID_GLYPH_STAR, C_DIM);
      else
         vid_text(x, y, VID_GLYPH_STAR_O,
                  mix565(C_DIM, C_BG_TOP, ((f - 5) * 256) / (POP_FRAMES - 5)));
   }
}

/* ---- header: the two VIEW switches ---------------------------------------
 *
 * The footer was full.  Its five hints already ended at x=469, and the two
 * new controls did not fit at any abbreviation, so the browser now splits
 * them by kind: the footer keeps the ACTIONS on the highlighted game (play,
 * page, states, star, settings) and the header carries the two VIEW switches
 * -- TRIANGLE beside the console card, SELECT beside the favourites pill --
 * each labelled with its button, right where the thing it changes is drawn.
 *
 * Right to left: the console card (hdr_card, the rightmost thing, exactly
 * where the loading screen puts it), TRIANGLE hung on it, then the
 * favourites pill with SELECT before it, then the games count when it fits.
 * (3.1 had the pill outermost and the card inside it; the owner moved the
 * card out, so a picked game's loading screen keeps it in place.)
 * Favourites pill: the star and how many, filled in the console colour
 * while that view is open. */
#ifdef VITA
static int g_bh_plain;           /* the header without the favourites pill */
#endif
static void browser_header(int n_scan)
{
   const ui_skin *s = skin_of(g_pcfg.console);
   char count[8];
   int x, pw, i;
#ifdef VITA
   char vname[40];                  /* the view's name, when it is not Starred */
   int own_view = g_browser_favs && g_view_kind > VK_STAR;
#endif

   x = hdr_card(s, g_fx_badge);
   x -= 4 + vid_text_w(VID_GLYPH_TRI);
   vid_text(x, HDR_TEXT_Y, VID_GLYPH_TRI, C_DIM);
   /* The card and its triangle: the next console. */
   UI_TCH_BTN(PSP_CTRL_TRIANGLE, x - 6, 0, HDR_CARD_R + 14 - x, 40);
#ifdef VITA
   /* A library with no games at all has no favourites to offer. */
   if (g_bh_plain)
      return;
#endif

   snprintf(count, sizeof(count), "%d", g_fav_count);
   pw = 8 + vid_text_w(VID_GLYPH_STAR) + 4 + vid_text_w(count) + 8;
#ifdef VITA
   if (own_view)
   {
      /* Most played, Not played yet, a collection, a playlist: its name in
       * the Starred pill's place */
      snprintf(vname, sizeof(vname), "%s", lib_view_name(g_view_kind, g_view_which));
      clip_title(vname, 140);
      pw = 8 + vid_text_w(vname) + 8;
   }
#endif
   x -= 14 + pw;
#ifdef VITA
   if (own_view)
   {
      vid_rect(x, HDR_CARD_Y, pw, HDR_CARD_H, C_CON, 60);
      vid_text(x + 8, HDR_TEXT_Y, vname, C_SEL);
   }
   else
#endif
   if (g_browser_favs)
   {
      vid_rect(x, HDR_CARD_Y, pw, HDR_CARD_H, C_CON, 60);
      vid_text(x + 8, HDR_TEXT_Y, VID_GLYPH_STAR, C_CON);
      vid_text(x + 8 + vid_text_w(VID_GLYPH_STAR) + 4, HDR_TEXT_Y, count,
               C_SEL);
   }
   else
   {
      /* The count is information, not a hint: C_ACCENT_DK (#6B6B6B on the
       * light page, #8B8B8B on the dark) clears 4.5:1 where C_DIM does
       * not.  The SELECT and TRIANGLE labels stay C_DIM like the footer. */
      vid_rect(x, HDR_CARD_Y, pw, HDR_CARD_H, C_BG_TOP, 140);
      vid_text(x + 8, HDR_TEXT_Y,
               g_fav_count ? VID_GLYPH_STAR : VID_GLYPH_STAR_O, C_ACCENT_DK);
      vid_text(x + 8 + vid_text_w(VID_GLYPH_STAR) + 4, HDR_TEXT_Y, count,
               C_ACCENT_DK);
   }
   x -= 6 + vid_text_w("SELECT");
   vid_text(x, HDR_TEXT_Y, "SELECT", C_DIM);
   UI_TCH_BTN(PSP_CTRL_SELECT, x - 8, 0, 6 + vid_text_w("SELECT") + pw + 14,
              40);
#ifdef VITA
   if (g_find[0])
   {
      char find[128];
      snprintf(find, sizeof(find), "\"%s\"  %d/%d", g_find,
               view_count(n_scan), scope_count(n_scan));
      clip_title(find, 400);
      vid_text(20, 30, find, C_ITEM);
      UI_TCH_BTN(BROWSER_FIND_BUTTON, 16, 28, 408, 16);
      vs_icon(VS_I_CLOSE, 900, 70, 20, HC_TEXT2);
      UI_TCH_BTN(PSP_CTRL_CIRCLE, 436, 26, 28, 18);
   }
#endif

   /* The shelf used to put "24 games" here; it keeps it when it fits. */
   if (!g_ui_shell && n_scan > 0)
   {
      char buf[24];
      snprintf(buf, sizeof(buf), tr("ui.games"), n_scan);
      i = x - 16 - vid_text_w(buf);
      if (i >= HDR_LOGO_X + VID_LOGO_W + 12)
         vid_text(i, HDR_TEXT_Y, buf, C_DIM);
   }
}

/* One footer for both shells.  Text is proportional, so the hints are laid
 * out by measured width.  Honest per state: the square hint says which way
 * the highlighted game will go, and an empty list advertises only what
 * still works. */
#ifdef VITA
/* A LONG LIST IS CROSSED BY LETTER.  L and R page the list by a screenful,
 * which is what one wants of forty games and useless for five hundred (a
 * hundred presses from A to Z).  From LIST_LETTER_MIN games on they jump to
 * where the next initial begins -- R -- or to the start of this initial,
 * then of the one before -- L --, wrapping at either end; names that begin
 * with a digit or a sign are one group.  The footer says which of the two
 * the shoulder buttons do. */
#define LIST_LETTER_MIN 40
#define LIST_PAGE_ROWS  5      /* the shelf's page (SHELF_ROWS, checked there) */

static int list_initial(int view_i)
{
#ifdef VITA
   const rom_entry *r = &g_roms[view_rom(view_i)];
   /* a game of an extra folder is named by its whole path ("ux0:..."): its
    * initial is its file's, where the list is sorted */
   const unsigned char *p = (const unsigned char *)
      (psp_rom_name_is_absolute(r->name) ? r->base : r->name);
#else
   const unsigned char *p = (const unsigned char *)g_roms[view_rom(view_i)].name;
#endif
   int c = *p;
   if (c >= 'a' && c <= 'z')
      c -= 'a' - 'A';
   if (c >= 0x80)
      return 0x100;      /* a name in Japanese (or any non-ASCII letter): the
                          * last group, where the byte order sorts it */
   return c >= 'A' && c <= 'Z' ? c : '#';
}

static int list_group_start(int i)
{
   int c = list_initial(i);
   while (i > 0 && list_initial(i - 1) == c)
      i--;
   return i;
}

static int list_page(int cur, int n, int dir)
{
   int i, c;
   /* Not in name order (Recent, Game order): no letters to jump by. */
   if (n < LIST_LETTER_MIN || g_order_on)
      return dir > 0 ? (cur + LIST_PAGE_ROWS) % n
                     : (cur + n - LIST_PAGE_ROWS % n) % n;
   if (dir > 0)
   {
      c = list_initial(cur);
      for (i = cur + 1; i < n; i++)
         if (list_initial(i) != c)
            return i;
      return 0;
   }
   i = list_group_start(cur);
   if (i != cur)
      return i;
   return list_group_start(cur > 0 ? cur - 1 : n - 1);
}
#endif

static void browser_footer(int n_view, int cur_is_fav)
{
   const char *hint[6];
   int count = 0, x = 20, i;
   if (g_browser_state_open)
      return;
   if (n_view <= 0)
   {
#ifdef VITA
      if (g_find[0])
         hint[count++] = tr("ui.o_clear");
      /* An empty console: X looks in the folder again. */
      else if (!g_browser_favs)
         hint[count++] = tr("ui.x_look_again");
#endif
#ifdef VITA
      if (!g_find[0] || g_browser_favs)
#endif
#ifdef VITA
         hint[count++] = g_browser_favs && g_view_kind > VK_STAR
                         ? tr("ui.select_next_view")
                         : g_browser_favs ? tr("ui.select_all_games")
                                          : tr("ui.o_exit");
#else
         hint[count++] = g_browser_favs ? "SELECT all games"
                                        : "\x80 exit";
#endif
      hint[count++] = tr("ui.start_settings");
   }
   else
   {
      hint[count++] = tr("ui.x_play");
#ifdef VITA
      hint[count++] = n_view >= LIST_LETTER_MIN ? "L/R A-Z" : tr("ui.l_r_page");
      hint[count++] = tr("ui.left_states");
#elif defined(GPSP_CHEATS)
      /* "L/R page" gave its place to the cheats hint: the row is full (the
       * shoulder buttons still page the list). */
      hint[count++] = "Left: states";
      hint[count++] = "Right: cheats";
#else
      hint[count++] = "L/R page";
      hint[count++] = "Left: states";
#endif
      hint[count++] = cur_is_fav ? tr("ui.sq_unstar") : tr("ui.sq_star");
      hint[count++] = tr("ui.start_settings");
   }
   for (i = 0; i < count; i++)
   {
      vid_text(x, 252, hint[i], C_DIM);
#ifdef VITA
      tch_hints(x, 252, hint[i]);
#endif
      x += vid_text_w(hint[i]) + 18;
   }
}

/* One stat per ROM during the scan was ~2 s of boot on a large library, and
 * it was wasted work: only the handful of entries actually drawn need this. */
#ifdef VITA
/* THE SAVES THE SCAN SAW (lessons-audit 1b).  The list said "save present"
 * from a stat of Game.sav per drawn row, on the UI thread: in a folder of a
 * thousand games each is a walk of the folder (60-210 ms a scroll step).
 * The scan reads every name of those folders anyway, so it keeps the
 * battery-file names (.sav, .srm) and the folders it read, as 64-bit hashes
 * of the case-folded path; a row's answer is then a lookup.  A folder the
 * scan did not read still gets the stat.  Saves made since (a game played)
 * are added by the app (ui_savset_add). */
#define SAVSET_N 8192u                /* a power of two */
static uint64_t g_savset[SAVSET_N];   /* 0 = empty */
static uint64_t g_dirset[512];
static unsigned g_savset_n, g_dirset_n;
static unsigned g_savset_hits, g_savset_stats;
static int g_savset_full;

static uint64_t savset_hash(const char *a, size_t an, const char *b)
{
   uint64_t h = 1469598103934665603ull;
   size_t i;
   int prev = 0;
   for (i = 0; i < an; i++)
   {
      int c = (unsigned char)a[i];
      if (c >= 'A' && c <= 'Z') c += 32;
      if (c == '/' && prev == '/') continue;
      h = (h ^ (uint64_t)c) * 1099511628211ull;
      prev = c;
   }
   if (b)
   {
      if (prev != '/')
         h = (h ^ (uint64_t)'/') * 1099511628211ull;
      for (; *b; b++)
      {
         int c = (unsigned char)*b;
         if (c >= 'A' && c <= 'Z') c += 32;
         h = (h ^ (uint64_t)c) * 1099511628211ull;
      }
   }
   return h ? h : 1;
}

static void savset_clear(void)
{
   memset(g_savset, 0, sizeof(g_savset));
   g_savset_n = g_dirset_n = 0;
   g_savset_full = 0;
}

static int savset_put(uint64_t h)
{
   unsigned i = (unsigned)h & (SAVSET_N - 1);
   if (g_savset_n >= SAVSET_N * 3 / 4)
      return -1;
   while (g_savset[i] && g_savset[i] != h)
      i = (i + 1) & (SAVSET_N - 1);
   if (!g_savset[i])
   {
      g_savset[i] = h;
      g_savset_n++;
   }
   return 0;
}

static int savset_has(uint64_t h)
{
   unsigned i = (unsigned)h & (SAVSET_N - 1);
   while (g_savset[i])
   {
      if (g_savset[i] == h)
         return 1;
      i = (i + 1) & (SAVSET_N - 1);
   }
   return 0;
}

static int dirset_has(uint64_t h)
{
   unsigned i;
   if (g_savset_full)
      return 0;
   for (i = 0; i < g_dirset_n; i++)
      if (g_dirset[i] == h)
         return 1;
   return 0;
}

/* (the app: a battery file it has just written) */
void ui_savset_add(const char *path)
{
   if (path && path[0])
      (void)savset_put(savset_hash(path, strlen(path), NULL));
}
#endif

static int rom_has_sav(int idx)
{
   if (g_roms[idx].has_sav < 0)
   {
      char sav[PSP_FILE_PATH_CAP];
      SceIoStat st;
#ifdef VITA
      /* The save is beside the ROM, wherever the ROM is: a game of an
       * extra folder has its battery file in that folder. */
      char rom[PSP_FILE_PATH_CAP];
      int n = psp_rom_path_join(rom, sizeof(rom), g_rom_root,
                                g_roms[idx].name) != 0 ? -1
         : g_pcfg.console == FE_CONSOLE_GBA
         ? snprintf(sav, sizeof(sav), "%.*s.sav",
                    (int)ui_rom_stem_length(rom), rom)
         : (g_pcfg.console == FE_CONSOLE_SNES ||
            g_pcfg.console == FE_CONSOLE_NES ||
            g_pcfg.console == FE_CONSOLE_WSWAN ||
            ui_console_is_sega(g_pcfg.console))   /* Game.srm */
         ? snprintf(sav, sizeof(sav), "%.*s.srm",
                    (int)ui_rom_stem_length(rom), rom)
         : snprintf(sav, sizeof(sav), "%s.sav", rom);
#else
      /* GB/GBC saves keep the .gb/.gbc stem so a GB and a GBA game of the
       * same name cannot share one battery file. */
      int n = g_pcfg.console == FE_CONSOLE_GBA
         ? snprintf(sav, sizeof(sav), "%s/%.*s.sav", g_rom_root,
                    (int)ui_rom_stem_length(g_roms[idx].name),
                    g_roms[idx].name)
         : snprintf(sav, sizeof(sav), "%s/%s.sav", g_rom_root,
                    g_roms[idx].name);
#endif
      if (n < 0 || (size_t)n >= sizeof(sav))
      {
         g_roms[idx].has_sav = 0;
         return 0;
      }
#ifdef VITA
      {
         const char *sl = strrchr(sav, '/');
         if (sl && dirset_has(savset_hash(sav, (size_t)(sl - sav), NULL)))
         {
            g_savset_hits++;
            g_roms[idx].has_sav =
               (signed char)savset_has(savset_hash(sav, strlen(sav), NULL));
            return g_roms[idx].has_sav;
         }
         g_savset_stats++;
      }
#endif
      g_roms[idx].has_sav = (signed char)(sceIoGetstat(sav, &st) >= 0);
   }
   return g_roms[idx].has_sav;
}

static const char *rom_pool_add(const char *s, size_t len)
{
   char *p;
   if (g_rom_pool_used + len + 1 > sizeof(g_rom_pool))
      return NULL;
   p = g_rom_pool + g_rom_pool_used;
   memcpy(p, s, len);
   p[len] = '\0';
   g_rom_pool_used += (unsigned)(len + 1);
   return p;
}

#ifdef VITA
static void rom_side_add(int c, const char *rel, const char *file,
                         unsigned size);
static void rom_side_prune_m3u(const char *dir, int start);
#endif

/* `rel` is "" at the top level, otherwise a path under roms/ with no leading
 * or trailing slash (under the extra folder being walked, on the Vita).
 * Directories are walked because sorting a library into folders is the
 * obvious thing to do with one, and 2.0 ignored every one. */
#ifdef VITA
/* ---- the first frame while the library is read (#17) --------------------
 * A cold cache walks every folder, and on a slow card that was a minute of
 * black screen (one report: 50.6 s on uma0:).  The walk now gives the screen
 * back about thirty times a second: a page that says what is happening, how
 * many games it has met and the last one, and CIRCLE stops it (the games
 * found so far are listed; that partial list is not cached, so the next visit
 * reads the card again).  A card that has not finished in SCAN_BUDGET_US is
 * stopped the same way.  A directory that does not answer cannot be
 * interrupted from here: an absent mount fails at once and is skipped. */
#define SCAN_UI_TICK_US     33000u
#define SCAN_BUDGET_US      240000000u
#define SCAN_RET_PROMOTE_US 250000u
static int         g_scan_active;      /* 1: interactive scan (Circle / budget active) */
static int         g_scan_ui;          /* 1: draw scan_ui_frame() while walking        */
static unsigned    g_scan_ui_t0, g_scan_ui_last, g_scan_ui_frames;
static int         g_scan_stop;        /* 1 player stopped it, 2 too slow              */
static unsigned    g_scan_first_us = (unsigned)-1, g_scan_input_us = (unsigned)-1;
static char        g_scan_last[48];    /* the latest game met                          */

static void scan_cancel_poll(void)
{
   unsigned now;
   if (!g_scan_active)
      return;
   now = sceKernelGetSystemTimeLow();
   if (g_scan_input_us == (unsigned)-1)
      g_scan_input_us = now - g_scan_ui_t0;
   if (!g_scan_stop && now - g_scan_ui_t0 > SCAN_BUDGET_US)
      g_scan_stop = 2;
   if (!g_scan_stop && pspcompat_pad_scan_cancel())
      g_scan_stop = 1;
}

static void scan_ui_frame(void)
{
   char msg[64];
   scan_cancel_poll();
   vid_overlay_begin(1);
   page(UI_APP_NAME, NULL);
   snprintf(msg, sizeof(msg), tr("ui.finding_games_found"), g_rom_found);
   vid_text_center(104, msg, C_SEL);
   vid_text_center(134, g_scan_last[0] ? g_scan_last : tr("ui.reading_the_memory_card"),
                   C_ITEM);
   vid_text_center(178, tr("ui.circle_stop_and_show_what_is"), C_ITEM);
   vid_overlay_end();
   sceDisplayWaitVblankStart();
   vid_swap();
   g_scan_ui_last = sceKernelGetSystemTimeLow();
   g_scan_ui_frames++;
   if (g_scan_first_us == (unsigned)-1)
      g_scan_first_us = g_scan_ui_last - g_scan_ui_t0;
}

static void scan_ui_tick(void)
{
   unsigned now;
   if (!g_scan_active)
      return;
   scan_cancel_poll();
   if (g_scan_stop)
      return;
   now = sceKernelGetSystemTimeLow();
   if (!g_scan_ui)
   {
      if (g_ret_on == 1 && now - g_scan_ui_t0 < SCAN_RET_PROMOTE_US)
      {
         ret_scan_tick();
         return;
      }
      g_scan_ui = 1;
   }
   if (g_scan_ui_frames && now - g_scan_ui_last < SCAN_UI_TICK_US)
      return;
   scan_ui_frame();
}

static int scan_cancel_check(void)
{
   scan_ui_tick();
   if (!g_scan_stop && pspcompat_pad_scan_cancel())
      g_scan_stop = 1;
   return g_scan_stop;
}
#endif

#ifdef VITA
/* Persistent ROM classification cache (<data_root>/cache/rommeta_v1.bin):
 * keeps archive console detection (.zip/.7z), Game Boy header kind (.gb/.gbc),
 * Mega Drive .bin/.md validation, and .m3u disc-list classification across cold
 * boots and external-player returns so slow uma0: cards avoid re-opening every
 * ROM on every startup. Keyed by 64-bit FNV-1a(full path) + size + mtime. */
#define ROMMETA_MAGIC   0x314D5256u /* "VRM1" */
#define ROMMETA_VERSION 1u
#define ROMMETA_CAP     16384u

enum {
   ROMMETA_F_ZIPC = 1u << 0,
   ROMMETA_F_GB   = 1u << 1,
   ROMMETA_F_BIN  = 1u << 2,
   ROMMETA_F_M3U  = 1u << 3
};
#define ROMMETA_FLAG_SEEN 0x80u /* in-memory only: visited during the current clean scan */

typedef struct {
   uint64_t path_hash;
   uint32_t size;
   uint32_t mtime_sig;
   int8_t   zipc;
   int8_t   gb_kind;
   int8_t   bin_ok;
   uint8_t  flags;
} rommeta_ent;

typedef struct {
   uint32_t magic;
   uint32_t version;
   uint32_t count;
   uint32_t reserved;
} rommeta_hdr;

static rommeta_ent *g_rommeta;
static unsigned     g_rommeta_n;
static int          g_rommeta_dirty;
static unsigned     g_rommeta_hits;
static unsigned     g_rommeta_misses;

static uint64_t rommeta_hash_path(const char *s)
{
   uint64_t h = 14695981039346656037ULL;
   while (*s)
   {
      h ^= (unsigned char)*s++;
      h *= 1099511628211ULL;
   }
   return h ? h : 1ULL;
}

static uint32_t rommeta_pack_mtime(const ScePspDateTime *dt)
{
   if (!dt)
      return 0;
   return ((uint32_t)(dt->year & 0x3Fu) << 26) |
          ((uint32_t)(dt->month & 0x0Fu) << 22) |
          ((uint32_t)(dt->day & 0x1Fu) << 17) |
          ((uint32_t)(dt->hour & 0x1Fu) << 12) |
          ((uint32_t)(dt->minute & 0x3Fu) << 6) |
          ((uint32_t)(dt->second & 0x3Fu));
}

static rommeta_ent *rommeta_find(uint64_t h, uint32_t size, uint32_t mtime_sig)
{
   size_t idx, probe;
   if (!g_rommeta)
      return NULL;
   idx = (size_t)(h & (ROMMETA_CAP - 1u));
   for (probe = 0; probe < ROMMETA_CAP; probe++)
   {
      rommeta_ent *e = &g_rommeta[(idx + probe) & (ROMMETA_CAP - 1u)];
      if (e->path_hash == 0)
         return NULL;
      if (e->path_hash == h && e->size == size && e->mtime_sig == mtime_sig)
      {
         e->flags |= ROMMETA_FLAG_SEEN;
         return e;
      }
   }
   return NULL;
}

static rommeta_ent *rommeta_upsert(uint64_t h, uint32_t size, uint32_t mtime_sig)
{
   size_t idx, probe;
   if (!g_rommeta)
      return NULL;
   idx = (size_t)(h & (ROMMETA_CAP - 1u));
   for (probe = 0; probe < ROMMETA_CAP; probe++)
   {
      rommeta_ent *e = &g_rommeta[(idx + probe) & (ROMMETA_CAP - 1u)];
      if (e->path_hash == 0)
      {
         if (g_rommeta_n >= (ROMMETA_CAP * 3u) / 4u)
            return NULL;
         e->path_hash = h;
         e->size = size;
         e->mtime_sig = mtime_sig;
         e->zipc = -1;
         e->gb_kind = 0;
         e->bin_ok = 0;
         e->flags = ROMMETA_FLAG_SEEN;
         g_rommeta_n++;
         g_rommeta_dirty = 1;
         return e;
      }
      if (e->path_hash == h)
      {
         if (e->size != size || e->mtime_sig != mtime_sig)
         {
            e->size = size;
            e->mtime_sig = mtime_sig;
            e->zipc = -1;
            e->gb_kind = 0;
            e->bin_ok = 0;
            e->flags = 0;
            g_rommeta_dirty = 1;
         }
         e->flags |= ROMMETA_FLAG_SEEN;
         return e;
      }
   }
   return NULL;
}

static int rommeta_path(char *out, size_t cap, const char *leaf)
{
   extern char g_dir_base[];
   int n = snprintf(out, cap, "%s/cache/%s", g_dir_base, leaf);
   return n > 0 && (size_t)n < cap ? 0 : -1;
}

static void rommeta_free(void)
{
   free(g_rommeta);
   g_rommeta = NULL;
   g_rommeta_n = 0;
   g_rommeta_dirty = 0;
}

static void rommeta_load(void)
{
   char path[PSP_FILE_PATH_CAP];
   FILE *f = NULL;
   rommeta_hdr hdr;
   rommeta_ent buf[256];
   uint32_t left;

   rommeta_free();
   g_rommeta_hits = 0;
   g_rommeta_misses = 0;
   g_rommeta = (rommeta_ent *)calloc(ROMMETA_CAP, sizeof(*g_rommeta));
   if (!g_rommeta)
      return;
   if (rommeta_path(path, sizeof(path), "rommeta_v1.bin") == 0)
      f = fopen(path, "rb");
   if (!f && rommeta_path(path, sizeof(path), "rommeta_v1.old") == 0)
      f = fopen(path, "rb");
   if (!f)
      return;
   if (fread(&hdr, sizeof(hdr), 1, f) != 1 ||
       hdr.magic != ROMMETA_MAGIC ||
       hdr.version != ROMMETA_VERSION ||
       hdr.count > (ROMMETA_CAP * 3u) / 4u)
   {
      fclose(f);
      return;
   }
   left = hdr.count;
   while (left > 0)
   {
      size_t chunk = left > 256u ? 256u : (size_t)left;
      size_t i;
      if (fread(buf, sizeof(buf[0]), chunk, f) != chunk)
      {
         memset(g_rommeta, 0, ROMMETA_CAP * sizeof(*g_rommeta));
         g_rommeta_n = 0;
         fclose(f);
         return;
      }
      for (i = 0; i < chunk; i++)
      {
         if (buf[i].path_hash != 0)
         {
            rommeta_ent *dst = rommeta_upsert(buf[i].path_hash,
                                              buf[i].size,
                                              buf[i].mtime_sig);
            if (dst)
            {
               *dst = buf[i];
               dst->flags &= (uint8_t)~ROMMETA_FLAG_SEEN;
            }
         }
      }
      left -= (uint32_t)chunk;
   }
   g_rommeta_dirty = 0;
   fclose(f);
}

static void rommeta_save(void)
{
   extern char g_dir_base[];
   char dir[PSP_FILE_PATH_CAP], tmp[PSP_FILE_PATH_CAP],
        path[PSP_FILE_PATH_CAP], old[PSP_FILE_PATH_CAP];
   rommeta_ent buf[256];
   rommeta_hdr hdr;
   SceIoStat st;
   FILE *f;
   size_t i, nb = 0;
   unsigned seen_n = 0;
   int rc = 0, had = 0;

   if (!g_rommeta || g_scan_stop || g_rom_scan_io_errors)
      return;
   for (i = 0; i < ROMMETA_CAP; i++)
   {
      if (g_rommeta[i].path_hash != 0 && (g_rommeta[i].flags & ROMMETA_FLAG_SEEN))
         seen_n++;
   }
   if (!g_rommeta_dirty && seen_n == g_rommeta_n)
      return;
   if (snprintf(dir, sizeof(dir), "%s/cache", g_dir_base) >= (int)sizeof(dir) ||
       rommeta_path(tmp, sizeof(tmp), "rommeta_v1.tmp") != 0 ||
       rommeta_path(path, sizeof(path), "rommeta_v1.bin") != 0 ||
       rommeta_path(old, sizeof(old), "rommeta_v1.old") != 0)
      return;
   sceIoMkdir(dir, 0777);
   f = fopen(tmp, "wb");
   if (!f)
      return;
   hdr.magic = ROMMETA_MAGIC;
   hdr.version = ROMMETA_VERSION;
   hdr.count = seen_n;
   hdr.reserved = 0;
   if (fwrite(&hdr, sizeof(hdr), 1, f) != 1)
      rc = -1;
   for (i = 0; rc == 0 && i < ROMMETA_CAP; i++)
   {
      rommeta_ent ent;
      if (g_rommeta[i].path_hash == 0 || !(g_rommeta[i].flags & ROMMETA_FLAG_SEEN))
         continue;
      ent = g_rommeta[i];
      ent.flags &= (uint8_t)~ROMMETA_FLAG_SEEN;
      buf[nb++] = ent;
      if (nb == 256u)
      {
         if (fwrite(buf, sizeof(buf[0]), nb, f) != nb)
            rc = -1;
         nb = 0;
      }
   }
   if (rc == 0 && nb > 0 && fwrite(buf, sizeof(buf[0]), nb, f) != nb)
      rc = -1;
   if (fclose(f) != 0)
      rc = -1;
   had = sceIoGetstat(path, &st) >= 0;
   if (rc == 0 && had)
   {
      sceIoRemove(old);
      if (sceIoRename(path, old) < 0)
         rc = -1;
   }
   if (rc == 0 && sceIoRename(tmp, path) < 0)
   {
      rc = -1;
      if (had)
         sceIoRename(old, path);
   }
   if (rc == 0 && had)
      sceIoRemove(old);
   if (rc != 0)
      sceIoRemove(tmp);
   else
      g_rommeta_dirty = 0;
   fe_evt("rommeta_save entries=%u rc=%d", seen_n, rc);
}

/* 2.0: a name ending ".bin" is a Genesis game only when the file's bytes say
 * so (SEGA at 0x100 or an SMD header): rom_bin_ok asks the app.  A ".md" is asked too: a README.md is not a game. */
static int ui_name_is_bin(const char *nm)
{
   size_t n = strlen(nm);
   return n > 3 && (!strcasecmp(nm + n - 4, ".bin") || !strcasecmp(nm + n - 3, ".md"));
}
static int rom_bin_ok(const char *dir, const char *nm,
                      uint32_t ent_size, uint32_t ent_mtime)
{
   char full[PSP_FILE_PATH_CAP];
   int fl = snprintf(full, sizeof(full), "%s/%s", dir, nm);
   uint64_t h;
   rommeta_ent *me;
   int ok;
   if (fl <= 0 || fl >= (int)sizeof(full))
      return 0;
   h = rommeta_hash_path(full);
   me = rommeta_find(h, ent_size, ent_mtime);
   if (me && (me->flags & ROMMETA_F_BIN))
   {
      g_rommeta_hits++;
      return me->bin_ok != 0;
   }
   g_rommeta_misses++;
   ok = ui_host_md_bin_ok(full) ? 1 : 0;
   scan_ui_tick();
   if (!g_scan_stop)
   {
      me = rommeta_upsert(h, ent_size, ent_mtime);
      if (me)
      {
         me->bin_ok = (int8_t)ok;
         me->flags |= ROMMETA_F_BIN;
         g_rommeta_dirty = 1;
      }
   }
   return ok;
}

/* A ".gb" or ".gbc" file goes to the Game Boy or Game Boy Color list its
 * cartridge header says (gbkind.h), unless gb_override.txt says otherwise;
 * the header is read once per file, not once per console asked. */
static char g_gb_memo[PSP_FILE_PATH_CAP];     /* the file decided last */
static int  g_gb_memo_kind;
static int rom_gb_match(const char *dir, const char *nm, fe_console_t c,
                        uint32_t ent_size, uint32_t ent_mtime)
{
   char full[PSP_FILE_PATH_CAP];
   int fl;
   if (c == FE_CONSOLE_SCD && pk_m3u_is_list(nm))
   {
      uint64_t h;
      rommeta_ent *me;
      int ok;
      /* an .m3u is a Sega CD game only when its lines name discs (not a
       * music playlist or another system's list) */
      if (!ui_rom_matches_console(nm, c))
         return 0;
      fl = snprintf(full, sizeof(full), "%s/%s", dir, nm);
      if (fl <= 0 || fl >= (int)sizeof(full))
         return 0;
      h = rommeta_hash_path(full);
      me = rommeta_find(h, ent_size, ent_mtime);
      if (me && (me->flags & ROMMETA_F_M3U))
      {
         g_rommeta_hits++;
         return me->bin_ok != 0;
      }
      g_rommeta_misses++;
      ok = pk_m3u_names_discs(full) ? 1 : 0;
      scan_ui_tick();
      if (!g_scan_stop)
      {
         me = rommeta_upsert(h, ent_size, ent_mtime);
         if (me)
         {
            me->bin_ok = (int8_t)ok;
            me->flags |= ROMMETA_F_M3U;
            g_rommeta_dirty = 1;
         }
      }
      return ok;
   }
   if ((c != FE_CONSOLE_GB && c != FE_CONSOLE_GBC) ||
       gbk_ext_kind(nm) == GBK_NONE)
      return ui_rom_matches_console(nm, c);
   fl = snprintf(full, sizeof(full), "%s/%s", dir, nm);
   if (fl <= 0 || fl >= (int)sizeof(full))
      return ui_rom_matches_console(nm, c);
   if (strcmp(g_gb_memo, full))
   {
      int ovr = gbk_override_for(full);
      if (ovr != GBK_NONE)
         g_gb_memo_kind = ovr;
      else
      {
         uint64_t h = rommeta_hash_path(full);
         rommeta_ent *me = rommeta_find(h, ent_size, ent_mtime);
         if (me && (me->flags & ROMMETA_F_GB))
         {
            g_rommeta_hits++;
            g_gb_memo_kind = me->gb_kind;
         }
         else
         {
            g_rommeta_misses++;
            g_gb_memo_kind = gbk_decide(full);
            scan_ui_tick();
            if (!g_scan_stop)
            {
               me = rommeta_upsert(h, ent_size, ent_mtime);
               if (me)
               {
                  me->gb_kind = (int8_t)g_gb_memo_kind;
                  me->flags |= ROMMETA_F_GB;
                  g_rommeta_dirty = 1;
               }
            }
         }
      }
      snprintf(g_gb_memo, sizeof(g_gb_memo), "%s", full);
   }
   return g_gb_memo_kind == (c == FE_CONSOLE_GBC ? GBK_GBC : GBK_GB);
}
#endif

#ifdef VITA
/* The discs an .m3u names (a Sega CD game on several discs) are not listed on their own: the .m3u is the game.  Before a folder is read for
 * games, the .m3u files in it are read and the full paths of their discs kept (a hash of each, lower case, folded: FAT does not tell
 * Disc.CUE from disc.cue); they stay for the folders below it and go when the folder is done.  A full table just stops hiding. */
#define M3U_HIDE_MAX 1024
static unsigned g_m3u_hide[M3U_HIDE_MAX];
static int g_m3u_hide_n;

static unsigned m3u_path_hash(const char *path)
{
   char low[PK_M3U_PATH + 8];
   size_t i;
   for (i = 0; path[i] && i + 1 < sizeof(low); i++)
      low[i] = (path[i] >= 'A' && path[i] <= 'Z') ? (char)(path[i] + 'a' - 'A') : path[i];
   low[i] = '\0';
   return (unsigned)fe_crc32(0, low, i) | 1u;
}

static int m3u_add_file(const char *dir, const char *name)
{
   static char list[PK_M3U_MAX_DISCS][PK_M3U_PATH];
   char full[PK_M3U_PATH];
   int fl = snprintf(full, sizeof(full), "%s/%s", dir, name);
   if (fl > 0 && fl < (int)sizeof(full))
   {
      int nd = pk_m3u_load(full, list, PK_M3U_MAX_DISCS, NULL, NULL), i;
      for (i = 0; i < nd && g_m3u_hide_n < M3U_HIDE_MAX; i++)
         g_m3u_hide[g_m3u_hide_n++] = m3u_path_hash(list[i]);
      return nd;
   }
   return 0;
}

static int m3u_hidden(const char *dir, const char *name)
{
   char full[PK_M3U_PATH];
   unsigned h;
   int i, fl;
   if (!g_m3u_hide_n || !pk_m3u_is_disc(name))
      return 0;
   fl = snprintf(full, sizeof(full), "%s/%s", dir, name);
   if (fl <= 0 || fl >= (int)sizeof(full))
      return 0;
   pk_m3u_fold(full);                 /* as the list's paths are (a doubled slash in the games folder's name) */
   h = m3u_path_hash(full);
   for (i = 0; i < g_m3u_hide_n; i++)
      if (g_m3u_hide[i] == h)
         return 1;
   return 0;
}

static void rom_prune_m3u_entries(const char *dir, rom_entry *entries,
                                  int start, int *count, int *found)
{
   int i, w = start;
   for (i = start; i < *count; i++)
      if (pk_m3u_is_disc(entries[i].base) && m3u_hidden(dir, entries[i].base))
      {
         if (*found > 0)
            (*found)--;
      }
      else
      {
         entries[w] = entries[i];
         entries[w].scan_order = (unsigned short)w;
         w++;
      }
   *count = w;
}
#endif

static void rom_scan_dir(const char *rel, int depth, int *n,
                         fe_console_t console)
{
#ifdef VITA
   const int hide_base = g_m3u_hide_n;
   const int n_start = *n;
   const int side_start = g_side[FE_CONSOLE_SCD].n;
   char **subs = NULL;
   int nsubs = 0, capsubs = 0, i;
#endif
   char dir[PSP_FILE_PATH_CAP];
   SceUID d;
   SceIoDirent ent;
   int read_rc;

   if (rel[0])
   {
      if (psp_rom_path_join(dir, sizeof(dir), SCAN_ROOT, rel) != 0)
      {
         g_rom_scan_path_errors++;
         fe_evt("rom_scan_skip reason=full_path_too_long rel=%s", rel);
         return;
      }
   }
   else
      snprintf(dir, sizeof(dir), "%s", SCAN_ROOT);

#ifdef VITA
   scan_ui_tick();
   if (g_scan_stop)
   {
      g_rom_scan_io_errors++;
      return;
   }
#endif
   d = sceIoDopen(dir);
   if (d < 0)
   {
#ifdef VITA
      g_rom_scan_io_errors++;
#endif
      return;
   }
   memset(&ent, 0, sizeof(ent));
#ifdef VITA
   if (g_dirset_n < sizeof(g_dirset) / sizeof(g_dirset[0]))
      g_dirset[g_dirset_n++] = savset_hash(dir, strlen(dir), NULL);
   else
      g_savset_full = 1;          /* more folders than it keeps: stat */
#endif
   while ((read_rc = sceIoDread(d, &ent)) > 0)
   {
#ifdef VITA
      scan_ui_tick();
      if (g_scan_stop)
      {
         g_rom_scan_io_errors++;     /* partial: never cached */
         break;
      }
#endif
      /* Memory Stick reports a directory in st_mode on some firmwares and
       * only in st_attr on others.  Test both, rather than pick one and find
       * out which from a bug report. */
      int is_dir = (ent.d_stat.st_mode & 0x1000) != 0 ||
                   (ent.d_stat.st_attr & 0x0010) != 0;
#ifdef VITA
      uint32_t ent_size = (uint32_t)ent.d_stat.st_size;
      uint32_t ent_mtime = rommeta_pack_mtime(&ent.d_stat.sce_st_mtime);
      if (!is_dir)
      {
         /* a battery file: remembered for rom_has_sav */
         size_t nl = strlen(ent.d_name);
         if (nl > 4 && (!strcasecmp(ent.d_name + nl - 4, ".sav") ||
                        !strcasecmp(ent.d_name + nl - 4, ".srm")) &&
             savset_put(savset_hash(dir, strlen(dir), ent.d_name)) != 0)
            g_savset_full = 1;   /* full: no answers from it, stat instead */
         if ((console == FE_CONSOLE_SCD || g_side[FE_CONSOLE_SCD].on) &&
             ent.d_name[0] != '.' && pk_m3u_is_list(ent.d_name))
         {
            char full[PSP_FILE_PATH_CAP];
            int fl = snprintf(full, sizeof(full), "%s/%s", dir, ent.d_name);
            if (fl > 0 && fl < (int)sizeof(full))
            {
               uint64_t h = rommeta_hash_path(full);
               rommeta_ent *me = rommeta_find(h, ent_size, ent_mtime);
               if (me && (me->flags & ROMMETA_F_M3U))
               {
                  g_rommeta_hits++;
                  if (me->bin_ok)
                     m3u_add_file(dir, ent.d_name);
               }
               else
               {
                  int has_discs = m3u_add_file(dir, ent.d_name) > 0 ? 1 : 0;
                  g_rommeta_misses++;
                  scan_ui_tick();
                  if (!g_scan_stop)
                  {
                     me = rommeta_upsert(h, ent_size, ent_mtime);
                     if (me)
                     {
                        me->bin_ok = (int8_t)has_discs;
                        me->flags |= ROMMETA_F_M3U;
                        g_rommeta_dirty = 1;
                     }
                  }
               }
               if (g_scan_stop)
               {
                  g_rom_scan_io_errors++;
                  break;
               }
            }
         }
      }
#endif
#ifdef VITA
      /* A game in a .zip or .7z: the console of the cartridge inside it (the
       * host's zip reader, ui_host_zip_console); -1 for every other file. */
      int zipc = -1;
      {
         size_t nl = strlen(ent.d_name);
         if (!is_dir && ent.d_name[0] != '.' && nl > 3 &&
             ((nl > 4 && !strcasecmp(ent.d_name + nl - 4, ".zip")) ||
              !strcasecmp(ent.d_name + nl - 3, ".7z")))
         {
            char full[PSP_FILE_PATH_CAP];
            int fl = snprintf(full, sizeof(full), "%s/%s", dir, ent.d_name);
            if (fl > 0 && fl < (int)sizeof(full))
            {
               uint64_t h = rommeta_hash_path(full);
               rommeta_ent *me = rommeta_find(h, ent_size, ent_mtime);
               if (me && (me->flags & ROMMETA_F_ZIPC))
               {
                  g_rommeta_hits++;
                  zipc = me->zipc;
               }
               else
               {
                  g_rommeta_misses++;
                  zipc = ui_host_zip_console(full,
                                             (unsigned)ent.d_stat.st_size);
                  scan_ui_tick();
                  if (g_scan_stop)
                  {
                     g_rom_scan_io_errors++;
                     break;
                  }
                  me = rommeta_upsert(h, ent_size, ent_mtime);
                  if (me)
                  {
                     me->zipc = (int8_t)zipc;
                     me->flags |= ROMMETA_F_ZIPC;
                     g_rommeta_dirty = 1;
                  }
               }
            }
         }
      }
/* (a ".bin" is a Genesis game only when its bytes say so: ui_host_md_bin_ok) */
#define ROM_MATCH(nm, c) (zipc >= 0 ? zipc == (int)(c) \
                                    : rom_gb_match(dir, (nm), (c), ent_size, ent_mtime) && \
                                      (!ui_name_is_bin(nm) || rom_bin_ok(dir, (nm), ent_size, ent_mtime)))
      int match = 0;
#endif

      if (is_dir)
      {
         /* Skips "." and ".." and anything else dot-prefixed, which on a
          * stick that has been near a Mac means __MACOSX and .Trashes. */
         if (depth > 1 && ent.d_name[0] != '.')
         {
            char sub[PSP_ROM_REL_PATH_CAP];
            int sub_len;
            if (rel[0])
               sub_len = snprintf(sub, sizeof(sub), "%s/%s", rel, ent.d_name);
            else
               sub_len = snprintf(sub, sizeof(sub), "%s", ent.d_name);
            if (sub_len < 0 || (size_t)sub_len >= sizeof(sub))
            {
               g_rom_scan_path_errors++;
               fe_evt("rom_scan_skip reason=relative_path_too_long dir=%s",
                      ent.d_name);
            }
            else
            {
#ifdef VITA
               /* Defer recursing until this folder's single pass finishes so any
                * .m3u in this folder is already in g_m3u_hide for subdirs. */
               if (nsubs >= capsubs)
               {
                  int ncap = capsubs ? capsubs * 2 : 16;
                  char **grown = (char **)realloc(subs, (size_t)ncap * sizeof(char *));
                  if (grown)
                  {
                     subs = grown;
                     capsubs = ncap;
                  }
               }
               if (nsubs < capsubs)
               {
                  char *copy = (char *)malloc((size_t)sub_len + 1);
                  if (copy)
                  {
                     memcpy(copy, sub, (size_t)sub_len + 1);
                     subs[nsubs++] = copy;
                  }
               }
#else
               rom_scan_dir(sub, depth - 1, n, console);
#endif
            }
         }
      }
#ifdef VITA
      /* (a disc an .m3u names: the .m3u is the game).  Checked here when an
       * .m3u was already seen, and pruned once after the single pass if an .m3u
       * appeared later in the same directory. */
      else if ((console == FE_CONSOLE_SCD || g_side[FE_CONSOLE_SCD].on) &&
               pk_m3u_is_disc(ent.d_name) &&
               g_m3u_hide_n && m3u_hidden(dir, ent.d_name))
      {
      }
      /* A hidden file is not a game.  On a card a Mac has written, every
       * Game.gba comes with a ._Game.gba of 4 KB beside it (AppleDouble). */
      else if (ent.d_name[0] != '.' && !(match = ROM_MATCH(ent.d_name, console)))
      {
         /* (another console's game: into its own list, rom_side_add) */
         int c;
         if (g_scan_stop)
         {
            g_rom_scan_io_errors++;
            break;
         }
         for (c = 0; c < FE_CONSOLE_COUNT; c++)
         {
            if (c != (int)console && g_side[c].on &&
                ROM_MATCH(ent.d_name, (fe_console_t)c))
            {
               rom_side_add(c, rel, ent.d_name, (unsigned)ent.d_stat.st_size);
               break;
            }
            if (g_scan_stop)
               break;
         }
         if (g_scan_stop)
         {
            g_rom_scan_io_errors++;
            break;
         }
      }
      else if (ent.d_name[0] != '.' && match)
#undef ROM_MATCH
#else
      else if (ui_rom_matches_console(ent.d_name, console))
#endif
      {
#ifdef VITA
         if (g_scan_stop)
         {
            g_rom_scan_io_errors++;
            break;
         }
#endif
         g_rom_found++;
#ifdef VITA
         if (!g_scan_active)
            ret_scan_tick();
         snprintf(g_scan_last, sizeof(g_scan_last), "%s", ent.d_name);
#else
         ret_scan_tick();
#endif
         if (*n < BROWSER_MAX)
         {
            char        path[PSP_ROM_REL_PATH_CAP];
            const char *stored;
            int         plen;

#ifdef VITA
            if (g_scan_extra)      /* the whole path: it names its folder */
               plen = snprintf(path, sizeof(path), "%s/%s%s%s", g_scan_root,
                               rel, rel[0] ? "/" : "", ent.d_name);
            else
#endif
            if (rel[0])
               plen = snprintf(path, sizeof(path), "%s/%s", rel, ent.d_name);
            else
               plen = snprintf(path, sizeof(path), "%s", ent.d_name);

            if (plen > 0 && plen < (int)sizeof(path) &&
                (stored = rom_pool_add(path, (size_t)plen)) != NULL)
            {
               const char *slash = strrchr(stored, '/');
               g_roms[*n].name    = stored;
               g_roms[*n].base    = slash ? slash + 1 : stored;
               g_roms[*n].size    = (unsigned)ent.d_stat.st_size;
               g_roms[*n].has_sav = -1;
               g_roms[*n].is_fav  = 0;       /* favs_mark() after the sort */
               g_roms[*n].scan_order = (unsigned short)*n;
               (*n)++;
            }
            else if (plen < 0 || plen >= (int)sizeof(path))
            {
               g_rom_scan_path_errors++;
               fe_evt("rom_scan_skip reason=relative_path_too_long file=%s",
                      ent.d_name);
            }
         }
      }
      memset(&ent, 0, sizeof(ent));
   }
#ifdef VITA
   if (read_rc < 0)
      g_rom_scan_io_errors++;
#endif
   sceIoDclose(d);
#ifdef VITA
   if (g_m3u_hide_n > hide_base)
   {
      if (console == FE_CONSOLE_SCD)
         rom_prune_m3u_entries(dir, g_roms, n_start, n, &g_rom_found);
      if (g_side[FE_CONSOLE_SCD].on)
         rom_side_prune_m3u(dir, side_start);
   }
   for (i = 0; i < nsubs; i++)
   {
      if (!g_scan_stop)
         rom_scan_dir(subs[i], depth - 1, n, console);
      free(subs[i]);
   }
   free(subs);
   g_m3u_hide_n = hide_base;
#endif
}

static int rom_entry_less(const rom_entry *a, const rom_entry *b)
{
   int by_name = strcasecmp(a->base, b->base);
   return by_name < 0 || (by_name == 0 && a->scan_order < b->scan_order);
}

#ifdef VITA
static inline unsigned rom_entries_crc(const rom_entry *a, int n)
{
   unsigned crc = 0;
   int i;
   for (i = 0; i < n; i++)
   {
      crc = fe_crc32(crc, a[i].name, strlen(a[i].name));
      crc = fe_crc32(crc, "\n", 1);
   }
   return crc;
}

static inline unsigned rom_list_crc(int n)
{
   return rom_entries_crc(g_roms, n);
}
#endif

static void rom_heap_sift_down(rom_entry *a, int root, int end)
{
   while (root * 2 + 1 < end)
   {
      int child = root * 2 + 1;
      rom_entry tmp;
      if (child + 1 < end && rom_entry_less(&a[child], &a[child + 1]))
         child++;
      if (!rom_entry_less(&a[root], &a[child]))
         return;
      tmp = a[root];
      a[root] = a[child];
      a[child] = tmp;
      root = child;
   }
}

/* In-place heap sort by basename. The old insertion sort could compare and
 * shift roughly half a million entries for a full, reverse-ish 1024-ROM
 * library. Heap sort uses O(n log n) comparisons and no extra BSS/heap. The
 * scan ordinal preserves traversal order for equal basenames. */
static void rom_sort_entries(rom_entry *a, int n)
{
   int start, end;
   for (start = n / 2 - 1; start >= 0; start--)
      rom_heap_sift_down(a, start, n);
   for (end = n - 1; end > 0; end--)
   {
      rom_entry tmp = a[0];
      a[0] = a[end];
      a[end] = tmp;
      rom_heap_sift_down(a, 0, end);
   }
}

static void rom_sort(int n)
{
   rom_sort_entries(g_roms, n);
}

#ifdef VITA
typedef struct
{
   int valid, n, found;
   unsigned used, path_errors, roots_key;
   unsigned revision;            /* g_rom_view_revision of the stored scan */
   char root[PSP_FILE_PATH_CAP];
   rom_entry entries[BROWSER_MAX];
   char pool[ROM_POOL_BYTES];
} rom_cache;
static rom_cache g_rom_cache[FE_CONSOLE_COUNT];

static unsigned rom_roots_key(void)
{
   unsigned key = 0;
   int i;
   for (i = 0; i < ui_host_extra_roots(); i++)
   {
      const char *root = ui_host_extra_root(i);
      if (root)
         key = fe_crc32(key, root, strlen(root) + 1);
   }
   return key;
}

static void rom_cache_clear(void)
{
   int c;
   for (c = 0; c < FE_CONSOLE_COUNT; c++)
      g_rom_cache[c].valid = 0;
}

static void rom_cache_store(int n, fe_console_t console)
{
   rom_cache *cache;
   int i;
   if ((unsigned)console >= FE_CONSOLE_COUNT || n < 0)
      return;
   cache = &g_rom_cache[console];
   cache->valid = 0;
   if (g_rom_scan_path_errors || g_rom_scan_io_errors || g_scan_stop)
      return;
   cache->n = n;
   cache->found = g_rom_found;
   cache->path_errors = g_rom_scan_path_errors;
   cache->used = g_rom_pool_used;
   cache->roots_key = rom_roots_key();
   cache->revision = g_rom_view_revision;
   snprintf(cache->root, sizeof(cache->root), "%s", g_rom_root);
   memcpy(cache->pool, g_rom_pool, cache->used);
   for (i = 0; i < n; i++)
   {
      cache->entries[i] = g_roms[i];
      cache->entries[i].name = cache->pool + (g_roms[i].name - g_rom_pool);
      cache->entries[i].base = cache->pool + (g_roms[i].base - g_rom_pool);
   }
   cache->valid = 1;
}
#endif

#ifdef VITA
/* Another console's game met on this walk: into that console's rom_cache,
 * named exactly as rom_scan_dir names its own. */
static void rom_side_add(int c, const char *rel, const char *file,
                         unsigned size)
{
   rom_cache *cache = &g_rom_cache[c];
   char path[PSP_ROM_REL_PATH_CAP];
   int plen;
   g_side[c].found++;
   if (g_side[c].n >= BROWSER_MAX)
      return;
   if (g_scan_extra)
      plen = snprintf(path, sizeof(path), "%s/%s%s%s", g_scan_root,
                      rel, rel[0] ? "/" : "", file);
   else if (rel[0])
      plen = snprintf(path, sizeof(path), "%s/%s", rel, file);
   else
      plen = snprintf(path, sizeof(path), "%s", file);
   if (plen < 0 || plen >= (int)sizeof(path))
   {
      g_side[c].path_errors++;
      return;
   }
   if (g_side[c].used + (unsigned)plen + 1 <= sizeof(cache->pool))
   {
      char *stored = cache->pool + g_side[c].used;
      const char *slash;
      rom_entry *e = &cache->entries[g_side[c].n];
      memcpy(stored, path, (size_t)plen + 1);
      g_side[c].used += (unsigned)plen + 1;
      slash = strrchr(stored, '/');
      e->name = stored;
      e->base = slash ? slash + 1 : stored;
      e->size = size;
      e->has_sav = -1;
      e->is_fav = 0;
      e->scan_order = (unsigned short)g_side[c].n;
      g_side[c].n++;
   }
}

static void rom_side_prune_m3u(const char *dir, int start)
{
   rom_cache *sc = &g_rom_cache[FE_CONSOLE_SCD];
   rom_prune_m3u_entries(dir, sc->entries, start,
                         &g_side[FE_CONSOLE_SCD].n,
                         &g_side[FE_CONSOLE_SCD].found);
}

/* The walk is over: each other console's list, sorted, is its cache (when
 * the walk read every folder whole). */
static void rom_side_finish(void)
{
   int c;
   for (c = 0; c < FE_CONSOLE_COUNT; c++)
   {
      rom_cache *cache = &g_rom_cache[c];
      if (!g_side[c].on)
         continue;
      g_side[c].on = 0;
      cache->valid = 0;
      if (g_rom_scan_path_errors || g_rom_scan_io_errors || g_scan_stop ||
          g_side[c].path_errors)
         continue;
      rom_sort_entries(cache->entries, g_side[c].n);
      cache->n = g_side[c].n;
      cache->found = g_side[c].found;
      cache->path_errors = 0;
      cache->used = g_side[c].used;
      cache->roots_key = rom_roots_key();
      cache->revision = ++g_rom_rev_seq;
      snprintf(cache->root, sizeof(cache->root), "%s", g_rom_root);
      cache->valid = 1;
      fe_evt("rom_scan_side console=%d n=%d found=%d crc=%08x", c, cache->n,
             cache->found, rom_entries_crc(cache->entries, cache->n));
   }
}
#endif

static int rom_scan(const char *rom_dir, fe_console_t console)
{
   int n = 0;
#ifdef VITA
   unsigned began = sceKernelGetSystemTimeLow(), walked;
   int c;
   g_rom_view_revision = ++g_rom_rev_seq;
   g_rom_scan_io_errors = 0;
   savset_clear();             /* this walk sees every folder again */
   for (c = 0; c < FE_CONSOLE_COUNT; c++)
   {
      memset(&g_side[c], 0, sizeof(g_side[c]));
      g_side[c].on = c != (int)console;
      if (g_side[c].on)
         g_rom_cache[c].valid = 0;   /* refilled by this walk, or not used */
   }
   FE_EVT_ONLY(began);
   FE_EVT_ONLY(walked);
#endif

   g_rom_pool_used = 0;
   g_rom_found     = 0;
   g_rom_scan_path_errors = 0;
#ifdef VITA
   if (!g_scan_active)
      g_scan_stop = 0;
   g_scan_last[0] = '\0';
   g_gb_memo[0] = '\0';
   {
      extern char g_dir_base[];
      char ovr[PSP_FILE_PATH_CAP];
      if (snprintf(ovr, sizeof(ovr), "%s/gb_override.txt", g_dir_base) <
          (int)sizeof(ovr))
         (void)gbk_overrides_load(ovr);
      else
         gbk_overrides_clear();
   }
#endif
   {
      int root_len = snprintf(g_rom_root, sizeof(g_rom_root), "%s", rom_dir);
      if (root_len < 0 || (size_t)root_len >= sizeof(g_rom_root))
      {
         g_rom_root[0] = '\0';
#ifdef VITA
         memset(g_side, 0, sizeof(g_side));
#endif
         return -1;
      }
   }

#ifdef VITA
   g_scan_extra = 0;
   snprintf(g_scan_root, sizeof(g_scan_root), "%s", g_rom_root);
   rommeta_load();
#endif
   rom_scan_dir("", ROM_SCAN_DEPTH, &n, console);

#ifdef VITA
   /* The extra folders, after roms/ (so on a full list it is the extras
    * that are cut, never the library the player put in roms/). */
   {
      int roots = ui_host_extra_roots(), k, found0, n0;
      if (roots > 0)
         fe_evt("rom_scan_root path=\"%s\" found=%d listed=%d", g_rom_root,
                g_rom_found, n);
      for (k = 0; k < roots && !g_scan_stop; k++)
      {
         const char *root = ui_host_extra_root(k);
         found0 = g_rom_found;
         n0 = n;
         FE_EVT_ONLY(found0);
         FE_EVT_ONLY(n0);
         if (!root || !root[0] ||
             snprintf(g_scan_root, sizeof(g_scan_root), "%s", root) >=
                (int)sizeof(g_scan_root))
            continue;
         g_scan_extra = 1;
         rom_scan_dir("", ROM_SCAN_DEPTH, &n, console);
         fe_evt("rom_scan_root path=\"%s\" found=%d listed=%d", root,
                g_rom_found - found0, n - n0);
      }
      g_scan_extra = 0;
   }
#endif

   /* Sort after collecting the full tree: truncating before sorting was the
    * original 2.0 browser bug. */
#ifdef VITA
   walked = sceKernelGetSystemTimeLow();
#endif
   rom_sort(n);
#ifdef VITA
   rom_side_finish();
   rommeta_save();
   fe_evt("rommeta_cache entries=%u hits=%u misses=%u", g_rommeta_n,
          g_rommeta_hits, g_rommeta_misses);
   rommeta_free();
   fe_evt("rom_scan_time console=%d n=%d walk_us=%u sort_us=%u total_us=%u",
          (int)console, n, walked - began,
          sceKernelGetSystemTimeLow() - walked,
          sceKernelGetSystemTimeLow() - began);
   fe_evt("savset names=%u dirs=%u full=%d hits=%u stats=%u", g_savset_n,
          g_dirset_n, g_savset_full, g_savset_hits, g_savset_stats);
   /* With extra folders: what the whole list came to, so that a test can
    * check it is complete and in order (a CRC of the names, in list order,
    * each followed by a newline). */
   if (ui_host_extra_roots() > 0)
      fe_evt("rom_scan_done console=%d n=%d found=%d crc=%08x", (int)console,
             n, g_rom_found, rom_list_crc(n));
   rom_cache_store(n, console);
#endif
   return n;
}

#ifdef VITA
/* Names in each cached tab own their pool; active pointers are rebased on
 * restore. Saves and favourites are intentionally checked afresh. */
static int rom_scan_cached(const char *rom_dir, fe_console_t console)
{
   rom_cache *cache;
   int i;
   if ((unsigned)console >= FE_CONSOLE_COUNT)
      return -1;
   cache = &g_rom_cache[console];
   if (!cache->valid || strcmp(cache->root, rom_dir) ||
       cache->roots_key != rom_roots_key())
      return rom_scan(rom_dir, console);
   memcpy(g_rom_pool, cache->pool, cache->used);
   for (i = 0; i < cache->n; i++)
   {
      g_roms[i] = cache->entries[i];
      g_roms[i].name = g_rom_pool + (cache->entries[i].name - cache->pool);
      g_roms[i].base = g_rom_pool + (cache->entries[i].base - cache->pool);
      g_roms[i].has_sav = -1;
      g_roms[i].is_fav = 0;
   }
   snprintf(g_rom_root, sizeof(g_rom_root), "%s", cache->root);
   g_rom_pool_used = cache->used;
   g_rom_found = cache->found;
   g_rom_scan_path_errors = cache->path_errors;
   g_rom_scan_io_errors = 0;
   /* The very list that scan made: its revision, not a new one, so the
    * cover fetcher is not handed the whole library again (and does not
    * restart its pass over the card) every time a game ends. */
   g_rom_view_revision = cache->revision;
   fe_evt("rom_cache_hit console=%d n=%d", (int)console, cache->n);
   return cache->n;
}

/* The scan the browser opens on: the first frame is on screen at once, the
 * walk keeps drawing and reading the pad (scan_ui_tick), and the three times
 * are logged: boot_times first_frame_ms= input_ms= library_ready_ms= (from
 * the browser's start; a list already cached has no walk and no page). */
static int rom_scan_boot(const char *rom_dir, fe_console_t console)
{
   unsigned t0 = sceKernelGetSystemTimeLow(), done;
   int n, hit = (unsigned)console < FE_CONSOLE_COUNT &&
                g_rom_cache[console].valid &&
                !strcmp(g_rom_cache[console].root, rom_dir) &&
                g_rom_cache[console].roots_key == rom_roots_key();
   g_scan_first_us = g_scan_input_us = (unsigned)-1;
   g_scan_ui_frames = 0;
   g_scan_stop = 0;
   g_scan_active = !hit;
   /* On a cold walk, keep the held game frame for SCAN_RET_PROMOTE_US when
    * returning in-process (g_ret_on == 1) so short walks stay seamless, while
    * polling Circle from entry 0 and switching to the scan screen if the walk
    * lingers.  Cold boot (g_ret_on == 0) and external player return (g_ret_on
    * == 2, fading in from black) show the scan screen immediately. */
   g_scan_ui = !hit && g_ret_on != 1;
   g_scan_ui_t0 = t0;
   if (g_scan_active)
   {
      g_rom_found = 0;
      g_scan_last[0] = '\0';
      pspcompat_pad_scan_cancel_begin();
      if (g_scan_ui)
         scan_ui_frame();                 /* before the first directory is opened */
      else
         scan_cancel_poll();
   }
   n = rom_scan_cached(rom_dir, console);
   g_scan_active = 0;
   g_scan_ui = 0;
   done = sceKernelGetSystemTimeLow() - t0;
   fe_evt("boot_times first_frame_ms=%u input_ms=%u library_ready_ms=%u "
          "walked=%d stopped=%d frames=%u",
          g_scan_first_us == (unsigned)-1 ? 0u : g_scan_first_us / 1000u,
          g_scan_input_us == (unsigned)-1 ? 0u : g_scan_input_us / 1000u,
          done / 1000u, !hit, g_scan_stop, g_scan_ui_frames);
   if (g_scan_stop)
   {
      g_prev_pad |= PSP_CTRL_CIRCLE | PSP_CTRL_CROSS;
      osd_toast(g_scan_stop == 1 ? tr("toast.scan_stopped_showing_what_was_found")
                                 : tr("toast.the_card_is_slow_showing_what"));
   }
   return n;
}
#else
#define rom_scan_cached rom_scan
#endif

/* ---- box art -------------------------------------------------------------
 *
 * Box art is PORTRAIT (a GBA box is roughly 5:7), and it used to be squashed
 * into a 112-square and then, in the marquee shell, stretched 4.3x to fill
 * the screen.  Both are gone: art keeps its aspect, and there are two tiers
 * so neither view is fed a texture built for the other.
 *
 *   THUMB  128x176 inside a 128x256 texture (GE demands power-of-two dims),
 *          64 KiB a slot.  Ten slots is a screenful plus what you are about
 *          to scroll onto.
 *   HERO   256x358 inside a 256x512 texture, 256 KiB, exactly one of them,
 *          rebuilt when the selection settles.  The marquee draws it at
 *          480 wide -- a 1.9x stretch instead of 4.3x.
 *
 * Both are freed when the browser exits, so this pool costs the running
 * emulator nothing.
 *
 * SOURCE FILES: `<appdir>/boxart/<rom-name-minus-.gba>.<ext>`, tried as .png
 * then .jpg then .bmp.  PNG/JPEG go through stb_image (whole-file decode);
 * BMP keeps the old row-streaming reader, which needs no buffer at all.
 * Feed it the highest-resolution scan you have: the resampler below is a BOX
 * FILTER, so a 1000px source genuinely looks better than a 200px one.  Point
 * sampling a big scan down to 176px aliases so badly it looks WORSE than a
 * small source, which is the trap the previous version fell into.
 */
/* ART_W x ART_H is the cover panel in LOGICAL pixels on both consoles.
 * ART_PX_W x ART_PX_H is the box a cover is decoded into, in TEXELS, inside
 * an ART_TEX_W x ART_TEX_H allocation.  On the PSP the two are the same
 * thing.  On the Vita the panel is 256x320 native pixels and memory is
 * plentiful, so a cover is decoded at up to that size -- 1:1 on screen when
 * the source has the pixels -- and never ENLARGED at decode: a smaller
 * source (a PSP art pack's 128-px .565, a small PNG) is stored at its own
 * size and the GPU's bilinear filter scales it when it is drawn. */
#ifdef VITA
/* The Shelf's panel is 16 logical rows SHORTER here: 128x160.  On the PSP a
 * full-height (5:7) cover, and the no-art card, put the two caption lines
 * under them at y = 226 and 244 -- the second one across the footer rule and
 * its hints.  At 160 the captions end at 244, clear of the rule at 246. */
#define ART_TEX_W   256
#define ART_TEX_H   320
#define ART_PX_W    256
#define ART_PX_H    320
#define ART_W       128
#define ART_H       160
#else
#define ART_TEX_W   128
#define ART_TEX_H   256
#define ART_PX_W    128
#define ART_PX_H    176
#define ART_W       128
#define ART_H       176
#endif
/* HERO TEXTURE SIZE IS CHOSEN AT RUNTIME.
 *
 * The GE samples power-of-two textures only, and the PSP screen is 480x272 --
 * not a power of two in either axis.  A 512x512 texture is the smallest that
 * holds a full-screen image, so pre-composed art lands in it at NATIVE size
 * and is drawn 1:1: no downsample, no upscale, exactly the pixels the artist
 * made.  It costs 512 KiB.
 *
 * A 256x256 texture costs 128 KiB but forces 480 -> 256 -> 480, which is two
 * lossy resamples and visibly soft.  It exists only as the fallback.
 *
 * WHICH ONE IS NOT DECIDED BY CONSOLE MODEL.  A PSP-1000 has half the RAM of
 * a 2000/3000/Go, so model would be a fair proxy -- but only a proxy.  What
 * actually matters is whether half a megabyte is available CONTIGUOUSLY at
 * this moment, and a field log has shown max_block as low as 196 KiB on a
 * 64 MB console.  So ask the allocator, which answers the real question and
 * also covers the fragmented case model detection would miss. */
#ifdef VITA
/* The Vita's screen is 960x544: hero art is held at up to that (a 1024
 * square, 2 MiB), the cover-derived backdrop at up to 512x716, and -- as
 * with the covers -- nothing is enlarged at decode, so a PSP pack's 480x272
 * hero is kept as it is and drawn filtered. */
#define HERO_TEX_BIG    1024
#define HERO_TEX_SMALL  512
#define HERO_W      512
#define HERO_H      716
#define HERO_SCR_W  960
#else
#define HERO_TEX_BIG    512
#define HERO_TEX_SMALL  256
#define HERO_W      256
#define HERO_H      358
#define HERO_SCR_W  480
#endif
#define ART_SLOTS   10

/* THE 32 MB CONSOLE IS THE ONE THAT MATTERS.  A PSP-1000 has half the RAM of
 * a 2000/3000, and this pool is the largest thing the frontend allocates
 * outside the core.  Ten thumbs is 640 KiB, the hero another 256 KiB, and a
 * PNG decode transiently wants the file plus w*h*3 on top -- comfortably over
 * a megabyte at the worst moment.  A field log showed max_block=200704 while
 * the hero alone asks for 256 KiB contiguous, so "there is plenty of RAM" was
 * never true; it was only ever true on the 64 MB unit this was tested on.
 *
 * So every allocation here is CONDITIONAL on the console being able to spare
 * it, and every failure degrades to no-art rather than to a wedged browser. */
/* NO PRE-FLIGHT BUDGET CHECK.  There was one, and it broke all box art.
 *
 * It asked sceKernelTotalFreeMemSize()/MaxFreeMemSize() whether an allocation
 * would fit.  Those report the KERNEL PARTITION, but main_psp.c declares
 * PSP_HEAP_SIZE_KB(-1024) -- "give the heap everything except 1 MB" -- so
 * malloc draws from a pool those functions do not describe.  They returned a
 * constant ~750 KB no matter how much heap was free, and a 2 MB floor on top
 * of that denied every request, down to a 64 KB thumbnail.  Observed live:
 * "art_budget deny want=65536 block=524288 free=765952", repeated for every
 * cover in the library.
 *
 * The allocation IS the test.  memalign returns NULL when it cannot be
 * satisfied, every caller here already handles NULL by degrading to no art,
 * and that path costs nothing when memory is plentiful. */

/* Decode ceiling.  A 2000x2800 scan is 16 MB decoded, which the browser can
 * afford but nothing is gained by it; stb is asked to fail beyond this so a
 * pathological file cannot take the frontend down with it. */
#define ART_SRC_MAX_PX (1600 * 1600)

/* aw/ah is the sub-rect actually filled.  Box-art scans are not all the
 * same shape -- libretro boxarts are square, a real scan is 5:7 -- so the
 * image is fitted INSIDE the panel at its own aspect and the caller is
 * told what it got.  Stretching every cover to one frame is what makes a
 * gallery look wrong without the eye being able to say why. */
typedef struct { int rom_idx; int state; int aw, ah; uint16_t *tex; } art_slot;
static art_slot g_art[ART_SLOTS];
static int g_art_clock;
static uint16_t *g_hero;
static int g_hero_idx = -1;
static int g_hero_state;
static int g_hero_tex;          /* edge of the allocated texture, 512 or 256 */
static int g_hero_w, g_hero_h;
/* 1 when the backdrop came from hero/ -- artwork a person composed FOR this
 * shell, already dark and already quiet on the left.  The heavy scrim exists
 * to beat raw box art into something text can sit on; applying it to art that
 * has already been treated crushes it to black. */
static int g_hero_precomposed;

#ifdef VITA
static void home_free(void);              /* vita/ui_vita_home.h */
static void home_reset(void);
static void home_empty(const char *rom_dir, int n_scan);
static int home_cached_states(int rom);
static int home_states_known_empty(int rom);
static void home_state_invalidate(int rom);
static void home_modal_enter(void);
static void home_modal_leave(int artwork_may_change);

/* ---- art directory filename-presence cache (Vita FAT32) -------------------
 * A negative sceIoGetstat() in a large FAT32 art directory (boxart/, hero/,
 * cache/boxart/, cache/hero/) walks the entire directory cluster chain (~2 s
 * per miss, 7-14 probes per art_load_any()).  Lazily scan each of the 4 art
 * directories once with sceIoDopen/sceIoDread and keep a sorted array of
 * 64-bit FNV-1a hashes of lowercased filenames so missing files take 0
 * syscalls.  Updated on art_cache_565() writes, synced against artfetch /
 * custom-cover changes, and freed by art_free_all() before fe_host_boot(). */
enum
{
   ART_DIR_CACHE_HERO = 0,
   ART_DIR_HERO,
   ART_DIR_CACHE_BOXART,
   ART_DIR_BOXART,
   ART_DIR_COUNT
};
#define ART_DIR_MAX_ENTRIES 65536u

typedef struct
{
   int       valid;
   uint64_t *hashes;
   size_t    count;
   size_t    cap;
} art_dir_cache;

static art_dir_cache g_art_dc[ART_DIR_COUNT];
static void art_dir_cache_sync(void);

static uint64_t art_fnv64_lower(const char *s)
{
   uint64_t h = 14695981039346656037ull;
   for (; *s; s++)
   {
      unsigned char c = (unsigned char)*s;
      if (c >= 'A' && c <= 'Z')
         c = (unsigned char)(c + 32);
      h = (h ^ (uint64_t)c) * 1099511628211ull;
   }
   return h;
}

static int art_fnv64_cmp(const void *a, const void *b)
{
   uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y ? 1 : 0;
}

static int art_dir_id(const char *dir, int in_cache)
{
   if (!dir)
      return -1;
   if (!strcmp(dir, "hero"))
      return in_cache ? ART_DIR_CACHE_HERO : ART_DIR_HERO;
   if (!strcmp(dir, "boxart"))
      return in_cache ? ART_DIR_CACHE_BOXART : ART_DIR_BOXART;
   return -1;
}

static int art_dir_path(int id, char *out, size_t sz)
{
   static const char *const rel[ART_DIR_COUNT] = {
      SIDECAR_ART_CACHE "/hero",
      "hero",
      SIDECAR_ART_CACHE "/boxart",
      "boxart"
   };
   int n;
   if (id < 0 || id >= ART_DIR_COUNT)
      return -1;
   n = snprintf(out, sz, "%s/%s", g_dir_base, rel[id]);
   return (n > 0 && (size_t)n < sz) ? 0 : -1;
}

static void art_dir_cache_invalidate(void)
{
   int i;
   for (i = 0; i < ART_DIR_COUNT; i++)
   {
      g_art_dc[i].valid = 0;
      g_art_dc[i].count = 0;
   }
}

static void art_dir_cache_free(void)
{
   int i;
   for (i = 0; i < ART_DIR_COUNT; i++)
   {
      free(g_art_dc[i].hashes);
      g_art_dc[i].hashes = NULL;
      g_art_dc[i].count = 0;
      g_art_dc[i].cap = 0;
      g_art_dc[i].valid = 0;
   }
}

static void art_dir_cache_populate(int id)
{
   art_dir_cache *c = &g_art_dc[id];
   char dpath[PSP_FILE_PATH_CAP];
   SceUID d;
   SceIoDirent ent;
   c->valid = 0;
   c->count = 0;
   if (art_dir_path(id, dpath, sizeof(dpath)) != 0)
      return;
   d = sceIoDopen(dpath);
   if (d < 0)
   {
      SceIoStat st;
      /* Missing directory: empty and valid (0 future sceIoGetstat misses).
       * Existing directory with transient dopen failure: stay invalid so
       * lookups fall back safely to sceIoGetstat(). */
      if (sceIoGetstat(dpath, &st) < 0)
         c->valid = 1;
      return;
   }
   {
      int rd;
      while ((rd = sceIoDread(d, &ent)) > 0)
      {
         const char *nm = ent.d_name;
         if (nm[0] == '.' && (!nm[1] || (nm[1] == '.' && !nm[2])))
            continue;
         if (c->count >= ART_DIR_MAX_ENTRIES)
         {
            sceIoDclose(d);
            free(c->hashes);
            c->hashes = NULL;
            c->count = c->cap = 0;
            return;
         }
         if (c->count == c->cap)
         {
            size_t ncap = c->cap ? c->cap * 2u : 64u;
            uint64_t *nh;
            if (ncap > ART_DIR_MAX_ENTRIES)
               ncap = ART_DIR_MAX_ENTRIES;
            nh = (uint64_t *)realloc(c->hashes, ncap * sizeof(uint64_t));
            if (!nh)
            {
               sceIoDclose(d);
               free(c->hashes);
               c->hashes = NULL;
               c->count = c->cap = 0;
               return;
            }
            c->hashes = nh;
            c->cap = ncap;
         }
         c->hashes[c->count++] = art_fnv64_lower(nm);
      }
      sceIoDclose(d);
      if (rd < 0)
      {
         free(c->hashes);
         c->hashes = NULL;
         c->count = c->cap = 0;
         return;
      }
   }
   if (c->count > 1)
      qsort(c->hashes, c->count, sizeof(uint64_t), art_fnv64_cmp);
   c->valid = 1;
}

static int art_dir_cache_has(int id, const char *fname)
{
   art_dir_cache *c;
   uint64_t h;
   size_t lo, hi;
   if (id < 0 || id >= ART_DIR_COUNT || !fname || !fname[0])
      return 1;
   art_dir_cache_sync();
   c = &g_art_dc[id];
   if (!c->valid)
      art_dir_cache_populate(id);
   if (!c->valid)
      return 1;                 /* conservative fallback on OOM / dopen error */
   h = art_fnv64_lower(fname);
   lo = 0;
   hi = c->count;
   while (lo < hi)
   {
      size_t mid = lo + (hi - lo) / 2u;
      if (c->hashes[mid] < h)
         lo = mid + 1u;
      else if (c->hashes[mid] > h)
         hi = mid;
      else
         return 1;
   }
   return 0;
}

static void art_dir_cache_add(int id, const char *fname)
{
   art_dir_cache *c;
   uint64_t h;
   size_t lo, hi;
   if (id < 0 || id >= ART_DIR_COUNT || !fname || !fname[0])
      return;
   c = &g_art_dc[id];
   if (!c->valid)
      return;
   h = art_fnv64_lower(fname);
   lo = 0;
   hi = c->count;
   while (lo < hi)
   {
      size_t mid = lo + (hi - lo) / 2u;
      if (c->hashes[mid] < h)
         lo = mid + 1u;
      else if (c->hashes[mid] > h)
         hi = mid;
      else
         return;                /* already recorded */
   }
   if (c->count >= ART_DIR_MAX_ENTRIES)
   {
      c->valid = 0;
      return;
   }
   if (c->count == c->cap)
   {
      size_t ncap = c->cap ? c->cap * 2u : 64u;
      uint64_t *nh;
      if (ncap > ART_DIR_MAX_ENTRIES)
         ncap = ART_DIR_MAX_ENTRIES;
      nh = (uint64_t *)realloc(c->hashes, ncap * sizeof(uint64_t));
      if (!nh)
      {
         c->valid = 0;
         return;
      }
      c->hashes = nh;
      c->cap = ncap;
   }
   if (lo < c->count)
      memmove(&c->hashes[lo + 1u], &c->hashes[lo],
              (c->count - lo) * sizeof(uint64_t));
   c->hashes[lo] = h;
   c->count++;
}

static int art_path_ends_with(const char *s, size_t len, const char *suf)
{
   size_t sl = strlen(suf);
   return len >= sl && memcmp(s + len - sl, suf, sl) == 0;
}

static void art_dir_cache_record_path(const char *path)
{
   const char *sl = path ? strrchr(path, '/') : NULL;
   size_t dlen;
   int id = -1;
   if (!sl || !sl[1])
      return;
   dlen = (size_t)(sl - path);
   if (art_path_ends_with(path, dlen, "/" SIDECAR_ART_CACHE "/boxart"))
      id = ART_DIR_CACHE_BOXART;
   else if (art_path_ends_with(path, dlen, "/" SIDECAR_ART_CACHE "/hero"))
      id = ART_DIR_CACHE_HERO;
   else if (art_path_ends_with(path, dlen, "/boxart"))
      id = ART_DIR_BOXART;
   else if (art_path_ends_with(path, dlen, "/hero"))
      id = ART_DIR_HERO;
   if (id >= 0)
      art_dir_cache_add(id, sl + 1);
}
#endif
static void art_free_all(void)
{
   int i;
#ifdef VITA
   home_free();
   art_dir_cache_free();
#endif
   for (i = 0; i < ART_SLOTS; i++)
   {
      UI_TEX_GONE(g_art[i].tex, ART_TEX_W * ART_TEX_H * 2);
      free(g_art[i].tex);
      g_art[i].tex = NULL;
      g_art[i].state = 0;
      g_art[i].rom_idx = -1;
   }
   UI_TEX_GONE(g_hero, (size_t)g_hero_tex * g_hero_tex * 2);
   free(g_hero);
   g_hero = NULL;
   g_hero_idx = -1;
   g_hero_state = 0;
   g_hero_tex = 0;
}

/* Box-average `src` (w x h, `nc` bytes per pixel, R first) into an RGB565
 * dw x dh image at the top-left of a `stride`-wide texture.  Averaging is
 * what makes a high-resolution scan pay off; nearest sampling throws away
 * 95% of the pixels and keeps whichever ones happen to land on the grid. */
static void art_resample(const unsigned char *src, int w, int h, int nc,
                         uint16_t *dst, int stride, int dw, int dh)
{
   int dy;
   for (dy = 0; dy < dh; dy++)
   {
      int y0 = dy * h / dh, y1 = (dy + 1) * h / dh;
      int dx;
      if (y1 <= y0) y1 = y0 + 1;
      for (dx = 0; dx < dw; dx++)
      {
         int x0 = dx * w / dw, x1 = (dx + 1) * w / dw;
         unsigned r = 0, g = 0, b = 0, n = 0;
         int sx, sy;
         if (x1 <= x0) x1 = x0 + 1;
         for (sy = y0; sy < y1; sy++)
         {
            const unsigned char *row = src + (size_t)sy * w * nc;
            for (sx = x0; sx < x1; sx++)
            {
               const unsigned char *p = row + (size_t)sx * nc;
               r += p[0]; g += p[1]; b += p[2];
               n++;
            }
         }
         if (!n) n = 1;
         r /= n; g /= n; b /= n;
         dst[dy * stride + dx] = (uint16_t)((r >> 3) | ((g >> 2) << 5) |
                                            ((b >> 3) << 11));
      }
   }
}

/* Read a whole file into a malloc'd buffer. */
static unsigned char *art_slurp_inner(const char *path, int *out_len)
{
   SceUID f = sceIoOpen(path, PSP_O_RDONLY, 0);
   int len, got;
   unsigned char *buf;

   if (f < 0)
      return NULL;
   len = sceIoLseek32(f, 0, PSP_SEEK_END);
   sceIoLseek32(f, 0, PSP_SEEK_SET);
   if (len <= 0 || len > 8 * 1024 * 1024)
   {
      sceIoClose(f);
      return NULL;
   }
   buf = (unsigned char *)malloc((size_t)len);
   if (!buf)
   {
      sceIoClose(f);
      return NULL;
   }
   got = sceIoRead(f, buf, len);
   sceIoClose(f);
   if (got != len)
   {
      free(buf);
      return NULL;
   }
   *out_len = len;
   return buf;
}

static unsigned char *art_slurp(const char *path, int *out_len)
{
   unsigned long long t = UI_DIAG_BEGIN();
   unsigned char *result = art_slurp_inner(path, out_len);
   UI_DIAG_END(MD_ART_READ, t);
   return result;
}

/* Largest w x h inside the box that keeps the source aspect. */
static void art_fit(int sw, int sh, int boxw, int boxh, int *ow, int *oh)
{
   int w = boxw, h = (int)((long)boxw * sh / (sw ? sw : 1));
   if (h > boxh)
   {
      h = boxh;
      w = (int)((long)boxh * sw / (sh ? sh : 1));
   }
   *ow = w < 1 ? 1 : w;
   *oh = h < 1 ? 1 : h;
}

/* PNG/JPEG through stb_image.  Returns 0 on success and reports the fitted
 * size back through dw and dh, at most the box passed in. */
static int art_load_stb(const char *path, uint16_t *tex, int stride,
                        int *dw, int *dh)
{
   int flen = 0, w = 0, h = 0, nc = 0, fw, fh;
   unsigned char *file = art_slurp(path, &flen);
   unsigned char *pix;
   unsigned long long t;

   if (!file)
      return -1;
   t = UI_DIAG_BEGIN();
   if (!stbi_info_from_memory(file, flen, &w, &h, &nc) ||
       w <= 0 || h <= 0 || w > ART_SRC_MAX_PX / h)
   {
      fe_evt("art_fail stage=info path=%s w=%d h=%d", path, w, h);
      free(file);
      UI_DIAG_END(MD_DECODE, t);
      return -1;
   }
   pix = stbi_load_from_memory(file, flen, &w, &h, &nc, 3);
   free(file);
   UI_DIAG_END(MD_DECODE, t);
   if (!pix)
   {
      fe_evt("art_fail stage=decode path=%s", path);
      return -1;
   }
   art_fit(w, h, *dw, *dh, &fw, &fh);
#ifdef VITA
   if (fw > w || fh > h)       /* never enlarge at decode: the GPU filters */
   {
      fw = w;
      fh = h;
   }
#endif
   t = UI_DIAG_BEGIN();
   art_resample(pix, w, h, 3, tex, stride, fw, fh);
   UI_DIAG_END(MD_RESAMPLE, t);
   stbi_image_free(pix);
   fe_evt("art_load path=%s src=%dx%d -> %dx%d", path, w, h, fw, fh);
   *dw = fw;
   *dh = fh;
   return 0;
}

/* Uncompressed BMP, streamed a row at a time so a big cover never needs a
 * whole-file buffer.  Kept because it costs nothing and a card full of BMPs
 * from an older install must keep working.  Point-sampled: a BMP big enough
 * to alias is a BMP that should have been a PNG. */
static int art_load_bmp_inner(const char *path, uint16_t *tex, int stride,
                        int *pdw, int *pdh)
{
   int dw = *pdw, dh = *pdh;
   unsigned char hdr[54];
   unsigned char rowbuf[8192];
   SceUID f = sceIoOpen(path, PSP_O_RDONLY, 0);
   int w, h, bpp, comp, topdown, dy;
   unsigned off, rowbytes;

   if (f < 0)
      return -1;
   if (sceIoRead(f, hdr, 54) != 54 || hdr[0] != 'B' || hdr[1] != 'M')
   {
      fe_evt("art_fail stage=hdr path=%s", path);
      sceIoClose(f);
      return -1;
   }
   off  = hdr[10] | (hdr[11] << 8) | ((unsigned)hdr[12] << 16) |
          ((unsigned)hdr[13] << 24);
   w    = (int)(hdr[18] | (hdr[19] << 8) | ((unsigned)hdr[20] << 16) |
          ((unsigned)hdr[21] << 24));
   h    = (int)(hdr[22] | (hdr[23] << 8) | ((unsigned)hdr[24] << 16) |
          ((unsigned)hdr[25] << 24));
   bpp  = hdr[28] | (hdr[29] << 8);
   comp = hdr[30] | (hdr[31] << 8) | ((unsigned)hdr[32] << 16) |
          ((unsigned)hdr[33] << 24);
   topdown = 0;
   if (h < 0) { h = -h; topdown = 1; }
   if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || comp != 0 ||
       (bpp != 24 && bpp != 32))
   {
      fe_evt("art_fail stage=fmt path=%s w=%d h=%d bpp=%d comp=%d",
             path, w, h, bpp, comp);
      sceIoClose(f);
      return -1;
   }
   rowbytes = ((unsigned)w * (bpp / 8) + 3) & ~3u;
   if (rowbytes > sizeof(rowbuf))
   {
      fe_evt("art_fail stage=rowbuf path=%s rowbytes=%u", path, rowbytes);
      sceIoClose(f);
      return -1;
   }
   art_fit(w, h, dw, dh, &dw, &dh);
#ifdef VITA
   if (dw > w || dh > h)       /* never enlarge at decode: the GPU filters */
   {
      dw = w;
      dh = h;
   }
#endif
   *pdw = dw;
   *pdh = dh;

   for (dy = 0; dy < dh; dy++)
   {
      int sy = dy * h / dh;
      int fy = topdown ? sy : (h - 1 - sy);
      int dx;
      uint16_t *dst = &tex[dy * stride];
      if (sceIoLseek32(f, (int)(off + (unsigned)fy * rowbytes),
                       PSP_SEEK_SET) < 0 ||
          sceIoRead(f, rowbuf, rowbytes) != (int)rowbytes)
      {
         fe_evt("art_fail stage=read path=%s dy=%d fy=%d off=%u", path, dy,
                fy, off);
         sceIoClose(f);
         return -1;
      }
      for (dx = 0; dx < dw; dx++)
      {
         const unsigned char *p = &rowbuf[(dx * w / dw) * (bpp / 8)];
         /* BMP is B,G,R[,A]; GE 5650 texel is PSP channel order (R low). */
         dst[dx] = (uint16_t)((p[2] >> 3) | ((p[1] >> 2) << 5) |
                              ((p[0] >> 3) << 11));
      }
   }
   sceIoClose(f);
   return 0;
}

static int art_load_bmp(const char *path, uint16_t *tex, int stride,
                        int *dw, int *dh)
{
   unsigned long long t = UI_DIAG_BEGIN();
   int rc = art_load_bmp_inner(path, tex, stride, dw, dh);
   UI_DIAG_END(MD_ART_READ, t);
   return rc;
}

/* ---- .565: the texture, already made ---------------------------------
 *
 * The GE samples RGB565.  A PNG costs an inflate, a per-byte unfilter pass,
 * an 888->565 conversion over 130k pixels and then a copy -- to produce bytes
 * that could simply have been stored.  A .565 file IS the texture, laid out
 * at the texture stride, so loading it is ONE sceIoRead into the destination.
 *
 * No fidelity is lost: the texture is 16-bit whichever route the pixels take.
 * The conversion merely happens on a PC instead, where it can be dithered --
 * which the truncation below cannot -- so gradients come out cleaner.
 *
 * Header is 16 bytes, so the pixel data stays 16-byte aligned for the read.
 * See tools/heroforge/raw565.py for the writer. */
#define R565_MAGIC  0x52353635u        /* '565R' little-endian */
#define R565_HDR    16

static int art_load_565_inner(const char *path, uint16_t *tex, int stride,
                        int *dw, int *dh)
{
   unsigned char hdr[R565_HDR];
   SceUID f = sceIoOpen(path, PSP_O_RDONLY, 0);
   unsigned magic, fstride;
   int w, h, y, got;

   if (f < 0)
      return -1;
   if (sceIoRead(f, hdr, R565_HDR) != R565_HDR)
   {
      sceIoClose(f);
      return -1;
   }
   magic   = (unsigned)hdr[0] | ((unsigned)hdr[1] << 8) |
             ((unsigned)hdr[2] << 16) | ((unsigned)hdr[3] << 24);
   w       = hdr[4] | (hdr[5] << 8);
   h       = hdr[6] | (hdr[7] << 8);
   fstride = hdr[8] | (hdr[9] << 8);
#ifdef VITA
   /* The image must fit the box the caller can hold (on entry *dw x *dh):
    * a PSP pack's 128x176 cover or 480x272 hero always does, and a file
    * cached for a larger box is refused so its source is decoded instead. */
   if (magic != R565_MAGIC || w <= 0 || h <= 0 || w > *dw || h > *dh ||
       w > stride || fstride < (unsigned)w)
#else
   if (magic != R565_MAGIC || w <= 0 || h <= 0 ||
       w > stride || h > stride || fstride < (unsigned)w ||
       fstride > (unsigned)stride)
#endif
   {
      fe_evt("art_fail stage=565hdr path=%s w=%d h=%d stride=%u",
             path, w, h, fstride);
      sceIoClose(f);
      return -1;
   }

   if ((int)fstride == stride)
   {
      /* The file matches the texture: one read, no repacking at all. */
      got = sceIoRead(f, tex, stride * h * 2);
      if (got != stride * h * 2)
      {
         fe_evt("art_fail stage=565read path=%s got=%d", path, got);
         sceIoClose(f);
         return -1;
      }
   }
#ifdef VITA
   else if (fstride > (unsigned)stride)
   {
      /* The Vita's check above lets a wider file stride through (a PSP
       * hero's 512 into a 256-wide cover box, when the image itself fits).
       * The rows are w texels of fstride: read each and skip its padding. */
      for (y = 0; y < h; y++)
         if (sceIoLseek32(f, (int)(R565_HDR + (unsigned)y * fstride * 2),
                          PSP_SEEK_SET) < 0 ||
             sceIoRead(f, tex + (size_t)y * stride, (SceSize)w * 2)
                != w * 2)
         {
            sceIoClose(f);
            return -1;
         }
   }
#endif
   else
   {
      for (y = 0; y < h; y++)
         if (sceIoRead(f, tex + (size_t)y * stride, fstride * 2)
             != (int)fstride * 2)
         {
            sceIoClose(f);
            return -1;
         }
   }
   sceIoClose(f);
   *dw = w;
   *dh = h;
   return 0;
}

/* Write what we just decoded, so the next visit is a single read.  Best
 * effort: a full or read-only card simply means we decode again next time,
 * which is exactly today's behaviour and not worth reporting as a failure. */
static int art_load_565(const char *path, uint16_t *tex, int stride,
                         int *dw, int *dh)
{
   unsigned long long t = UI_DIAG_BEGIN();
   int rc = art_load_565_inner(path, tex, stride, dw, dh);
   UI_DIAG_END(MD_ART_READ, t);
   return rc;
}

static void art_cache_565(const char *path, const uint16_t *tex, int stride,
                          int w, int h)
{
   unsigned char hdr[R565_HDR];
   SceUID f;
   int y = 0, writes = 0, wrote = 0, got, close_rc;
   unsigned long long t = UI_DIAG_BEGIN();

   if (w <= 0 || h <= 0)
   {
      UI_DIAG_END(MD_CACHE_WRITE, t);
      return;
   }
#ifdef VITA
   if (md_active()) fe_evt("art_cache_begin path=%s w=%d h=%d stride=%d", path, w, h, stride);
#endif
   f = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
   if (f < 0)
   {
      UI_DIAG_END(MD_CACHE_WRITE, t);
      fe_evt("art_cache_fail stage=open rc=%d path=%s", f, path);
      return;
   }
   memset(hdr, 0, sizeof(hdr));
   hdr[0] = '5'; hdr[1] = '6'; hdr[2] = '5'; hdr[3] = 'R';
   hdr[4] = (unsigned char)(w & 0xFF);  hdr[5] = (unsigned char)(w >> 8);
   hdr[6] = (unsigned char)(h & 0xFF);  hdr[7] = (unsigned char)(h >> 8);
   hdr[8] = (unsigned char)(stride & 0xFF);
   hdr[9] = (unsigned char)(stride >> 8);
   got = sceIoWrite(f, hdr, R565_HDR); writes++;
   if (got > 0) wrote += got;
   /* The rows are whole strides, one after another: one write, not one per
    * row.  On a Vita the 513 row writes of a 512x512 hero took 4.5-5.7 s,
    * the same megabyte in one call a small part of that. */
   if (got == R565_HDR)
   {
      int want = h * stride * 2;
      got = sceIoWrite(f, tex, (SceSize)want); writes++;
      if (got > 0) wrote += got;
      y = got == want ? h : 0;
   }
   close_rc = sceIoClose(f);
   UI_DIAG_END(MD_CACHE_WRITE, t);
#ifdef VITA
   if (y == h && close_rc >= 0)
      art_dir_cache_record_path(path);
#endif
   fe_evt("art_cached path=%s %dx%d ok=%d bytes=%d writes=%d close_rc=%d",
          path, w, h, y == h && close_rc >= 0, wrote, writes, close_rc);
}

/* Try png, jpg, bmp in that order.  Returns 0 on success;
 * dw and dh come in as the box to fit and come back as the sub-rect
 * actually written. */
/* `base` is the ROM's file name (no folder): its stem names the art. */
#ifdef VITA
/* Set around the load of a COVER AS THE HERO (hero_decode's fallback): that
 * decode is fitted to the hero's box, four times the shelf cover's pixels,
 * and gets a cache file of its own.  With one file for both, the shelf's
 * 256x320 copy replaced the hero's and the next visit drew the backdrop from
 * it, visibly soft at 960x544. */
static int g_art_cover_as_hero;
/* Set around cold game launch (launch_art_from_path) so a decoded PNG skips
 * the blocking synchronous .vh565 disk write (~5.7 s on Vita FAT32). */
static int g_art_no_cache_write;
/* The home screen's tile picture: the thumbnail the fetch thread made for this
 * cover (cache/boxart/<stem>.t2.565, at most ART_THUMB_W x ART_THUMB_H).  One read of
 * a small file, no decode.  0 = read; -1 = there is none (the caller falls back
 * to the full picture). */
static int art_thumb_load(int rom_idx, uint16_t *tex, int stride,
                          int *dw, int *dh)
{
   extern char g_dir_base[];
   const char *base = g_roms[rom_idx].base;
   int stem = (int)ui_rom_stem_length(base);
   char path[PSP_FILE_PATH_CAP];
   char fname[PSP_FILE_PATH_CAP];

   char was[PSP_FILE_PATH_CAP];
   sidecar_mig mig = {0};
   int flen = snprintf(fname, sizeof(fname), "%.*s%s", stem, base,
                       ART_THUMB_SUFFIX);
   int len = snprintf(path, sizeof(path), "%s/" SIDECAR_THUMB_DIR "/%.*s%s",
                      g_dir_base, stem, base, ART_THUMB_SUFFIX);
   if (len < 0 || (size_t)len >= sizeof(path))
      return -1;
   /* one an older version left in boxart/ moves to cache/ */
   if (flen > 0 && (size_t)flen < sizeof(fname) &&
       art_dir_cache_has(ART_DIR_BOXART, fname) &&
       snprintf(was, sizeof(was), "%s/boxart/%.*s%s", g_dir_base, stem, base,
                ART_THUMB_SUFFIX) < (int)sizeof(was))
   {
      sidecar_move_file(was, path, &mig);
      if (mig.moved || mig.copied)
         art_dir_cache_add(ART_DIR_CACHE_BOXART, fname);
   }
   if (flen > 0 && (size_t)flen < sizeof(fname) &&
       !art_dir_cache_has(ART_DIR_CACHE_BOXART, fname))
      return -1;
   return art_load_565(path, tex, stride, dw, dh);
}
#endif

static int art_load_any(const char *base, const char *dir, uint16_t *tex,
                        int stride, int *dw, int *dh)
{
   extern char g_dir_base[];
#ifdef VITA
   /* The Vita's own cache first, at the Vita's size: .v565, or .vh565 for a
    * cover decoded as the hero.  Then the sources, so a pack that ships a PNG
    * is decoded at the Vita's resolution -- and LAST the PSP's .565 (128-px
    * covers, 480x272 heroes), so a PSP art pack with no sources left still
    * shows, filtered. */
   const char *ext[] = { "v565", "png", "jpg", "jpeg", "bmp", "565",
                         "v565" };
   /* [0] is the copy this code made, in cache/<dir>/; the last is one beside
    * the picture (an older version's, or an art pack's own) */
#else
   /* .565 first: it is the texture itself and costs one read. */
   static const char *ext[] = { "565", "png", "jpg", "jpeg", "bmp" };
#define UI_ART_CACHE_EXT "565"
#endif
   int stem = (int)ui_rom_stem_length(base);
   unsigned e;

   int boxw = *dw, boxh = *dh;
   unsigned t0 = (unsigned)sceKernelGetSystemTimeLow();

   FE_EVT_ONLY(t0);
#ifdef VITA
   if (g_art_cover_as_hero)
      ext[0] = ext[6] = "vh565";
#endif

   for (e = 0; e < sizeof(ext) / sizeof(ext[0]); e++)
   {
      char path[PSP_FILE_PATH_CAP];
      SceIoStat st;
      int path_len;
      unsigned long long probe_t;
      /* A failed attempt may have shrunk the box; every candidate gets
       * the same frame to fit into. */
      *dw = boxw; *dh = boxh;
#ifdef VITA
      {
         char fname[PSP_FILE_PATH_CAP];
         int dir_id = art_dir_id(dir, e == 0);
         int flen = snprintf(fname, sizeof(fname), "%.*s.%s", stem, base,
                             ext[e]);
         if (dir_id >= 0 && flen > 0 && (size_t)flen < sizeof(fname) &&
             !art_dir_cache_has(dir_id, fname))
            continue;
      }
      if (e == 0)
         path_len = snprintf(path, sizeof(path), "%s/" SIDECAR_ART_CACHE
                             "/%s/%.*s.%s", g_dir_base, dir, stem, base,
                             ext[e]);
      else
#endif
      path_len = snprintf(path, sizeof(path), "%s/%s/%.*s.%s", g_dir_base,
                          dir, stem, base, ext[e]);
      if (path_len < 0 || (size_t)path_len >= sizeof(path))
         continue;
      probe_t = UI_DIAG_BEGIN();
      int stat_rc = sceIoGetstat(path, &st);
      UI_DIAG_END(MD_PROBE, probe_t);
      if (stat_rc < 0)
         continue;
#ifdef VITA
      if (ext[e][0] == '5' || ext[e][0] == 'v')
#else
      if (ext[e][0] == '5')
#endif
      {
         if (art_load_565(path, tex, stride, dw, dh) == 0)
         {
            fe_evt("art_time fmt=565 us=%u %s",
                   (unsigned)sceKernelGetSystemTimeLow() - t0, path);
            return 0;
         }
      }
      else if (ext[e][0] == 'b')
      {
         if (art_load_bmp(path, tex, stride, dw, dh) == 0)
         {
            fe_evt("art_time fmt=bmp us=%u %s",
                   (unsigned)sceKernelGetSystemTimeLow() - t0, path);
            return 0;
         }
      }
      else if (art_load_stb(path, tex, stride, dw, dh) == 0)
      {
         /* Decoded the slow way -- leave a .565 behind so this title is a
          * single read from now on.  Lazy, one title at a time, only for
          * something the user actually looked at: there is deliberately no
          * batch pass, because converting a 100-ROM library at boot would
          * make the emulator look hung on first run. */
         char cpath[PSP_FILE_PATH_CAP];
#ifdef VITA
         int cache_len;
         fe_evt("art_time fmt=png us=%u %s",
                (unsigned)sceKernelGetSystemTimeLow() - t0, path);
         if (g_art_no_cache_write)
            return 0;
         cache_len = snprintf(cpath, sizeof(cpath), "%s/" SIDECAR_ART_CACHE
                              "/%s/%.*s.%s", g_dir_base, dir, stem, base,
                              ext[0]);
#else
         int cache_len = snprintf(cpath, sizeof(cpath),
                                  "%s/%s/%.*s." UI_ART_CACHE_EXT,
                                  g_dir_base, dir, stem, base);
#endif
         if (cache_len < 0 || (size_t)cache_len >= sizeof(cpath))
            return 0; /* art decoded, but its cache destination cannot fit */
#ifndef VITA
         fe_evt("art_time fmt=png us=%u %s",
                (unsigned)sceKernelGetSystemTimeLow() - t0, path);
#endif
         art_cache_565(cpath, tex, stride, *dw, *dh);
         return 0;
      }
   }
   return -1;
}

/* Cache lookup; loads on miss (`load` != 0).  Returns the texture or NULL.
 * A negative result is cached too -- retrying a missing file every frame
 * would be 60 directory misses a second on a memory stick that ADR-0069
 * priced at 12.4 ms per negative lookup. */
static const uint16_t *art_get(const char *rom_dir, int rom_idx, int load,
                               art_slot *out)
{
   int i, victim;
   (void)rom_dir;

   for (i = 0; i < ART_SLOTS; i++)
      if (g_art[i].state && g_art[i].rom_idx == rom_idx)
      {
         if (out)
            *out = g_art[i];
         return g_art[i].state > 0 ? g_art[i].tex : NULL;
      }
   if (!load)
      return NULL;

#ifdef VITA
   if (md_active()) fe_evt("menu_art_begin kind=cover rom=%d", rom_idx);
#endif
   victim = g_art_clock;
   g_art_clock = (g_art_clock + 1) % ART_SLOTS;
   if (!g_art[victim].tex)
   {
      g_art[victim].tex = (uint16_t *)memalign(16, ART_TEX_W * ART_TEX_H * 2);
      if (!g_art[victim].tex)
         return NULL;
   }
   memset(g_art[victim].tex, 0, ART_TEX_W * ART_TEX_H * 2);
   g_art[victim].rom_idx = rom_idx;
   g_art[victim].aw = ART_PX_W;
   g_art[victim].ah = ART_PX_H;
   if (art_load_any(g_roms[rom_idx].base, "boxart", g_art[victim].tex,
                    ART_TEX_W,
                    &g_art[victim].aw, &g_art[victim].ah) == 0)
   {
      sceKernelDcacheWritebackRange(g_art[victim].tex,
                                    ART_TEX_W * ART_TEX_H * 2);
      g_art[victim].state = 1;
      if (out)
         *out = g_art[victim];
      return g_art[victim].tex;
   }
   g_art[victim].state = -1;
   return NULL;
}

/* The marquee's full-bleed background.  One texture, rebuilt only when the
 * selection changes AND the stick has been idle -- a hero decode is the most
 * expensive thing the browser does, and doing it mid-scroll would stutter
 * exactly when the user is moving. */
static const uint16_t *hero_decode(int rom_idx, const char *base);

static const uint16_t *hero_get(int rom_idx, int load)
{
   if (g_hero_idx == rom_idx && g_hero_state)
      return g_hero_state > 0 ? g_hero : NULL;
   if (!load)
      return g_hero_state > 0 && g_hero_idx == rom_idx ? g_hero : NULL;
#ifdef VITA
   if (md_active()) fe_evt("menu_art_begin kind=hero rom=%d", rom_idx);
#endif
   return hero_decode(rom_idx, g_roms[rom_idx].base);
}

/* The decode itself, by file name, so a launch that never saw the browser
 * (harness, variant) can fetch the same art.  `rom_idx` only keys the
 * one-entry cache; HERO_IDX_PATH marks a by-path load. */
#define HERO_IDX_PATH (-2)
static const uint16_t *hero_decode(int rom_idx, const char *base)
{

   if (!g_hero)
   {
      /* Native first, half size second, no backdrop last.  Every step down is
       * a worse picture but never an unstable one -- the shell reads fine
       * with no hero at all. */
      static const int tries[] = { HERO_TEX_BIG, HERO_TEX_SMALL };
      unsigned t;
      for (t = 0; t < sizeof(tries) / sizeof(tries[0]); t++)
      {
         unsigned bytes = (unsigned)tries[t] * tries[t] * 2;
         g_hero = (uint16_t *)memalign(16, bytes);
         if (g_hero)
         {
            g_hero_tex = tries[t];
            break;
         }
      }
      if (!g_hero)
      {
         g_hero_state = -1;
         g_hero_idx = rom_idx;
         return NULL;
      }
      fe_evt("hero_tex edge=%d bytes=%u", g_hero_tex,
             (unsigned)g_hero_tex * g_hero_tex * 2);
   }
   memset(g_hero, 0, (size_t)g_hero_tex * g_hero_tex * 2);
   g_hero_idx = rom_idx;
   g_hero_precomposed = 0;

   /* hero/<rom>.png first: purpose-made 16:9 art.  It is fitted to the FULL
    * texture rather than the 5:7 box the cover path uses, because it is
    * already the right shape -- passing it the portrait box would letterbox
    * a widescreen image inside a widescreen frame. */
   /* At 512 this is the screen itself, so the draw below is 1:1.  (The
    * Vita's screen is HERO_SCR_W = 960 wide, in a 1024 texture.) */
   g_hero_w = (g_hero_tex >= HERO_SCR_W) ? HERO_SCR_W : g_hero_tex;
   g_hero_h = (g_hero_w * 272) / 480;
   if (art_load_any(base, "hero", g_hero, g_hero_tex,
                    &g_hero_w, &g_hero_h) == 0)
   {
      sceKernelDcacheWritebackRange(g_hero,
                                    (size_t)g_hero_tex * g_hero_tex * 2);
      g_hero_state = 1;
      g_hero_precomposed = 1;
      return g_hero;
   }

   /* Otherwise derive one from the cover, as before.  The 5:7 cover box is
    * 256x358, but the texture can be the 256x256 fallback (HERO_TEX_SMALL,
    * when the 512 KiB one was refused -- most likely on a PSP-1000): a tall
    * cover fitted into the full box wrote up to 102 rows (~52 KB) past the
    * end of the buffer.  Clamp the box to the texture actually held; the fit
    * keeps the aspect, so a tall cover just comes out smaller. */
   g_hero_w = HERO_W < g_hero_tex ? HERO_W : g_hero_tex;
   g_hero_h = HERO_H < g_hero_tex ? HERO_H : g_hero_tex;
#ifdef VITA
   g_art_cover_as_hero = 1;
   {
      int got = art_load_any(base, "boxart", g_hero, g_hero_tex,
                             &g_hero_w, &g_hero_h);
      g_art_cover_as_hero = 0;
      if (got != 0)
      {
         g_hero_state = -1;
         return NULL;
      }
      sceKernelDcacheWritebackRange(g_hero,
                                    (size_t)g_hero_tex * g_hero_tex * 2);
      g_hero_state = 1;
      return g_hero;
   }
#else
   if (art_load_any(base, "boxart", g_hero, g_hero_tex,
                    &g_hero_w, &g_hero_h) == 0)
   {
      sceKernelDcacheWritebackRange(g_hero,
                                    (size_t)g_hero_tex * g_hero_tex * 2);
      g_hero_state = 1;
      return g_hero;
   }
   g_hero_state = -1;
   return NULL;
#endif
}

#ifdef VITA
/* NAMES IN OTHER ALPHABETS (2.0).  The Vita's UI draws UTF-8: accented
 * Latin, Greek, Cyrillic, kana, kanji, fullwidth forms and Hangul come from
 * the font files of the package (vglyph.h), so a name is shown as it is on
 * the card.  What is done here is to put a name that came through a Mac
 * (decomposed: "e" + an accent, a kana + the voiced mark) into the
 * precomposed form the fonts draw, and to turn a byte that is not UTF-8 at
 * all into one '?'.  In place: never longer. */
static void ui_ascii_fold(char *s)
{
   unsigned char *r;
   pk_nfc_lite(s);
   for (r = (unsigned char *)s; *r;)
   {
      int n;
      if (pk_u8_next((const char *)r, &n) >= PK_U8_RAW)
         *r = '?';
      r += n;
   }
}
#else
/* What the PSP's font can draw: it holds ASCII alone, so an accented Latin
 * letter in a file name is shown as its letter ("Pokémon" reads "Pokemon",
 * not "Pok??mon"), curly quotes and dashes as their plain ones, and any
 * other character as one '?' (not one per byte).  In place: never longer. */
static void ui_ascii_fold(char *s)
{
   static const char *const up =     /* U+00C0..U+00DF */
      "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTs";
   static const char *const lo =     /* U+00E0..U+00FF */
      "aaaaaaaceeeeiiii" "dnooooo/ouuuuyty";
   unsigned char *r = (unsigned char *)s, *w = (unsigned char *)s;
   while (*r)
   {
      unsigned c = *r;
      size_t len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 :
                   c >= 0xC0 ? 2 : 1;
      size_t k;
      for (k = 1; k < len; k++)
         if ((r[k] & 0xC0) != 0x80)
            break;
      if (k < len)
         len = 1;                         /* broken UTF-8: one byte at a time */
      if (c < 0x80)
         *w++ = (unsigned char)c;
      else if (len == 2 && c == 0xC3)
      {
         unsigned i = r[1] & 0x3F;
         *w++ = (unsigned char)(i < 0x20 ? up[i] : lo[i - 0x20]);
      }
      else if (len == 2 && c == 0xC5 && (r[1] == 0x92 || r[1] == 0x93))
      {
         *w++ = r[1] == 0x92 ? 'O' : 'o';   /* the oe ligature: "OE" fits */
         *w++ = r[1] == 0x92 ? 'E' : 'e';
      }
      else if (len == 2 && (c == 0xCC || (c == 0xCD && r[1] <= 0xAF)))
         ;                                 /* a combining accent: dropped */
      else if (len == 3 && c == 0xE2 && r[1] == 0x80 &&
               r[2] >= 0x90 && r[2] <= 0x9F)
         *w++ = r[2] <= 0x95 ? '-' : r[2] <= 0x9B ? '\'' : '"';
      else if (len == 3 && c == 0xE2 && r[1] == 0x80 && r[2] == 0xA6)
      {
         *w++ = '.'; *w++ = '.'; *w++ = '.';
      }
      else
         *w++ = '?';
      r += len;
   }
   *w = 0;
}
#endif

/* Display name: extension already stripped by the caller; additionally cut
 * region tags for the card face ("Pokemon - Emerald Version (USA, Europe)"
 * -> "Pokemon - Emerald Version"). */
static void rom_display_name(const rom_entry *r, char *out, size_t sz,
                             int cut_region)
{
   size_t n = ui_rom_stem_length(r->base);
   if (n >= sz)
      n = sz - 1;
#ifdef VITA
   n = pk_u8_floor(r->base, n);       /* (a name cut to the buffer ends on a character) */
#endif
   memcpy(out, r->base, n);
   out[n] = '\0';
#ifdef VITA
   /* Settings > Library > Game names = File name: the stem as it is on the
    * card, brackets and article included.  (Find asks with cut_region 0 and
    * keeps matching the title.) */
   if (cut_region && g_pcfg.lib_names)
   {
      ui_ascii_fold(out);
      return;
   }
#endif
   /* No-Intro writes "Legend of Zelda, The".  Restoring the article to the
    * front costs nothing, reads properly, and matters most on exactly the
    * titles long enough to be truncated. */
   {
      char *c = strstr(out, ", The");
      if (c && (c[5] == '\0' || c[5] == ' ' || c[5] == '-'))
      {
         /* Done IN PLACE.  Moving ", The" to the front takes five characters
          * out and puts four back, so the result is always one byte shorter
          * than what is already in `out` -- which means it always fits, and
          * the scratch buffer this used to need (whose size had to be guessed
          * against the caller's `sz`, and was the only truncation risk in the
          * function) is not needed at all.
          *
          * Order matters and is safe: the shift right by 4 writes no further
          * than out[head+3], which is before the ", The" at out[head+5], so
          * the tail is still intact when it is moved left by one. */
         size_t head = (size_t)(c - out);
         size_t tail = strlen(c + 5);
         memmove(out + 4, out, head);
         memmove(out + 4 + head, out + head + 5, tail + 1);
         memcpy(out, "The ", 4);
      }
   }
   if (cut_region)
   {
      char *par = strchr(out, '(');
      while (par > out && par[-1] == ' ')
         par--;
      if (par && par > out)
         *par = '\0';
   }
   ui_ascii_fold(out);
}

#ifdef VITA
/* SAME NAME, TWO GAMES (GitHub #16).  ROM hacks are named like their parent
 * ("Game (Hack v2).gba" and "Game.gba" both read "Game" once the brackets
 * are cut), so when two or more games of the list being shown would carry
 * the same name, each of them also shows its file name (no extension)
 * under it.  Display only: nothing here touches a path, a star, a cover,
 * the play log or a save.  The flags are rebuilt when the list changes
 * (names_prepare, once a frame) and read by names_subtitle. */
static unsigned char g_name_dup[BROWSER_MAX];
static unsigned      g_name_stamp = ~0u;

static unsigned name_hash(const char *s)
{
   unsigned h = 2166136261u;
   for (; *s; s++)
      h = (h ^ (unsigned char)*s) * 16777619u;
   return h;
}

static void names_prepare(int n_scan)
{
   int n = view_count(n_scan), i, j;
   unsigned stamp = (unsigned)n * 31u + (unsigned)g_pcfg.lib_names * 7u +
                    (unsigned)g_pcfg.lib_sort * 131u +
                    g_rom_view_revision * 2654435761u +
                    (unsigned)browser_tab() * 17u +
                    (unsigned)scope_count(n_scan) * 53u +
                    name_hash(g_find);
   static unsigned short tab[4096];    /* open addressing: rom + 1, 0 free */
   static char names[BROWSER_MAX][64];
   if (stamp == g_name_stamp)
      return;
   g_name_stamp = stamp;
   memset(g_name_dup, 0, sizeof(g_name_dup));
   memset(tab, 0, sizeof(tab));
   for (i = 0; i < n; i++)
   {
      int rom = view_rom(i);
      unsigned h;
      if (rom < 0 || rom >= BROWSER_MAX)
         continue;
      rom_display_name(&g_roms[rom], names[rom], sizeof(names[rom]), 1);
      h = name_hash(names[rom]) & 4095u;
      for (;;)
      {
         j = (int)tab[h] - 1;
         if (j < 0)
         {
            tab[h] = (unsigned short)(rom + 1);
            break;
         }
         if (j != rom && !strcmp(names[j], names[rom]))
         {
            g_name_dup[j] = g_name_dup[rom] = 1;
            break;
         }
         if (j == rom)
            break;
         h = (h + 1) & 4095u;
      }
   }
}

/* The file name without its extension to show under the name of `rom`: 1
 * when the game shares its name with another of the list, else 0 and out is
 * empty.  (Under "File name" the title already is that, so the subtitle is
 * the folder, "Hacks/", when two games differ only by it.) */
static int names_subtitle(int rom, char *out, size_t sz)
{
   char title[64];
   size_t n;
   out[0] = '\0';
   if (rom < 0 || rom >= BROWSER_MAX || !g_name_dup[rom])
      return 0;
   n = ui_rom_stem_length(g_roms[rom].base);
   if (n >= sz)
      n = sz - 1;
   n = pk_u8_floor(g_roms[rom].base, n);
   memcpy(out, g_roms[rom].base, n);
   out[n] = '\0';
   ui_ascii_fold(out);
   rom_display_name(&g_roms[rom], title, sizeof(title), 1);
   if (g_pcfg.lib_names && !strcmp(title, out))
   {
      /* "File name" with the same stem in two folders: the folder is what
       * tells them apart. */
      const char *slash = strrchr(g_roms[rom].name, '/');
      if (slash && slash > g_roms[rom].name)
      {
         const char *d = slash;
         while (d > g_roms[rom].name && d[-1] != '/')
            d--;
         snprintf(out, sz, "%.*s/", (int)(slash - d), d);
         return 1;
      }
      out[0] = '\0';
      return 0;
   }
   return 1;
}

/* A name for the classic lists (Shelf, Marquee), one line a row: a game that
 * shares its name shows its file name instead, which is what tells it apart. */
static void rom_list_name(int rom, char *out, size_t sz)
{
   char sub[64];
   if (names_subtitle(rom, sub, sizeof(sub)) && sub[strlen(sub) - 1] != '/')
      snprintf(out, sz, "%s", sub);
   else
      rom_display_name(&g_roms[rom], out, sz, 1);
}
#endif

#ifdef VITA
static int ui_has_multibyte(const char *p)
{
   for (; *p; p++)
      if ((unsigned char)*p >= 0x80)
         return 1;
   return 0;
}

/* How many bytes of p make the next line of a title wrapped to `px`: the
 * most whole characters that MEASURE inside it, ending at a space or after a
 * character that is written without spaces (kana, kanji) where there is one. */
static int ui_line_take(const char *p, int px)
{
   char seg[128];
   int n = 0, best = 0;
   while (p[n])
   {
      int l = (int)pk_u8_len(p + n), k;
      uint32_t cp;
      if (n + l >= (int)sizeof(seg))
         break;
      memcpy(seg, p, (size_t)(n + l));
      seg[n + l] = '\0';
      if (n > 0 && vid_text_w(seg) > px)
         break;
      cp = pk_u8_next(p + n, &k);
      n += l;
      if (p[n] == ' ' || (pk_u8_wide(cp) && p[n] &&
                          !pk_u8_no_line_start(pk_u8_next(p + n, &k))))
         best = n;
   }
   if (!p[n])
      return n;
   return best > 0 ? best : (n > 0 ? n : (int)pk_u8_len(p));
}
#endif

/* Template card for a ROM with no art: accent header strip, wrapped title,
 * GBA badge.  Deliberately styled so a folder with zero art still looks
 * designed rather than broken. */
static void card_template(int x, int y, int w, int h, const rom_entry *r)
{
   char title[64];
   int max_cols = (w - 16) / (FE_FONT_W - 1);
   int max_rows = (h - 40) / (FE_FONT_H + 1);
   int line = 0;
   const char *p;

   vid_rect(x, y, w, h, C_CARD, 255);
   vid_rect(x, y, w, 4, C_ACCENT, 255);
   rom_display_name(r, title, sizeof(title), 1);

   p = title;
   while (*p && line < max_rows)
   {
      char seg[128];
      int n = (int)strlen(p);
#ifdef VITA
      if (ui_has_multibyte(p))
         n = ui_line_take(p, w - 16);    /* whole characters, by their width */
      else
#endif
      if (n > max_cols)
      {
         /* break at the last space that fits, else hard-break */
         int b = max_cols;
         while (b > 0 && p[b] != ' ')
            b--;
         n = b > 0 ? b : max_cols;
      }
      if (n >= (int)sizeof(seg))
         n = (int)sizeof(seg) - 1;
      memcpy(seg, p, n);
      seg[n] = '\0';
#ifdef VITA
      /* The face is proportional: a column count lets a line of wide letters
       * run past the card's edge.  Trim the line to what MEASURES inside the
       * card, back to a space where there is one. */
      while (n > 1 && vid_text_w(seg) > w - 16)
      {
         int b = n - 1;
         while (b > 0 && p[b] != ' ')
            b--;
         n = b > 0 ? b : UI_PREV_CHAR(p, n);
         memcpy(seg, p, n);
         seg[n] = '\0';
      }
#endif
      vid_text(x + 8, y + 14 + line * (FE_FONT_H + 1), seg, C_ITEM);
      p += n;
      while (*p == ' ')
         p++;
      line++;
   }
   vid_text(x + w - 8 - vid_text_w(skin_of(g_pcfg.console)->id),
            y + h - FE_FONT_H - 6, skin_of(g_pcfg.console)->id, C_ACCENT_DK);
}

/* ============================ SHELLS =====================================
 *
 * SHELL A ("Shelf")   -- default. Vertical list left, one art panel right.
 * SHELL B ("Marquee") -- the selected art fills the screen, dimmed, with the
 *                        list floating over it.
 *
 * Both draw with the primitives the old coverflow already used: solid rects,
 * text and one vid_image per art. No new engine, no scaler.  `ui_shell` in
 * config.ini picks between them and needs a restart, matching how Media
 * Engine mode is toggled.
 *
 * Why vertical: the selection sits at a FIXED row and the list slides
 * underneath it, so the eye never chases the cursor. The old coverflow moved
 * five cards at once and drew four of them only to throw a dim veil over
 * them -- four art fetches per frame spent on decoration, which is the other
 * half of why art was perpetually loading.
 *
 * g_ui_shell (0 = Shelf, 1 = Marquee) is defined with the browser state
 * above: the header cluster, drawn by both shells, reads it. */

/* ---- motion -------------------------------------------------------------
 *
 * The list used to snap: rows were positioned straight from the index, so a
 * d-pad press teleported the whole column by one row height.  Now `g_scroll`
 * chases the selection and the rows are drawn from IT, so the list slides.
 *
 * Fixed point, 8 fractional bits.  There is no FPU cost worth avoiding here
 * -- the browser draws a dozen primitives at 60 Hz -- but integer maths keeps
 * the row positions exactly reproducible, which matters because the harness
 * screenshots the gallery and compares it.
 *
 * ~120 ms to settle.  Faster reads as a snap with a smear on it; slower
 * fights you when the d-pad is held down, because the list is still moving
 * when the next repeat arrives.  Exponential rather than linear so it leaves
 * immediately (responsive) and arrives gently (finished).
 *
 * WRAPPING IS THE TRAP.  The list is a carousel: going from the last entry to
 * the first changes `cur` by -(n-1), and easing across that gap sends the
 * column flying through the entire library.  Any step of more than half the
 * list is a wrap, and a wrap is the one case that must NOT animate. */
#define SCROLL_FP     8                     /* fractional bits            */
#define SCROLL_ONE    (1 << SCROLL_FP)
#define SCROLL_DUR    8                     /* frames per move -> ~133 ms */

static int g_scroll;                        /* current, in FP rows        */
static int g_scroll_from, g_scroll_to;      /* tween endpoints            */
static int g_scroll_t;                      /* frames elapsed, 0..DUR     */
static int g_scroll_cur = -1;               /* selection g_scroll_to is for */

/* Smoothstep, u and result both 0..256.  u*u*(3-2u) in fixed point. */
static int smoothstep(int u)
{
   return (((u * u) >> SCROLL_FP) * (3 * SCROLL_ONE - 2 * u)) >> SCROLL_FP;
}

/* A FIXED-DURATION TWEEN, NOT EXPONENTIAL DECAY.
 *
 * The first version chased the target by a fraction of the remaining
 * distance each frame.  That is the textbook approach and it feels wrong,
 * because the pixel steps it produces on a 25 px row are
 *     10, 6, 4, 2, 1, 1, 1, 0, 0, 0
 * -- a lurch, then a crawl, then several frames where nothing moves at all.
 * Reported as "a bit stuttery", and the numbers agree.
 *
 * Smoothstep over a fixed 8 frames gives
 *      1, 2, 4, 5, 5, 4, 2, 2
 * which accelerates and decelerates symmetrically and never stalls.
 *
 * Re-targeting mid-tween starts a fresh tween FROM THE CURRENT POSITION, so
 * holding the d-pad keeps the column gliding instead of restarting it. */
static void scroll_track(int cur, int n)
{
   if (g_scroll_cur < 0)                    /* first frame: no animation  */
   {
      g_scroll_cur = cur;
      g_scroll = g_scroll_from = g_scroll_to = cur * SCROLL_ONE;
      g_scroll_t = SCROLL_DUR;
      return;
   }
   if (cur != g_scroll_cur)
   {
      int step = cur - g_scroll_cur;
      g_scroll_cur = cur;
      g_scroll_from = g_scroll;             /* glide on from here         */
      g_scroll_to   = cur * SCROLL_ONE;
      g_scroll_t    = 0;
      /* A wrap is a jump of more than half the library; snap through it
       * rather than scrolling the whole way round. */
      if (n > 2 && (step > n / 2 || step < -(n / 2)))
      {
         g_scroll = g_scroll_from = g_scroll_to;
         g_scroll_t = SCROLL_DUR;
      }
   }
   if (g_scroll_t < SCROLL_DUR)
   {
      int e;
      g_scroll_t++;
      e = smoothstep((g_scroll_t * SCROLL_ONE) / SCROLL_DUR);
      g_scroll = g_scroll_from +
                 (((g_scroll_to - g_scroll_from) * e) >> SCROLL_FP);
   }
   else
      g_scroll = g_scroll_to;
}

/* True once the tween has finished.  DECODING IS GATED ON THIS.
 *
 * Nothing in this browser can decode a PNG inside a frame budget -- a 512
 * square cover takes hundreds of milliseconds on Allegrex -- so a decode
 * started while the list is moving stops the list dead until it finishes.
 * The original gate was `idle >= 2`, i.e. 33 ms after the last press, while
 * d-pad repeat arrives every ~100 ms.  Every repeat therefore kicked off a
 * decode, which is why holding a direction hitched and sometimes stalled
 * long enough to draw a whole cover before moving on.
 *
 * The rule is simply: never decode while anything is animating, and not
 * until the user has actually stopped. */
static int scroll_settled(void)
{
   return g_scroll_t >= SCROLL_DUR && g_scroll == g_scroll_to;
}

/* Frames of stillness before each kind of decode is allowed.  The selected
 * cover is what the user is waiting for, so it goes first; neighbours are
 * speculative and wait until the browser is plainly idle. */
#define IDLE_SELECTED  10        /* ~170 ms */
#define IDLE_HERO      14        /* ~230 ms */
#define IDLE_PREFETCH  24        /* ~400 ms */

/* Pixels the column is offset by, relative to the selected row's slot. */
static int scroll_px(int cur, int row_h)
{
   return ((cur * SCROLL_ONE - g_scroll) * row_h) >> SCROLL_FP;
}

/* ---- art fade ------------------------------------------------------------
 * A decoded cover used to appear between one frame and the next.  Ramping it
 * in over ~8 frames also disguises the decode latency, which is the same
 * event seen from the other side. */
#define ART_FADE_STEP 32

static int  g_art_fade;                     /* 0..255 for the current art */
static int  g_art_fade_idx = -1;

static int art_alpha(int rom_idx, const void *art)
{
   if (rom_idx != g_art_fade_idx)
   {
      g_art_fade_idx = rom_idx;
      g_art_fade = 0;
   }
   if (!art)
      return 0;
   g_art_fade += ART_FADE_STEP;
   if (g_art_fade > 255)
      g_art_fade = 255;
   return g_art_fade;
}

#ifdef VITA
/* The Vita's shelf: rows of 33 px (7.6 mm: a row the size of a finger) --
 * six of them where the PSP's 25 px pitch shows eight, the cursor's row two
 * from the top.  L and R page by five. */
#define SHELF_ROWS   5
#define SHELF_SEL    2
#define SHELF_ROW_H  33
#define SHELF_TOP    50
typedef char list_page_is_the_shelfs[LIST_PAGE_ROWS == SHELF_ROWS ? 1 : -1];
#else
#define SHELF_ROWS   7                    /* visible list rows */
#define SHELF_SEL    3                    /* the fixed cursor row */
#define SHELF_ROW_H  25
#define SHELF_TOP    48
#endif
#define ART_X        (480 - 20 - ART_W)
#define ART_Y        40
/* The star column, between the title (to 228) and SAVE (from 247).  The
 * PSP's 234 leaves it one pixel off the S; four to the left reads as a
 * column of its own. */
#ifdef VITA
#define SHELF_STAR_X 230
#else
#define SHELF_STAR_X 234
#endif
#ifdef VITA
#define SHELF_CARD_H ART_H               /* the Vita's card: the cover panel */
#else
#define SHELF_CARD_H 152                 /* the no-art placeholder card */
#endif

/* Warm the cache around the cursor so scrolling never waits on a decode.
 * Deliberately loads at most ONE per call: a burst of six decodes would
 * stutter worse than the pop-in it is meant to cure. */
static void art_prefetch(const char *rom_dir, int cur, int n)
{
   static const int off[] = { 0, 1, -1, 2, -2, 3, -3 };
   unsigned k;
   for (k = 0; k < sizeof(off) / sizeof(off[0]); k++)
   {
      /* `cur` and `n` are list rows; the cache is keyed by ROM. */
      int idx = view_rom(((cur + off[k]) % n + n) % n);
      int j, have = 0;
      for (j = 0; j < ART_SLOTS; j++)
         if (g_art[j].rom_idx == idx && g_art[j].state != 0)
            have = 1;
      if (!have)
      {
         art_get(rom_dir, idx, 1, NULL);  /* decode exactly one, then stop */
         return;
      }
   }
}

static void meta_line(const rom_entry *r, char *out, size_t sz)
{
   unsigned mb = (unsigned)((r->size + (1u << 19)) >> 20);
   snprintf(out, sz, tr("ui.mb"), mb ? mb : 1u);
}

/* Trim to a PIXEL budget: the face is proportional, so a column count
 * clips "WWWW" and "iiii" at wildly different widths. */
static void clip_title(char *t, int px)
{
   int n = (int)strlen(t);
   if (vid_text_w(t) <= px)
      return;
   /* Leave room for the ellipsis, then trim until the whole thing fits.
    * A hard cut is ambiguous -- "Pokemon Mystery Dungeon - Red Rescue Tea"
    * reads as a title someone typed wrong.  Three dots say "there is more"
    * and cost eleven pixels. */
   while (n > 1)
   {
      n = UI_PREV_CHAR(t, n);
      t[n] = 0;
      if (vid_text_w(t) + vid_text_w("...") <= px)
         break;
   }
   /* Do not leave a dangling space or separator before the dots. */
   while (n > 0 && (t[n - 1] == ' ' || t[n - 1] == '-'))
      t[--n] = 0;
   strcpy(t + n, "...");
}

/* Loading stays on the main thread, like every other GU user. Progress is
 * driven by completed reads, not a second thread racing the loader/renderer.
 * Keep the existing large reads; throttle redraws rather than splitting I/O. */
static struct {
   int active, count;
   char title[132]; /* leave room for clip_title's ellipsis */
   unsigned started, stage_at, drawn_at;
   const char *stage[8];
   unsigned elapsed[8];
} g_loading;

/* ---- LAUNCH ART (docs/DISPLAY-FEATURES.md) --------------------------------
 *
 * The game's hero art, taken ONCE when a ROM is picked, becomes the ambient
 * texture (32 KiB of VRAM, ambient_look.h) -- and that same bake is the
 * loading screen's background (Fable's "L2").  Source: the hero the browser
 * already decoded when it is this ROM's (the Marquee shell usually has it);
 * otherwise the Marquee's own decode, by file name, into the same buffer.
 * Then the browser frees its whole art pool exactly as it always did --
 * before fe_host_boot, so the core's startup allocations (residency, JIT
 * tier, the ROM-cache loop) find the heap as they did in 3.1.  The sharp
 * hero is never kept ("L1" would hold 512 KiB through the load).
 *
 * Every step is optional: no art, no VRAM room, or `loading_art = 0` gives
 * the palette loading screen and palette/black bars. */
static int g_launch_taken;       /* a launch has been through here        */
static int g_loading_dumps;      /* harness `loading_dump = N`             */
void ui_loading_dump_shots(int n) { g_loading_dumps = n > 0 ? n : 0; }

static void browser_cart(int cx, int cy, const ui_skin *s);

/* The ambient bars' no-art colour: the console's darkest palette shade. */
uint16_t ui_console_shade(int console)
{
   if (console < FE_CONSOLE_GBA || console >= FE_CONSOLE_COUNT)
      console = FE_CONSOLE_GBA;
   return SKIN_DARK[console].pal[0];
}

static void launch_art_take(void)
{
   int rows;
   if (g_hero_state <= 0 || !g_hero || g_hero_w <= 0 || g_hero_h <= 0)
      return;
   /* The texture is g_hero_tex square: never read a row past it. */
   rows = g_hero_h < g_hero_tex ? g_hero_h : g_hero_tex;
   vid_ambient_bake_art(g_hero, g_hero_tex, g_hero_w, rows,
                        g_hero_precomposed);
}

#ifdef VITA
#include "cover_preload.h"
/* The Home: the highlighted game's cover as the row shows it, from memory
 * (cover_preload.h).  The hero and cover files are not looked up here: the
 * first lookup reads their whole folders, and with the cover check busy on
 * the same card that kept Settings from opening for up to 36 s.  The ambient
 * is a blur under a scrim, so the tile's colours are enough.  Its rounded
 * corners are outside the 480:272 window the bake takes.  1 = baked. */
static int ambient_from_tile(int rom)
{
   enum { N = CP_EDGE * CP_EDGE };
   const size_t sl = ui_rom_stem_length(g_roms[rom].base);
   char stem[CP_NAME];
   unsigned ver = 0;
   uint32_t *px;
   uint16_t *t;
   int rc, i;
   if (!sl || sl >= sizeof(stem))
      return 0;
   memcpy(stem, g_roms[rom].base, sl);
   stem[sl] = '\0';
   px = (uint32_t *)malloc(N * (sizeof(*px) + sizeof(*t)));
   if (!px)
      return 0;
   t = (uint16_t *)(px + N);
   rc = cover_preload_get(stem, px, &ver);
   if (rc == CP_NEW || rc == CP_OLD)
   {
      for (i = 0; i < N; i++)
         t[i] = (uint16_t)((px[i] >> 3 & 31) | (px[i] >> 10 & 63) << 5 |
                           (px[i] >> 19 & 31) << 11);
      vid_ambient_bake_cover(t, CP_EDGE, CP_EDGE, CP_EDGE);
   }
   free(px);
   return rc == CP_NEW || rc == CP_OLD;
}
#endif

/* Without a decoded hero, the launch must not wait on the memory card: the
 * hero decode it used to start here (PNG read, decode, a 1 MiB cache write)
 * held the press for 7 s on a Vita, the screen frozen with no sign the press
 * was taken.  The ambient is a blur, so the cover's thumbnail (one small
 * read, no decode) gives it the same colours; the cover already in the art
 * pool is next; no art at all last.  Returns where it came from: 2
 * thumbnail, 3 pooled cover, 4 the Home's tile, 0 none. */
static int launch_art_quick(int rom)
{
   art_slot a;
   const uint16_t *tex;
#ifdef VITA
   if (g_ui_home)
      return ambient_from_tile(rom) ? 4 : 0;   /* memory only, no card */
   {
      int tw = ART_THUMB_W, th = ART_THUMB_H;
      uint16_t *t = (uint16_t *)malloc((size_t)ART_THUMB_W * ART_THUMB_H * 2);
      if (t)
      {
         int ok = art_thumb_load(rom, t, ART_THUMB_W, &tw, &th) == 0 &&
                  tw > 0 && th > 0;
         if (ok)
            vid_ambient_bake_cover(t, ART_THUMB_W, tw, th);
         free(t);
         if (ok && vid_ambient_source() == 1)
            return 2;
      }
   }
#endif
   memset(&a, 0, sizeof(a));
   tex = art_get(NULL, rom, 0, &a);
   if (tex && a.aw > 0 && a.ah > 0)
   {
      vid_ambient_bake_cover(tex, ART_TEX_W, a.aw,
                             a.ah < ART_TEX_H ? a.ah : ART_TEX_H);
      return 3;
   }
   return 0;
}

/* Browser pick: reuse the decoded hero when it is this ROM's, else the quick
 * way above -- never a decode on the press. */
static void launch_art_from_browser(int rom)
{
   unsigned t0 = sceKernelGetSystemTimeLow();
   int reused = (g_hero_idx == rom && g_hero_state > 0);
   int from = 0;
   FE_EVT_ONLY(t0);
   g_launch_taken = 1;
   if (!g_pcfg.loading_art)
      return;
   if (reused)
   {
      launch_art_take();
      from = 1;
   }
   else
      from = launch_art_quick(rom);
   fe_evt("launch_art_source rom=%s reused=%d from=%d found=%d us=%u",
          g_roms[rom].name, reused, from, vid_ambient_source() == 1,
          (unsigned)sceKernelGetSystemTimeLow() - t0);
}

/* Harness / variant launch: no browser, so decode by the ROM's file name,
 * bake, and free the decode at once -- still before fe_host_boot. */
static void launch_art_from_path(const char *path)
{
   const char *base = strrchr(path, '/');
   unsigned t0 = sceKernelGetSystemTimeLow();
   FE_EVT_ONLY(t0);
   g_launch_taken = 1;
   if (!g_pcfg.loading_art)
      return;
   base = base ? base + 1 : path;
#ifdef VITA
   g_art_no_cache_write = 1;
#endif
   if (hero_decode(HERO_IDX_PATH, base))
      launch_art_take();
#ifdef VITA
   g_art_no_cache_write = 0;
#endif
   art_free_all();
   fe_evt("launch_art_source path=%s reused=0 found=%d us=%u", base,
          vid_ambient_source() == 1,
          (unsigned)sceKernelGetSystemTimeLow() - t0);
}

/* clip_title, measured in the face the loading title is drawn in. */
static void clip_title_hd(char *t, int px)
{
   int n = (int)strlen(t);
   if (vid_text_hd_w(t) <= px)
      return;
   while (n > 1)
   {
      n = UI_PREV_CHAR(t, n);
      t[n] = 0;
      if (vid_text_hd_w(t) + vid_text_hd_w("...") <= px)
         break;
   }
   while (n > 0 && (t[n - 1] == ' ' || t[n - 1] == '-'))
      t[--n] = 0;
   strcpy(t + n, "...");
}

/* "L2": the browser's marquee chrome over the ambient bake, or over the
 * console's palette ramp when there is no art (Fable, loading/). */
void ui_loading_update(const char *stage, unsigned done, unsigned total)
{
   unsigned now = sceKernelGetSystemTimeLow();
   int changed;
   char amount[48];
   const ui_skin *s;
   if (!g_loading.active) return;
   changed = !g_loading.count ||
             strcmp(stage, g_loading.stage[g_loading.count - 1]) != 0;
   if (changed)
   {
      if (g_loading.count)
         g_loading.elapsed[g_loading.count - 1] += now - g_loading.stage_at;
      if (g_loading.count < 8)
         g_loading.stage[g_loading.count++] = stage;
      g_loading.stage_at = now;
   }
   if (!changed && now - g_loading.drawn_at < 100000 && done != total)
      return;
   g_loading.drawn_at = now;
   g_thm = UI_THEME();
   s = skin_of(g_pcfg.console);
   vid_overlay_begin(1);
#ifdef VITA
   if (g_pcfg.theme != 1)
   {
      /* VitAdhoc's loading screen: the game's art (or its console's glow),
       * its name large in the middle, a rounded bar, the dots turning. */
      char title[96], *par;
      int i, phase = (int)((now / 90000u) % 8u);
      vs_rect(0, 0, VS_W, VS_H, HC_BG);
      if (vid_ambient_image(0, 0, VID_SCR_W, VID_SCR_H, 255))
         vs_rect(0, 0, VS_W, VS_H, VS_HEX(0x070B18, 200));
      vs_shadow(280, 120, 400, 260, 130, 170, hm_tint(g_pcfg.console, 60));
      vs_wordmark(36, 26, 34, VS_HEX(0xFFFFFF, 220));
      for (i = 0; i < 8; i++)
      {
         static const signed char ring[8][2] = {
            {0,-11}, {8,-8}, {11,0}, {8,8}, {0,11}, {-8,8}, {-11,0}, {-8,-8}
         };
         vs_circle(VS_W - 56 + ring[i][0], 44 + ring[i][1], 3.2f,
                   VS_HEX(0xFFFFFF, 50 + 25 * ((i + 8 - phase) % 8)));
      }
      snprintf(title, sizeof(title), "%s", g_loading.title);
      par = strstr(title, " (");
      if (par && par != title)
         *par = '\0';
      vs_text_fit(VS_TITLE, title, VS_W - 120);
      vs_text_c(VS_TITLE, VS_W * 0.5f, 214, title, HC_TEXT);
      vs_text_c(VS_BODY, VS_W * 0.5f, 270, stage, HC_TEXT2);
      if (total)
      {
         float f;
         if (done > total) done = total;
         f = (float)done / (float)total;
         vs_rrect(240, 322, 480, 8, 4, HC_GLASS_HI);
         vs_rrect(240, 322, 480.0f * f < 8 ? 8 : 480.0f * f, 8, 4,
                  hm_tint(g_pcfg.console, 255));
         snprintf(amount, sizeof(amount), tr("ui.kib"), done / 1024,
                  (total + 1023) / 1024);
         vs_text_c(VS_CAPTION, VS_W * 0.5f, 342, amount, HC_TEXT3);
      }
      snprintf(amount, sizeof(amount), tr("ui.in_the_game_hold_for_the"),
               ui_menu_chord_text(g_pcfg.console));
      vs_text_c(VS_CAPTION, VS_W * 0.5f, VS_H - 52, amount, HC_TEXT3);
   }
   else
   {
#endif

   /* Background. */
   vid_rect(0, 0, VID_SCR_W, VID_SCR_H,
            g_theme_black ? 0x0000 : C_BG_TOP, 255);
   if (vid_ambient_image(0, 0, VID_SCR_W, VID_SCR_H, 255))
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H, C_BG_TOP, LOAD_SCRIM);
   else
   {
      vid_gradient_a(0, 0, VID_SCR_W, VID_SCR_H, s->pal[0],
                     g_pcfg.theme == 1 ? LOAD_PAL_RAMP_LIGHT
                                       : LOAD_PAL_RAMP_DARK, 0);
      browser_cart(240, 180, s);
   }
   vid_gradient_a(0, 232, VID_SCR_W, 40, C_BG_TOP, 0, LOAD_FOOT_RAMP);

   /* Chrome: wordmark, console card, the busy ring -- the browser's header
    * row (HDR_*), so nothing in it moves when a game is picked. */
   vid_logo(HDR_LOGO_X, HDR_LOGO_Y, C_ACCENT, 255);
   hdr_ring(hdr_card(s, 256), now, C_TITLE);

   /* Title, stage, amount, progress in the console's colour. */
   vid_text_hd(20, 74, g_loading.title, C_SEL);
   vid_text(20, 102, stage, C_ITEM);
   if (total)
   {
      if (done > total) done = total;
      snprintf(amount, sizeof(amount), tr("ui.kib"), done / 1024,
               (total + 1023) / 1024);
      vid_text(460 - vid_text_w(amount), 102, amount, C_DIM);
      vid_rect(20, 126, 440, 3, C_ACCENT_DK, 160);
      vid_rect(20, 126, (int)((unsigned long long)done * 440 / total), 3,
               s->accent, 255);
   }
#ifdef VITA
   /* The one thing a first-time player has to be told, while there is
    * nothing else to read. */
   snprintf(amount, sizeof(amount), tr("ui.in_the_game_hold_for_the_2"),
            ui_menu_chord_text(g_pcfg.console));
   vid_text_center(250, amount, C_DIM);
   }
#endif
   vid_overlay_end();
   if (g_loading_dumps > 0)
   {
      /* Harness: the loading screen is never on screen long under PPSSPP,
       * and neither browser nor game loop runs while it is. */
      extern char g_dir_base[];
      char gp[176];
      static int n;
      g_loading_dumps--;
      snprintf(gp, sizeof(gp), "%s/log/ge_loading_%d" UI_DUMP_EXT, g_dir_base,
               n++);
      if (vid_dump_ge(gp) == 0)
         fe_evt("ge_dump file=ge_loading_%d" UI_DUMP_EXT " ui=1", n - 1);
   }
   vid_swap();
   /* Ensure the status is actually visible BEFORE the next blocking call.
    * The existing swap path still owns all display-buffer safety. */
   sceDisplayWaitVblankStart();
}

void ui_loading_begin(const char *path)
{
   const char *name = strrchr(path, '/');
   char *dot;
   if (g_loading.active) return; /* browser already started the timer */
   g_ret_on = 0;   /* a launch with no browser: no crossfade to finish */
   /* No browser pick came first (harness or variant launch): fetch the
    * art by file name, before the core's allocations. */
   if (!g_launch_taken)
      launch_art_from_path(path);
   memset(&g_loading, 0, sizeof(g_loading));
   g_loading.active = 1;
   g_loading.started = sceKernelGetSystemTimeLow();
   snprintf(g_loading.title, sizeof(g_loading.title) - 4, "%s", name ? name + 1 : path);
   dot = strrchr(g_loading.title, '.');
   if (dot) *dot = 0;
   clip_title_hd(g_loading.title, 440);
   ui_loading_update(tr("ui.remembering_game"), 0, 0);
}

/* A full-screen notice for a boot that cannot continue (docs/MEMORY-BUDGET.md:
 * the memory gate; a save that could not be read).  Held until a button is
 * pressed or hold_ms passes, so an unattended rig still returns to the XMB. */
void ui_notice(const char *title, const char *l1, const char *l2,
               const char *l3, unsigned hold_ms)
{
   unsigned t0 = sceKernelGetSystemTimeLow();
   SceCtrlData pad;
   g_loading.active = 0;
   do
   {
      vid_overlay_begin(1);
      page(title, NULL);
      if (l1) vid_text_center(96, l1, C_WARN);
      if (l2) vid_text_center(124, l2, C_ITEM);
      if (l3) vid_text_center(152, l3, C_ITEM);
      vid_text_center(200, tr("ui.press_any_button_to_return_to"),
                      C_DIM);
      vid_overlay_end();
      vid_swap();
      sceDisplayWaitVblankStart();
      memset(&pad, 0, sizeof(pad));
      sceCtrlPeekBufferPositive(&pad, 1);
      if ((pad.Buttons & 0xF3F9u) &&
          sceKernelGetSystemTimeLow() - t0 > 500000u)   /* not a held key */
         break;
   } while (sceKernelGetSystemTimeLow() - t0 < hold_ms * 1000u);
}

void ui_loading_finish(int success)
{
   unsigned now = sceKernelGetSystemTimeLow();
   if (!g_loading.active) return;
   if (g_loading.count)
      g_loading.elapsed[g_loading.count - 1] += now - g_loading.stage_at;
   g_loading.active = 0;
#ifdef GPSP_ROMLOAD_DIAGNOSTICS
   /* Test builds only: one small write AFTER timing, no per-read logging.
    * This measures the real storage/CPU, which PPSSPP cannot price. */
   {
      extern char g_dir_base[];
      char path[256];
      FILE *f;
      int i;
      snprintf(path, sizeof(path), "%s/ROMLOAD.TXT", g_dir_base);
      f = fopen(path, "w");
      if (f)
      {
         fprintf(f, "result=%s total_us=%u\n", success ? "ok" : "failed",
                  now - g_loading.started);
         for (i = 0; i < g_loading.count; i++)
            fprintf(f, "%s: %u us\n", g_loading.stage[i], g_loading.elapsed[i]);
         fclose(f);
      }
   }
#else
   (void)success;
#endif
}

/* HORIZONTAL SCROLL FOR THE SELECTED TITLE.
 *
 * Truncation is honest but it still hides the end of a long name, and the
 * selected row is the one the user is actually reading.  So that one -- and
 * only that one, because more than one moving thing is noise -- slides left
 * to reveal the rest, then returns.
 *
 * Dwell at each end: motion that starts the instant you arrive is unreadable,
 * and motion that never rests is exhausting.  ~1.3 s still, then ~30 px/s,
 * then still again before it snaps back. */
#define MARQ_DWELL   80          /* frames held at each end (~1.3 s)      */
#define MARQ_SPEED   2           /* frames per pixel travelled            */

static int g_marq_t;
static int g_marq_idx = -1;

/* Pixels to shift the selected title left; 0 when it fits or is resting. */
static int marquee_offset(int rom_idx, const char *full, int px)
{
   /* MEASURE WITH THE FACE IT IS DRAWN IN.  This asked vid_text_w (Regular
    * 15 px) about a string rendered with vid_text_hd (SemiBold 19 px), so
    * anything that overflowed at 19 but fitted at 15 never scrolled -- which
    * is most of them.  The ones that did scroll also stopped short, because
    * `over` was computed from the narrower face. */
   int over = vid_text_hd_w(full) - px;
   int travel, cycle, t;

   if (rom_idx != g_marq_idx)
   {
      g_marq_idx = rom_idx;
      g_marq_t = 0;
   }
   if (over <= 0)
      return 0;                      /* fits: never moves */
   g_marq_t++;
   travel = over * MARQ_SPEED;
   cycle  = MARQ_DWELL + travel + MARQ_DWELL;
   t = g_marq_t % cycle;
   if (t < MARQ_DWELL)
      return 0;
   if (t < MARQ_DWELL + travel)
      return (t - MARQ_DWELL) / MARQ_SPEED;
   return over;
}

/* ---- SHELL A: Shelf ---------------------------------------------------- */
/* `n` is the rows in the current view (favourites or all); `n_scan` is the
 * scan, for the games count. */
static void shell_shelf(const char *rom_dir, int cur, int n, int n_scan,
                        int idle)
{
   const uint16_t *art;
   char buf[64], title[64];
   int i, sy;

   /* APPLY THE THEME.  g_thm was only ever assigned inside page(), which
    * the browser does not call -- so the gallery rendered with whatever
    * palette the last menu screen happened to leave behind.  Boot went
    * to the browser dark; opening Settings and coming back made it
    * light.  Set it where the drawing happens. */
   g_thm = UI_THEME();

   scroll_track(cur, n);

   vid_rect(0, 0, 480, 272, C_BG_TOP, 255);

   vid_logo(HDR_LOGO_X, HDR_LOGO_Y, C_ACCENT, 255);
   browser_header(n_scan);

   /* The selection band does NOT move -- it is the fixed thing the list
    * slides under.  Only the rows take the scroll offset.  Its edge is the
    * console colour: one of the three places that colour is spent. */
   /* Cap height centred on the selected row's text (vid_band_y): 7 px of
    * card above the capitals and 7 below.  It was `- 4`: 8 above, 6 below. */
   vid_rect(0, vid_band_y(SHELF_TOP + SHELF_SEL * SHELF_ROW_H, SHELF_ROW_H),
            300, SHELF_ROW_H, C_CARD, 255);
   vid_rect(0, vid_band_y(SHELF_TOP + SHELF_SEL * SHELF_ROW_H, SHELF_ROW_H),
            3, SHELF_ROW_H, C_CON, 255);

   sy = scroll_px(cur, SHELF_ROW_H) + g_fx_dy;

   /* CLIP THE LIST.  A row sliding in from above used to be drawn wherever
    * the tween put it, which with the wordmark now occupying y=8..30 meant
    * the incoming title crossed the logo.  Clipping cuts it at the boundary
    * instead, so the column slides UNDER the header the way it should. */
   vid_clip(0, SHELF_TOP - 6, 300, 246 - (SHELF_TOP - 6));

   /* One row of overscan each side, so a row sliding in is drawn before it
    * reaches the visible band instead of appearing at the edge. */
   for (i = -1; i <= SHELF_ROWS; i++)
   {
      int rel = i - SHELF_SEL;
      int idx = view_rom(((cur + rel) % n + n) % n);
      int y   = SHELF_TOP + i * SHELF_ROW_H + sy;
      int d   = rel < 0 ? -rel : rel;
      int dx, fade;
      uint16_t col = (d == 0) ? C_SEL : (d == 1) ? C_ITEM : C_DIM;

      if (y < SHELF_TOP - SHELF_ROW_H || y > 240)
         continue;

      /* Short libraries do not wrap: padding a 3-game list with repeats
       * reads as a bug, not as a carousel. */
      if (n < SHELF_ROWS && (cur + rel < 0 || cur + rel >= n))
         continue;

      row_fx(rel, &dx, &fade);
      col = mix565(col, C_BG_TOP, fade);
#ifdef VITA
      /* The row's box, where the list shows (48..246), id = its place in
       * the view. */
      {
         int ty = vid_band_y(y, SHELF_ROW_H), th = SHELF_ROW_H;
         if (ty < SHELF_TOP - 6) { th -= SHELF_TOP - 6 - ty; ty = SHELF_TOP - 6; }
         if (ty + th > 246) th = 246 - ty;
         UI_TCH_ROW(((cur + rel) % n + n) % n, 0, ty, 300, th);
      }
#endif
      rom_list_name(idx, title, sizeof(title));
      /* 208, not 232: the star column sits between the title and SAVE. */
      clip_title(title, 208);
      vid_text(20 + dx, y, title, col);
      if (g_roms[idx].is_fav && !(g_pop.active && g_pop.view == cur + rel))
         vid_text(SHELF_STAR_X + dx, y, VID_GLYPH_STAR,
                  mix565(d == 0 ? C_CON : mix565(C_CON, C_BG_TOP, 115),
                         C_BG_TOP, fade));
      if (rom_has_sav(idx))
         vid_text(288 - vid_text_w(tr("ui.save_badge")) + dx, y, tr("ui.save_badge"),
                  mix565(d == 0 ? C_ACCENT : C_ACCENT_DK, C_BG_TOP, fade));
   }
   vid_clip_off();
   browser_pop_draw(SHELF_STAR_X, SHELF_TOP + SHELF_SEL * SHELF_ROW_H + sy,
                    SHELF_ROW_H, cur);

   {
      /* The cover is TOP-anchored in the panel and the caption follows its
       * real bottom edge, not the frame's.  Centring instead left a square
       * libretro boxart floating with dead space under it and pushed the
       * caption into the footer. */
      art_slot a;
      int ax = ART_X, ay = ART_Y, bot, rom = view_rom(cur);
      a.aw = ART_W; a.ah = ART_H;
      art = art_get(rom_dir, rom, idle >= IDLE_SELECTED && scroll_settled(), &a);
      if (art)
      {
         int al = (art_alpha(rom, art) * (256 - g_fx_fade)) >> 8;
#ifdef VITA
         /* a.aw x a.ah are TEXELS here (up to 256x320, or a PSP pack's
          * 128x176); the panel is ART_W x ART_H logical pixels. */
         int lw, lh;
         art_fit(a.aw, a.ah, ART_W, ART_H, &lw, &lh);
#else
         int lw = a.aw, lh = a.ah;
#endif
         ax = ART_X + (ART_W - lw) / 2;
         vid_rect(ax + 3, ay + 4, lw, lh, C_SHADOW, (90 * al) / 255);
         vid_image(ax, ay, lw, lh, art,
                   ART_TEX_W, ART_TEX_H, a.aw, a.ah, al);
         bot = ay + lh;
      }
      else
      {
         art_alpha(rom, NULL);          /* arm the fade for when it lands */
         /* SHORTER than a full cover.  At ART_H the caption under it landed
          * at y=226 and y=244, and the 16 px "save present" line ran through
          * the footer divider (246) into the hint row (252) -- on every game
          * with no art.  152 puts the two lines at 202 and 220. */
         card_template(ART_X, ART_Y, ART_W, SHELF_CARD_H, &g_roms[rom]);
         bot = ART_Y + SHELF_CARD_H;
      }
      /* The cover (or its template card): tap to play. */
      UI_TCH_BTN(PSP_CTRL_CROSS, ART_X - 8, ART_Y, ART_W + 16, ART_H);
      meta_line(&g_roms[rom], buf, sizeof(buf));
      vid_text(ART_X, bot + 10, buf, mix565(C_DIM, C_BG_TOP, g_fx_fade));
      vid_text(ART_X, bot + 28,
               rom_has_sav(rom) ? tr("ui.save_present") : tr("ui.no_save"),
               mix565(rom_has_sav(rom) ? C_VALUE : C_DIM, C_BG_TOP,
                      g_fx_fade));
   }

   vid_rect(0, 246, 480, 1, C_CARD, 255);
   browser_footer(n, g_roms[view_rom(cur)].is_fav);
}

/* ---- SHELL B: Marquee -------------------------------------------------- */
#define MQ_ROW_H  24
#define MQ_MID    176            /* the selected row; everything else moves */

static int browser_rom_state_path(const char *rom_dir, int rom_idx,
                                  unsigned slot, char *out, size_t out_sz)
{
   char rom_path[PSP_FILE_PATH_CAP];
#ifdef VITA
   extern char g_dir_base[];
#endif
   if (psp_rom_path_join(rom_path, sizeof(rom_path), rom_dir,
                         g_roms[rom_idx].name) != 0)
      return -1;
   /* The browsing console is the console the game will boot as. */
#ifdef VITA
   if (sidecar_state1(out, out_sz, g_dir_base, rom_path,
                      (fe_console_t)g_pcfg.console) != 0)
      return -1;
#else
   if (psp_rom_path_suffix(out, out_sz, rom_path,
                           psp_state_slot1_suffix(
                              (fe_console_t)g_pcfg.console)) != 0)
      return -1;
#endif
   return psp_state_path_for_slot(out, out_sz, out, slot);
}

#ifdef VITA
/* What an older version left beside this game: moved under the app folder
 * (psp/sidecar.h) before the slots are looked for. */
static void browser_rom_migrate(const char *rom_dir, int rom_idx)
{
   char rom_path[PSP_FILE_PATH_CAP], now[PSP_FILE_PATH_CAP],
        was[PSP_FILE_PATH_CAP];
   char flat[PSP_FILE_PATH_CAP];
   sidecar_mig mig;
   if (psp_rom_path_join(rom_path, sizeof(rom_path), rom_dir,
                         g_roms[rom_idx].name) != 0 ||
       browser_rom_state_path(rom_dir, rom_idx, 1, now, sizeof(now)) != 0 ||
       sidecar_legacy_state1(was, sizeof(was), rom_path,
                             (fe_console_t)g_pcfg.console) != 0)
      return;
   if (sidecar_flat_of(flat, sizeof(flat), now) != 0)
      flat[0] = '\0';
   sidecar_migrate_game(was, flat, now, &mig);
   if (mig.moved || mig.copied)
      fe_evt("sidecar_migrate rom=%s moved=%u copied=%u failed=%u kept=%u",
             rom_path, mig.moved, mig.copied, mig.failed, mig.kept);
}
#endif

static int browser_rom_has_state(const char *rom_dir, int rom_idx)
{
#ifdef VITA
   if (g_ui_home) return home_cached_states(rom_idx);
   browser_rom_migrate(rom_dir, rom_idx);
#endif
   SceIoStat st;
   char path[PSP_FILE_PATH_CAP];
   int slot, any = 0;
   for (slot = 1; slot <= PSP_STATE_SLOT_COUNT; slot++)
   {
      path[0] = '\0';
      g_browser_state_exists[slot - 1] =
         browser_rom_state_path(rom_dir, rom_idx, (unsigned)slot,
                                path, sizeof(path)) == 0 &&
         sceIoGetstat(path, &st) >= 0;
      if (!g_browser_state_exists[slot - 1])
      {
         char old[PSP_FILE_PATH_CAP + 4];
         if (path[0] && snprintf(old, sizeof(old), "%s.old", path) < (int)sizeof(old))
            g_browser_state_exists[slot - 1] = sceIoGetstat(old, &st) >= 0;
      }
      any |= g_browser_state_exists[slot - 1];
   }
   return any;
}

static void browser_preview_load_one(const char *rom_dir, int rom_idx)
{
   int i;
   char state_path[PSP_FILE_PATH_CAP], thumb_path[PSP_STATE_THUMB_PATH_CAP];
   unsigned char hdr[PSP_STATE_THUMB_HEADER_SIZE];
   SceIoStat state_stat;
   SceUID fd;
   uint16_t *dst;
   size_t bytes = (size_t)PSP_STATE_THUMB_WIDTH * PSP_STATE_THUMB_HEIGHT * 2;
   if (!g_browser_state_open || !g_browser_previews)
      return;
   if (g_browser_preview_rom != rom_idx)
   {
      memset(g_browser_preview_status, 0, sizeof(g_browser_preview_status));
      memset(g_browser_previews, 0, PSP_STATE_SLOT_COUNT *
             PSP_STATE_THUMB_WIDTH * PSP_STATE_THUMB_TEX_HEIGHT * 2);
      UI_TEX_GONE(g_browser_previews, PSP_STATE_SLOT_COUNT *
                  PSP_STATE_THUMB_WIDTH * PSP_STATE_THUMB_TEX_HEIGHT * 2);
      g_browser_preview_rom = rom_idx;
   }
   for (i = 0; i < PSP_STATE_SLOT_COUNT; i++)
      if (!g_browser_preview_status[i])
         break;
   if (i == PSP_STATE_SLOT_COUNT)
      return;
   g_browser_preview_status[i] = 2; /* missing/invalid unless fully read */
   if (browser_rom_state_path(rom_dir, rom_idx, (unsigned)i + 1,
                              state_path, sizeof(state_path)) != 0 ||
       sceIoGetstat(state_path, &state_stat) < 0 ||
       psp_state_thumb_path(thumb_path, sizeof(thumb_path), state_path) != 0)
      return;
   fd = sceIoOpen(thumb_path, PSP_O_RDONLY, 0);
   if (fd < 0)
      return;
   if (sceIoRead(fd, hdr, sizeof(hdr)) != sizeof(hdr) ||
       memcmp(hdr, PSP_STATE_THUMB_MAGIC, 4) != 0 ||
       hdr[4] != PSP_STATE_THUMB_WIDTH || hdr[5] != 0 ||
       hdr[6] != PSP_STATE_THUMB_HEIGHT || hdr[7] != 0 ||
       hdr[8] != PSP_STATE_THUMB_WIDTH || hdr[9] != 0)
   {
      sceIoClose(fd);
      return;
   }
   dst = g_browser_previews + (size_t)i * PSP_STATE_THUMB_WIDTH *
         PSP_STATE_THUMB_TEX_HEIGHT;
   if (sceIoRead(fd, dst, bytes) == (int)bytes)
      g_browser_preview_status[i] = 1;
   UI_TEX_GONE(dst, bytes);
   sceIoClose(fd);
}

static void browser_state_cache_free(void)
{
   UI_TEX_GONE(g_browser_previews, PSP_STATE_SLOT_COUNT *
               PSP_STATE_THUMB_WIDTH * PSP_STATE_THUMB_TEX_HEIGHT * 2);
   if (g_browser_previews)
      free(g_browser_previews);
   g_browser_previews = NULL;
   g_browser_state_open = 0;
   g_shelf_del = 0;
   g_browser_preview_rom = -1;
   g_browser_panel_t = 0;
   memset(g_browser_preview_status, 0, sizeof(g_browser_preview_status));
}

static void browser_state_panel(const char *rom_dir, int cur, int n)
{
   char title[64];
   int i, x;
   if (g_browser_state_open && g_browser_panel_t < PANEL_FRAMES)
      g_browser_panel_t++;
   else if (!g_browser_state_open && g_browser_panel_t > 0)
      g_browser_panel_t--;
   if (!g_browser_panel_t)
      return;
   /* Ease-out on the way in; running the same curve backwards on the way
    * out makes the close accelerate away, which reads as dismissal. */
   x = 480 - (202 * ease_out(g_browser_panel_t * 256 / PANEL_FRAMES) >> 8);
   /* Thumbnails only once the panel has landed: one read per frame then is
    * invisible, one read per frame during the slide was the stutter. */
   if (g_browser_state_open && g_browser_panel_t == PANEL_FRAMES)
      browser_preview_load_one(rom_dir, cur);
   vid_rect(x, 0, 480 - x, 272, C_BG_TOP, 255);
   vid_rect(x, 0, 2, 272, C_ACCENT, 255);
#ifdef VITA
   /* The shelf is a drawer over the list: a tap beside it closes it. */
   if (g_browser_state_open)
      tch_modal(PSP_CTRL_CIRCLE);
#endif
   vid_text(x + 14, 12, tr("ui.save_states_2"), C_SEL);
   rom_display_name(&g_roms[cur], title, sizeof(title), 1);
   clip_title(title, 174);
   vid_text(x + 14, 34, title, C_DIM);
   psp_state_slot_top(g_browser_state_slot - 1, &g_shelf_top);
   for (i = g_shelf_top; i < PSP_STATE_SLOT_COUNT &&
                         i < g_shelf_top + PSP_STATE_SLOTS_SHOWN; i++)
   {
      /* The card is y-3..y+28 (32 rows).  Its two lines, 14 apart, are
       * placed as one block with their cap heights centred in it
       * (vid_text_y_in over the card less one line pitch): capitals from
       * y to y+24, 3 rows of card above and 4 below.  They were at y+1 and
       * y+15, which put the second line's capitals on the card's bottom
       * edge and "empty"'s descenders 4 px past it. */
      int y = 62 + (i - g_shelf_top) * 35, exists = g_browser_state_exists[i];
      int ty = vid_text_y_in(y - 3, 32 - 14);
      vid_rect(x + 10, y - 3, 182, 32,
               i + 1 == g_browser_state_slot ? C_CARD : C_BG_TOP, 255);
      if (g_browser_previews && g_browser_preview_status[i] == 1)
         vid_image(x + 14, y - 1, 42, 28,
                   g_browser_previews + (size_t)i * PSP_STATE_THUMB_WIDTH *
                      PSP_STATE_THUMB_TEX_HEIGHT,
                   PSP_STATE_THUMB_WIDTH, PSP_STATE_THUMB_TEX_HEIGHT,
                   PSP_STATE_THUMB_WIDTH, PSP_STATE_THUMB_HEIGHT, 255);
      else
      {
         vid_rect(x + 14, y - 1, 42, 28, C_HDR_BOT, 255);
         vid_text(x + 15, vid_text_y_in(y - 1, 28), exists ? tr("ui.slot_old") : tr("ui.slot_empty"),
                  C_DIM);
      }
      {
         char slot[16];
         snprintf(slot, sizeof(slot), tr("ui.slot"), i + 1);
         vid_text(x + 66, ty, slot, C_SEL);
      }
      vid_text(x + 66, ty + 14, exists ? tr("ui.slot_state_saved") : tr("ui.slot_empty"),
               exists ? C_VALUE : C_DIM);
#ifdef VITA
      if (g_browser_state_open && !g_shelf_del)
         UI_TCH_ROW(i, x + 2, y - 4, 480 - x - 2, 35);
#endif
   }
   vid_rect(x + 10, 238, 182, 1, C_CARD, 255);
   if (g_shelf_del)
   {
      /* The question is a plate, as in game: the panel's hint lines give
       * way to it, so the answer keys are where the eye already is. */
      char q[32];
      snprintf(q, sizeof(q), tr("ui.delete_slot"), g_shelf_del);
      vid_rect(x + 2, 239, 480 - x - 2, 33, C_ACCENT, 40);
      vid_text(x + 14, 241, q, C_SEL);
      vid_text(x + 14, 254, tr("ui.x_delete_o_keep"), C_SEL);
#ifdef VITA
      tch_hints_box(x + 14, tr("ui.x_delete_o_keep"), 240, 32);
#endif
   }
   else if (g_shelf_note[0])
   {
      vid_rect(x + 2, 239, 480 - x - 2, 33, C_ACCENT, 40);
      vid_text(x + 14, 241, g_shelf_note, C_SEL);
      vid_text(x + 14, 254, tr("ui.x_load_o_close"), C_DIM);
   }
   else
   {
      vid_text(x + 14, 241, g_browser_state_exists[g_browser_state_slot - 1]
                  ? tr("ui.up_dn_slot_sq_delete") : tr("ui.up_dn_slot"),
               C_DIM);
      vid_text(x + 14, 254, tr("ui.x_load_o_close"), C_DIM);
#ifdef VITA
      if (g_browser_state_open)
      {
         if (g_browser_state_exists[g_browser_state_slot - 1])
            tch_hints_box(x + 14, tr("ui.up_dn_slot_sq_delete"),
                          232, 20);
         tch_hints_box(x + 14, tr("ui.x_load_o_close"), 252,
                       20);
      }
#endif
   }
   (void)n;
}

static void shell_marquee(const char *rom_dir, int cur, int n, int n_scan,
                          int idle)
{
   int sy, rom = view_rom(cur);
   (void)rom_dir;   /* the hero cache is keyed by index, not path */

   /* APPLY THE THEME.  g_thm was only ever assigned inside page(), which
    * the browser does not call -- so the gallery rendered with whatever
    * palette the last menu screen happened to leave behind.  Boot went
    * to the browser dark; opening Settings and coming back made it
    * light.  Set it where the drawing happens. */
   g_thm = UI_THEME();

   scroll_track(cur, n);
   /* The hero is a SEPARATE, larger decode of the same file -- the shelf
    * thumbnail stretched to 480 wide is the blurry mess this replaces. */
   const uint16_t *hero = hero_get(rom, idle >= IDLE_HERO && scroll_settled());
   char buf[64], title[64];
   int i;

   vid_rect(0, 0, 480, 272, C_BG_TOP, 255);
   if (hero)
   {
      /* Full-bleed COVER: scale to the screen width, keep the aspect, and
       * let the overflow crop off the top and bottom.  Fitting instead
       * would letterbox the background, which reads as a bug. */
      int bh = (int)((long)480 * g_hero_h / (g_hero_w ? g_hero_w : 1));
      /* Fades in on arrival, so a hero that took a moment to decode eases
       * into place rather than replacing the flat background in one frame.
       * And out again as the console switch fans the list away. */
      vid_image(0, (272 - bh) / 2, 480, bh, hero,
                g_hero_tex, g_hero_tex, g_hero_w, g_hero_h,
                (art_alpha(rom, hero) * (256 - g_fx_fade)) >> 8);
      /* Scrim by PROVENANCE.  Art from hero/ was composed for this shell --
       * already exposed for white text, already quiet on the left -- so it
       * needs a light touch.  A cover the emulator cropped itself has had no
       * such treatment and still needs the heavy one.  Using 205 on both
       * turns the good art black. */
      vid_rect(0, 0, 480, 272, C_BG_TOP,
               g_hero_precomposed ? 85 : 205);

      /* Footer band, drawn HERE rather than baked into the art -- baking it
       * put a hard horizontal seam across every image.  ONE alpha ramp, not
       * a stack of rects: four 8 px steps were invisible on the dark theme
       * and four obvious white bands on the light one, because the eye reads
       * banding against a pale ground far more easily. */
      vid_gradient_a(0, 232, 480, 40, C_BG_TOP, 0, 190);
   }

   vid_logo(HDR_LOGO_X, HDR_LOGO_Y, C_ACCENT, 255);
   browser_header(n_scan);

   {
      /* Drawn scrolled and then masked, so the text slides UNDER the edge of
       * the panel instead of appearing to run off the screen. */
      char full[64];
      int off;
      rom_list_name(rom, full, sizeof(full));
      off = marquee_offset(rom, full, 244);
      vid_clip(20, 68, 244, 30);
      vid_text_hd(20 - off, 74 - g_fx_dy, full,
                  mix565(C_SEL, C_BG_TOP, g_fx_fade));
      vid_clip_off();
      /* The big title, and the art beside the list: tap to play. */
      UI_TCH_BTN(PSP_CTRL_CROSS, 0, 60, 290, 60);
      UI_TCH_BTN(PSP_CTRL_CROSS, 300, 44, 180, 190);
   }

   meta_line(&g_roms[rom], buf, sizeof(buf));
   vid_text(20, 102 - g_fx_dy, buf, mix565(C_ITEM, C_BG_TOP, g_fx_fade));
   vid_text(20 + vid_text_w(buf) + 14, 102 - g_fx_dy,
            rom_has_sav(rom) ? tr("ui.save_present") : tr("ui.no_save"),
            mix565(rom_has_sav(rom) ? C_VALUE : C_DIM, C_BG_TOP, g_fx_fade));

   /* FIVE rows, not three.  At 24 px pitch they span 128..224, which clears
    * the metadata line (ends ~117) and the footer ramp (starts 240).  The
    * selected row stays at 176 so nothing else on the screen moves. */
   sy = scroll_px(cur, MQ_ROW_H) + g_fx_dy;
   for (i = -3; i <= 3; i++)          /* one row of overscan each side */
   {
      int idx = view_rom(((cur + i) % n + n) % n);
      int y   = MQ_MID + i * MQ_ROW_H + sy;
      int d   = i < 0 ? -i : i;
      int dx, fade;
      uint16_t col;
      /* Short libraries do not wrap (the Shelf's rule): with fewer games
       * than the five rows, a repeat reads as a bug, not a carousel.  This
       * was `n < 3` from the three-row marquee and never followed the row
       * count up, which is how a four-game favourites view showed its
       * first game twice. */
      if (n < 5 && (cur + i < 0 || cur + i >= n))
         continue;
      if (y < MQ_MID - 2 * MQ_ROW_H - 4 || y > MQ_MID + 2 * MQ_ROW_H + 4)
         continue;
      row_fx(i, &dx, &fade);
      UI_TCH_ROW(((cur + i) % n + n) % n, 0, vid_band_y(y, MQ_ROW_H), 290,
                 MQ_ROW_H);
      rom_list_name(idx, title, sizeof(title));
      clip_title(title, 232);
      /* The far rows fade out, so five entries do not read as a wall of
       * text competing with the artwork behind them. */
      col = d == 0 ? C_SEL : (d == 1 ? C_ITEM : C_DIM);
      vid_text(32 + dx, y, title, mix565(col, C_BG_TOP, fade));
      /* The star column, past the title's 232 px budget.  Full console
       * colour on the cursor row, walked halfway to the background on the
       * others so it marks without shouting. */
      if (g_roms[idx].is_fav && !(g_pop.active && g_pop.view == cur + i))
         vid_text(270 + dx, y, VID_GLYPH_STAR,
                  mix565(d == 0 ? C_CON : mix565(C_CON, C_BG_TOP, 115),
                         C_BG_TOP, fade));
   }
   /* The selection edge shrinks away with the outgoing list and grows back
    * with the new one. */
   {
      int h = g_fx_out ? (21 * (256 - g_fx_out)) >> 8
            : g_fx_in >= 0 ? (21 * ease_out((g_fx_in * 256) / SW_ROWS_IN)) >> 8
            : 21;
      if (h > 0)
         vid_rect(20, vid_band_y(MQ_MID, 21) + (21 - h) / 2, 3, h, C_CON,
                  255);
   }
   browser_pop_draw(270, MQ_MID + sy, MQ_ROW_H, cur);

   browser_footer(n, g_roms[rom].is_fav);
}

/* ---- empty states ---------------------------------------------------------
 * Both wear the console's identity, so a bare GBC folder still looks like
 * GBC.  The cartridge is eight rects: GBA carts are wide, GB/GBC carts tall
 * with the notch, and the label is the palette stripe.  The empty
 * favourites view shows the outline star it is asking for. */
static void browser_cart(int cx, int cy, const ui_skin *s)
{
   uint16_t body = g_pcfg.theme == 1 ? RGB565(0xD6, 0xD6, 0xD3)
                                     : RGB565(0x2C, 0x2C, 0x2C);
   uint16_t lip  = g_pcfg.theme == 1 ? RGB565(0xC2, 0xC2, 0xBE)
                                     : RGB565(0x3A, 0x3A, 0x3A);
   int k, lx, ly, lw, lh;
   if (s->cart_wide)
   {
      vid_rect(cx - 24, cy - 15, 48, 30, body, 255);
      vid_rect(cx - 24, cy - 15, 48, 4, lip, 255);
      lx = cx - 16; ly = cy - 6; lw = 32; lh = 14;
   }
   else
   {
      vid_rect(cx - 17, cy - 21, 28, 42, body, 255);
      vid_rect(cx + 11, cy - 15, 6, 36, body, 255);
      vid_rect(cx - 17, cy - 21, 34, 3, lip, 255);
      lx = cx - 11; ly = cy - 12; lw = 22; lh = 20;
   }
   vid_rect(lx, ly, lw, lh, C_BG_TOP, 120);
   for (k = 0; k < s->pal_n; k++)
      vid_rect(lx + (k * lw) / s->pal_n, ly,
               ((k + 1) * lw) / s->pal_n - (k * lw) / s->pal_n, lh,
               s->pal[k], 230);
}

#ifdef VITA
static int vita_browser_others(const char *rom_dir);
static void vita_browser_empty(const char *rom_dir, const ui_skin *s,
                               uint16_t sel, uint16_t item, uint16_t dim);
#endif
static void browser_empty(const char *rom_dir, int n_scan)
{
   const ui_skin *s = skin_of(g_pcfg.console);
   char msg[64];
   uint16_t sel = mix565(C_SEL, C_BG_TOP, g_fx_fade);
   uint16_t item = mix565(C_ITEM, C_BG_TOP, g_fx_fade);
   uint16_t dim = mix565(C_DIM, C_BG_TOP, g_fx_fade);

   g_thm = UI_THEME();
#ifdef VITA
   if (g_ui_home)
   {
      home_empty(rom_dir, n_scan);
      (void)sel; (void)item; (void)dim; (void)msg; (void)s;
      return;
   }
#endif
   vid_rect(0, 0, 480, 272, C_BG_TOP, 255);
   vid_logo(HDR_LOGO_X, HDR_LOGO_Y, C_ACCENT, 255);
#ifdef VITA
   if (g_find[0])
   {
      char query[96];
      browser_header(n_scan);
      vid_text_center(112, tr("ui.no_games_match"), sel);
      snprintf(query, sizeof(query), "\"%s\"", g_find);
      clip_title(query, 440);
      vid_text_center(146, query, item);
      vid_text_center(188, tr("ui.o_clear"), dim);
      UI_TCH_BTN(PSP_CTRL_CIRCLE, 150, 176, 180, 36);
      browser_footer(0, 0);
      return;
   }
   g_bh_plain = !g_browser_favs && n_scan == 0 &&
                vita_browser_others(rom_dir) == 0;
   browser_header(n_scan);
   g_bh_plain = 0;
   if (!g_browser_favs)
   {
      vita_browser_empty(rom_dir, s, sel, item, dim);
      browser_footer(0, 0);
      return;
   }
#else
   browser_header(n_scan);
#endif
   if (g_browser_favs)
   {
      vid_text_hd(240 - vid_text_hd_w(VID_GLYPH_STAR_O) / 2, 88,
                  VID_GLYPH_STAR_O, mix565(C_CON, C_BG_TOP, g_fx_fade));
#ifdef VITA
      if (g_view_kind > VK_STAR)
      {
         snprintf(msg, sizeof(msg), tr("ui.no_games_in_this_view"), s->id);
         vid_text_hd((480 - vid_text_hd_w(msg)) / 2, 126, msg, sel);
         vid_text_center(160, g_view_kind == VK_COLL
                         ? tr("ui.select_sq_on_a_game_adds")
                         : g_view_kind == VK_LPL
                         ? tr("ui.a_retroarch_playlist_it_cannot_be")
                         : g_view_kind == VK_MOST
                         ? tr("ui.the_games_you_play_show_up")
                         : tr("ui.the_games_you_have_not_started"), item);
         vid_text_center(182, tr("ui.select_next_view_2"), dim);
      }
      else
      {
#endif
      snprintf(msg, sizeof(msg), tr("ui.no_favourites_yet"), s->id);
      vid_text_hd((480 - vid_text_hd_w(msg)) / 2, 126, msg, sel);
      vid_text_center(160, tr("ui.press_sq_on_a_game_to"), item);
      vid_text_center(182, tr("ui.select_all_games_2"), dim);
#ifdef VITA
      }
#endif
   }
   else
   {
      browser_cart(240, 104, s);
      snprintf(msg, sizeof(msg), tr("ui.no_roms_found"), s->ext);
      vid_text_hd((480 - vid_text_hd_w(msg)) / 2, 130, msg, sel);
      /* The folder on one line when it fits, on its own line when not:
       * a memory stick path can be long. */
      snprintf(msg, sizeof(msg), tr("ui.copy_them_to"), rom_dir);
      if (vid_text_w(msg) <= 440)
         vid_text_center(164, msg, item);
      else
      {
         vid_text_center(160, tr("ui.copy_them_to_2"), item);
         vid_text_center(180, rom_dir, item);
      }
      vid_text_center(vid_text_w(msg) <= 440 ? 186 : 204,
                      tr("ui.tri_change_console"), dim);
   }
   browser_footer(0, 0);
}

extern volatile int g_running;               /* main_psp exit flag */

/* START in the browser opens the SAME settings screen the in-game menu
 * uses -- previously the only way in was through a running game, so a
 * fresh install could not be configured at all.  Runs the screen
 * directly rather than through ui_frame(): the menu state machine is
 * for the in-game overlay, and ui_open() there would offer Resume and
 * Save state against a core that has not started.
 *
 * Returns 1 if a boot-time setting changed and the caller must relaunch
 * (Media Engine mode is latched before the browser runs), else 0. */
static int browser_demo(int frame, unsigned *edges);
static int g_bframe;             /* browser loop iterations, script clock */

/* Where the browser stood when START opened Settings. */
static struct { const char *rom_dir; int cur, n, n_scan, idle; } g_bpage;

/* The backdrop of START settings (docs/UI-OVERLAY.md, "Settings from the
 * browser").  The same screen_settings() the game uses, but with no game
 * frame to sit on: the browser's own page showed through the scrim as
 * clutter.  Instead the highlighted game's art is baked ONCE, here, into
 * the ambient texture (32 KiB of VRAM, no heap), and ov_backdrop() draws it
 * every frame under the scrim -- the loading screen's "L2" look.
 *
 * The art is whatever the browser already holds or would hold anyway:
 *   - the hero, when it is this game's (the Marquee's idle decode);
 *   - Marquee: hero_get() decodes into the texture the Marquee owns (it
 *     would after IDLE_HERO frames regardless);
 *   - Shelf: the cover in the box-art cache the shelf is showing.  The
 *     Shelf never holds a hero, and allocating one here would be a new
 *     512 KiB allocation, so a game with hero/ art shows its cover's bake.
 *   - the Vita's Home: the row's own tile, from memory (ambient_from_tile).
 * Nothing found (no art, no ROM highlighted, an empty console, or
 * `loading_art = 0`): the console's palette ramp.  Returns 1 when art was
 * baked. */
static int browse_backdrop_take(void)
{
   unsigned t0 = sceKernelGetSystemTimeLow();
   int rom = -1, from = 0;   /* 1 hero held, 2 decoded, 3 cover, 4 the tile */
   FE_EVT_ONLY(t0);
   if (g_pcfg.loading_art && g_bpage.rom_dir && g_bpage.n > 0)
      rom = view_rom(g_bpage.cur);
   if (rom >= 0)
   {
      if (g_hero_idx == rom && g_hero_state > 0)
         from = 1;
#ifdef VITA
      else if (g_ui_home)
         from = ambient_from_tile(rom) ? 4 : 0;
#endif
      else if (g_ui_shell && hero_get(rom, 1))
         from = 2;
      if (from == 1 || from == 2)
         launch_art_take();
#ifdef VITA
      else if (g_ui_home)
         ;                       /* from the tile, or the console's colours */
#endif
      else if (!g_ui_shell)
      {
         art_slot a;
         const uint16_t *tex = art_get(g_bpage.rom_dir, rom, 1, &a);
         /* The slot texture is ART_TEX_W x ART_TEX_H; aw x ah is what the
          * cover filled, top-left. */
         if (tex && a.aw > 0 && a.ah > 0)
         {
            from = 3;
            vid_ambient_bake_cover(tex, ART_TEX_W, a.aw,
                                   a.ah < ART_TEX_H ? a.ah : ART_TEX_H);
         }
      }
   }
   fe_evt("browse_backdrop rom=%s from=%d art=%d us=%u",
          rom >= 0 ? g_roms[rom].name : "-", from, vid_ambient_source() == 1,
          (unsigned)sceKernelGetSystemTimeLow() - t0);
   return vid_ambient_source() == 1;
}

#ifdef VITA
/* Settings > Two players (SNES): the game the list had highlighted when START opened Settings.  Not through
 * a game of the running program: the list is all there is, and snes.bin plays the game. */
static int snes_game_highlighted(void)
{
   return g_bpage.rom_dir && g_bpage.n > 0;
}

static int snes_game_pick(char *path, size_t cap, char *title, size_t tcap)
{
   int rom;
   if (!snes_game_highlighted())
      return -1;
   rom = view_rom(g_bpage.cur);
   if (psp_rom_path_join(path, cap, g_bpage.rom_dir, g_roms[rom].name) != 0)
      return -1;
   rom_display_name(&g_roms[rom], title, tcap, 1);
   return 0;
}
#endif

/* Share game data: the PSP's screens on both consoles (the Vita's radio is
 * vita/share_vita.c, Wi-Fi rooms). */
#include "ui_share.inc"

#ifdef VITA
static void ui_cover_run(const char *rom_dir, int rom, int n_scan);
static void ui_cover_inbox_scan(int n_scan);
static int  ui_cover_row(int rom);
static void ui_bubble_run(const char *rom_dir, int rom);
static int  ui_bubble_row(const char *rom_dir, int rom);
#endif
static int browser_settings(void)
{
   int relaunch = 0;

   browse_backdrop_take();
   g_ov_browse = 1;

   /* Settings > Link mode edits the highlighted game (docs/GBA-LINK-UI.md):
    * its key, and its header code read once here, never per frame. */
   g_bset_have = 0;
   g_bset_key[0] = g_bset_code[0] = '\0';
   if (g_bpage.rom_dir && !g_lm_loaded)
      ui_linkmode_load(g_bpage.rom_dir);
   if (g_bpage.rom_dir && g_bpage.n > 0 && g_pcfg.console == FE_CONSOLE_GBA)
   {
      int rom = view_rom(g_bpage.cur);
      char path[PSP_FILE_PATH_CAP];
      SceUID fd;
#ifdef VITA
      snprintf(g_bset_key, sizeof(g_bset_key), "%s", rom_link_key(&g_roms[rom]));
#else
      snprintf(g_bset_key, sizeof(g_bset_key), "%s", g_roms[rom].name);
#endif
      if (psp_rom_path_join(path, sizeof(path), g_bpage.rom_dir,
                            g_roms[rom].name) == 0 &&
          (fd = sceIoOpen(path, PSP_O_RDONLY, 0)) >= 0)
      {
         if (sceIoLseek(fd, 0xAC, PSP_SEEK_SET) == 0xAC &&
             sceIoRead(fd, g_bset_code, 4) == 4)
            g_bset_code[4] = '\0';
         else
            g_bset_code[0] = '\0';
         sceIoClose(fd);
      }
      g_bset_have = 1;
   }

#ifdef VITA
   g_cover_req = 0;
   g_cover_row = g_bpage.rom_dir && g_bpage.n > 0
                 ? ui_cover_row(view_rom(g_bpage.cur)) : 0;
   g_bubble_req = 0;
   g_bubble_row = g_bpage.rom_dir && g_bpage.n > 0
                  ? ui_bubble_row(g_bpage.rom_dir, view_rom(g_bpage.cur)) : 0;
#endif
   screen_to(SCR_SETTINGS);
   g_prev_pad = 0xFFFFFFFFu;      /* swallow the opening START */
   /* Settings > Controls runs inside this loop too: it is a sub-page of
    * these settings, and it leaves back to them. */
   g_share_req = 0;
   while (g_running && !g_sh_quit &&
          (g_screen == SCR_SETTINGS || g_screen == SCR_CONTROLS ||
#ifdef VITA
           g_screen == SCR_BTNTEST ||
#endif
           g_screen == SCR_SCAN))
   {
      SceCtrlData pd;
      unsigned edges, pad;
#ifndef VITA
      int join = 0;
#endif
      sceCtrlPeekBufferPositive(&pd, 1);
      pad = ui_demo_running() ? demo_pad() : pd.Buttons;
#ifdef VITA
      /* Button mapping takes the rear panel's corners and Custom left stick
       * here as it does in a game (no game's own choice out here). */
      if (g_screen == SCR_CONTROLS && g_cap.on && !ui_demo_running() &&
          (g_pcfg.rear_touch || g_pcfg.stick == CTL_STICK_CUSTOM))
      {
         static unsigned stick_cap_state;
         ui_btn_state bs;
         ui_host_btn_read(&bs);
         if (g_pcfg.rear_touch)
            pad |= bs.rear & CTL_REAR_ALL;
         if (g_pcfg.stick == CTL_STICK_CUSTOM)
            pad |= ctl_stick_bits(CTL_STICK_CUSTOM, bs.lx, bs.ly,
                                  &stick_cap_state);
      }
      edges = vita_frame_begin(&pad);
#else
      edges = pad_edges(pad);
#endif
      /* The harness script keeps counting in here, so a shoot can walk the
       * Settings screen (no-op without a script). */
      browser_demo(++g_bframe, &edges);
      vid_overlay_begin(1);
      if (g_screen == SCR_CONTROLS)
         screen_controls(edges, pad);
#ifdef VITA
      else if (g_screen == SCR_BTNTEST)
         screen_btntest(edges);
#endif
#ifndef VITA
      else if (g_screen == SCR_SCAN)
      {
         /* The room list, exactly as the in-game Wireless menu runs it.  A
          * join comes back as an action; backing out lands on Settings. */
         if (screen_scan(edges) == UI_ACT_NET_JOIN)
            join = 1;
         else if (g_screen != SCR_SCAN)
         {
            screen_to(SCR_SETTINGS);
            g_cursor = SET_JOIN;
         }
      }
#endif
      else if (screen_settings(edges) == UI_ACT_RELAUNCH)
      {
         relaunch = 1;
         g_screen = SCR_MENU;   /* screen_settings already consumed O */
      }
      vid_overlay_end();
#ifdef VITA
      osd_draw();
#endif
      demo_dump_flush();
      sceDisplayWaitVblankStart();
      vid_swap();
#ifdef VITA
      /* Share game data (ui_share.inc, vita/share_vita.c): host on this
       * console's Room, or join the share on it; either way back here. */
      if (g_cover_req)
      {
         int rom = view_rom(g_bpage.cur);
         g_cover_req = 0;
         ui_cover_run(g_bpage.rom_dir, rom, g_bpage.n_scan);
         g_cover_row = ui_cover_row(rom);
         screen_to(SCR_SETTINGS);
         g_cursor = SET_COVERPIC;
         g_prev_pad = 0xFFFFFFFFu;  /* the O that left the page is spent */
      }
      if (g_bubble_req)
      {
         int rom = view_rom(g_bpage.cur);
         g_bubble_req = 0;
         ui_bubble_run(g_bpage.rom_dir, rom);
         g_bubble_row = ui_bubble_row(g_bpage.rom_dir, rom);
         screen_to(SCR_SETTINGS);
         g_cursor = SET_BUBBLE;
         g_prev_pad = 0xFFFFFFFFu;  /* the O that left the page is spent */
      }
      if (g_share_req == 3)
      {
         /* Join online: the code pad, the room card, the library.  A file
          * chosen there ends this page and the game list opens it. */
         g_share_req = 0;
         if (online_join_modal())
         {
            g_screen = SCR_MENU;
            break;
         }
         screen_to(SCR_SETTINGS);
         g_cursor = SET_ONLINE_JOIN;
         g_prev_pad = 0xFFFFFFFFu;  /* the O that left the page is spent */
      }
      if (g_share_req == 4)
      {
         /* SNES Two players: host or join.  A choice that starts a game ends this page and the list opens the
          * game (g_oc.launch), as Join online does; the main loop forms the link (main_vita.c, snes_link_page). */
         char path[APP_PATH_CAP], title[48];
         g_share_req = 0;
         if (snes_game_pick(path, sizeof(path), title, sizeof(title)) == 0 &&
             snes_two_modal(path, title))
         {
            g_screen = SCR_MENU;
            break;
         }
         screen_to(SCR_SETTINGS);
         g_cursor = SET_SNES_TWO;
         g_prev_pad = 0xFFFFFFFFu;  /* the O that left the page is spent */
      }
      if (g_share_req == 1 || g_share_req == 2)
      {
         int req = g_share_req;
         g_share_req = 0;
         if (req == 1)
            share_host_run(g_bpage.rom_dir);
         else
         {
            char group[9];
            int nn = room_number(g_pcfg.group);
            room_make(ROOM_SHARE, nn < 0 ? 7 : nn, NULL, group,
                      sizeof(group));
            share_join_run(g_bpage.rom_dir, group);
         }
         screen_to(SCR_SETTINGS);
         g_cursor = req == 1 ? SET_SHARE : SET_JOIN;
         g_prev_pad = 0xFFFFFFFFu;  /* the O that left the share is spent */
      }
#else
      if (g_share_req == 1)
      {
         g_share_req = 0;
         share_host_run(g_bpage.rom_dir);
         screen_to(SCR_SETTINGS);
         g_cursor = SET_SHARE;
      }
      else if (g_share_req == 2)
      {
         g_share_req = 0;
         g_scan_count = -1;
         g_scan_room = -1;
         screen_to(SCR_SCAN);
      }
      if (join)
      {
         /* The room joined is a data share (the list lets nothing else be
          * joined from here): its menu opens by itself, and leaving it
          * lands back in the game list. */
         int num;
         if (room_parse(g_join_group, &num, NULL) == ROOM_SHARE)
            share_join_run(g_bpage.rom_dir, g_join_group);
         g_screen = SCR_MENU;
      }
#endif
   }
   /* Leave the ambient texture as the browser had it: nothing baked (the
    * browser runs before any launch).  A pick bakes its own at that time,
    * and a game with no art must not inherit this one's. */
   g_ov_browse = 0;
   vid_ambient_drop();
   if (g_settings_dirty)
   {
      pcfg_save();
      g_settings_dirty = 0;
   }
   /* Menu style needs no restart from here -- the browser is still the
    * thing drawing, so re-latching applies it on the next frame. */
   g_ui_shell = g_pcfg.ui_shell;
#ifdef VITA
   if (g_ui_home != g_pcfg.ui_home)
      home_reset();
   g_ui_home = g_pcfg.ui_home;
#endif
   g_prev_pad = 0xFFFFFFFFu;
   return relaunch;
}

#ifdef GPSP_CHEATS
/* RIGHT in the browser: the highlighted game's cheats, before it is launched
 * (docs/CHEATS.md).  The same page the in-game menu opens, over the same
 * backdrop START settings uses.  The list is loaded DETACHED: nothing reaches
 * the core here -- the choices are saved to the game's .on file, and the
 * launch reads that. */
static void browser_cheats(int rom)
{
   char title[100];
   int leave = 0;

   browse_backdrop_take();
   g_ov_browse = 1;
   ui_cheats_load(g_roms[rom].name, g_pcfg.console, 0);
   cht_page_reset();
   snprintf(title, sizeof(title), "%.99s", g_cht_stem);
   fe_evt("ui_screen name=cheats from=browser");
   g_prev_pad = 0xFFFFFFFFu;      /* swallow the opening RIGHT */
   while (g_running && !leave)
   {
      SceCtrlData pd;
      unsigned edges;
      sceCtrlPeekBufferPositive(&pd, 1);
      edges = pad_edges(pd.Buttons);
      browser_demo(++g_bframe, &edges);   /* the harness script keeps counting */
      vid_overlay_begin(1);
      leave = screen_cheats(edges, title);
      vid_overlay_end();
      demo_dump_flush();
      sceDisplayWaitVblankStart();
      vid_swap();
   }
   g_ov_browse = 0;
   vid_ambient_drop();
   ui_cheats_unload();
   g_prev_pad = 0xFFFFFFFFu;
}
#endif

/* ---- harness browser demo -------------------------------------------------
 * .gpsp-harness.ini ui_browser_demo=1 (with browser=1): a fixed script of
 * presses and GE dumps that walks the browser through every state the 3.0
 * UI has -- a tag, the favourites view, empty favourites, the console
 * switch mid-flare and at its caption, and a console with no ROMs -- so
 * tools/e2e can photograph them under PPSSPP.  Frames count browser loop
 * iterations; a dump at frame N shows the frame drawn at N-1.  The last
 * step exits the browser.  Reachable only through the harness ini, which a
 * release build points at a name that cannot exist (ADR-0067). */
static int g_ui_bdemo;
void ui_browser_demo_shots(void) { g_ui_bdemo = 1; }

typedef struct {
   unsigned short at;
   unsigned       btn;        /* edge to inject, or 0                     */
   const char    *dump;       /* log/<dump>.bmp to write, or NULL         */
} bdemo_step;

static const bdemo_step BDEMO[] = {
   /* The save-state shelf of the first game, when it has states (a no-op
    * otherwise): open, let the slide and the five thumbnails land, shoot,
    * close. */
   { 100, PSP_CTRL_LEFT,     NULL },
   { 135, 0,                 "ge_gallery_states" },
   { 140, PSP_CTRL_CIRCLE,   NULL },
   { 150, 0,                 "ge_gallery" },
   { 160, PSP_CTRL_SQUARE,   NULL },
   { 166, 0,                 "ge_gallery_star" },
   { 200, PSP_CTRL_SELECT,   NULL },
   { 240, 0,                 "ge_gallery_favs" },
   { 260, PSP_CTRL_SELECT,   NULL },
   { 300, PSP_CTRL_TRIANGLE, NULL },
   { 311, 0,                 "ge_gallery_flare" },
   { 322, 0,                 "ge_gallery_caption" },
   { 440, 0,                 "ge_gallery_gb" },
   { 460, PSP_CTRL_SELECT,   NULL },
   { 490, 0,                 "ge_gallery_favs_empty" },
   { 510, PSP_CTRL_SELECT,   NULL },
   { 540, PSP_CTRL_TRIANGLE, NULL },
   { 660, 0,                 "ge_gallery_empty" },
   { 680, PSP_CTRL_TRIANGLE, NULL },
   { 800, 0,                 NULL },          /* end: leave the browser */
};

static void browser_dump(const char *name)
{
   extern char g_dir_base[];
   char gp[176];
   snprintf(gp, sizeof(gp), "%s/log", g_dir_base);
   sceIoMkdir(gp, 0777);
   snprintf(gp, sizeof(gp), "%s/log/%s" UI_DUMP_EXT, g_dir_base, name);
   if (vid_dump_ge(gp) == 0)
      fe_evt("ge_dump file=%s" UI_DUMP_EXT " ui=1", name);
}

/* ---- "Quit to game list": the hold and the crossfade ---------------------
 * (docs/INPROC-RETURN.md)  The player picks Quit to game list; the menu goes
 * and the picture it sat on stays, scrimmed exactly as the menu had it, with
 * one chip in the middle -- the loading screen's ring and "Returning to game
 * list...".  The game unloads under it (main_psp.c ticks the ring between
 * the teardown's steps, the ROM scan ticks it per game found), and the
 * browser's first UI_RETURN_FADE_FRAMES frames draw the same picture over
 * themselves at a falling alpha: a crossfade, with no black frame anywhere.
 *
 * When the unload is refused and the EBOOT relaunches instead, the hold is
 * what stays on screen until the firmware blanks it; the new process is
 * told (argv) and its browser fades in from black (ui_return_fade_in).
 *
 * No heap, no VRAM: the picture is the wake snapshot in the netdrv arena,
 * which outlives the game. */
#define RET_TICK_US  50000u
#define RET_CHIP_H   24
static int      g_ret_on;      /* 1 hold/crossfade, 2 fade in from black */
static int      g_ret_k;       /* crossfade frames drawn                  */
static unsigned g_ret_last;    /* last hold frame presented               */
static int      g_ret_dump;    /* harness `ret_dumps`: GE-dump the frames */
static int      g_ret_dump_k;  /* crossfade frame to dump after this draw */
static unsigned g_ret_n;       /* returns so far (dump names)             */
static unsigned g_ret_t0;      /* when the hold went up (EVT ms=)         */

/* The chip, centred: ring, then the line, on a plate in the accent colour
 * (the Controls page's bound chip, a row taller). */
static void ret_chip(int a, unsigned now)
{
   static const signed char ring[8][2] = {
      {0,-7}, {5,-5}, {7,0}, {5,5}, {0,7}, {-5,5}, {-7,0}, {-5,-5}
   };
   const char *msg = tr("ui.returning_to_game_list");
   int tw = vid_text_w(msg), w = 12 + 16 + 10 + tw + 14, i;
   int x = (VID_SCR_W - w) / 2, y = (VID_SCR_H - RET_CHIP_H) / 2;
   int cx = x + 12 + 8, cy = y + RET_CHIP_H / 2;
   vid_rect(x, y, w, RET_CHIP_H, C_BG_BOT, (200 * a) / 255);
   vid_rect(x, y, w, RET_CHIP_H, C_ACCENT, ((g_pcfg.theme == 1 ? 28 : 40) * a) / 255);
   vid_rect(x, y + RET_CHIP_H - 2, w, 2, skin_of(g_pcfg.console)->accent, a);
   for (i = 0; i < 8; i++)
      vid_rect(cx + ring[i][0] - 1, cy + ring[i][1] - 1, 3, 3, C_TITLE,
               ((50 + 25 * ((i + 8 - (now / 100000) % 8) % 8)) * a) / 255);
   vid_text_a(x + 12 + 16 + 10, vid_text_y_in(y, RET_CHIP_H), msg, C_SEL, a);
}

/* The hold picture at alpha `a` (255: exactly the menu's backdrop at its
 * resting scrim, minus the menu). */
static void ret_layer(int a, unsigned now)
{
   ov_theme();
   if (g_ret_on == 2)
   {
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H, 0x0000, a);
      return;
   }
   if (g_ov_frame)
      vid_image_screen(g_ov_frame, 256, 256, g_ov_fw, g_ov_fh, a);
   vid_rect(0, 0, VID_SCR_W, VID_SCR_H, C_BG_BOT,
            ((g_ov_frame ? OV_SCRIM : 255) * a) / 255);
   vid_gradient_a(0, OV_RAMP_Y, VID_SCR_W, VID_SCR_H - OV_RAMP_Y, C_BG_BOT,
                  0, (165 * a) / 255);
   ret_chip(a, now);
}

static void ret_present(void)
{
   unsigned now = sceKernelGetSystemTimeLow();
   vid_overlay_begin(1);
   if (!g_ov_frame)
      vid_rect(0, 0, VID_SCR_W, VID_SCR_H, C_BG_BOT, 255);
   ret_layer(255, now);
   vid_overlay_end();
   if (g_ret_dump && !g_ret_last)
   {
      char nm[32];
      snprintf(nm, sizeof(nm), "ge_ret%u_hold", g_ret_n);
      browser_dump(nm);
   }
   sceDisplayWaitVblankStart();
   vid_swap();
   g_ret_last = now ? now : 1;
}

void ui_return_dumps(int on)
{
   g_ret_dump = on;
}

void ui_return_hold(void)
{
   g_ret_on = 1;
   g_ret_k = 0;
   g_ret_last = 0;
   g_ret_n++;
   g_ret_t0 = sceKernelGetSystemTimeLow();

   ret_present();
}

void ui_return_tick(void)
{
   if (g_ret_on == 1 &&
       sceKernelGetSystemTimeLow() - g_ret_last >= RET_TICK_US)
      ret_present();
}

static void ret_scan_tick(void)
{
   ui_return_tick();
}

void ui_return_fade_in(void)
{
   g_ret_on = 2;
   g_ret_k = 0;
}

/* The browser's frame is drawn; lay the hold over it at this frame's alpha.
 * Returns 1 while a fade is running (the caller swallows input: nothing acts
 * on a list the player cannot fully see yet). */
static int ret_fade_layer(void)
{
   int a;
   if (!g_ret_on)
      return 0;
   g_ret_k++;
   a = 255 * (UI_RETURN_FADE_FRAMES - g_ret_k) / UI_RETURN_FADE_FRAMES;
   g_ret_dump_k = g_ret_k;
   if (a <= 0)
   {
      fe_evt("ui_return fade_done mode=%d ms=%u", g_ret_on,
             (sceKernelGetSystemTimeLow() - g_ret_t0) / 1000u);
      g_ret_on = 0;
      return 0;
   }
   ret_layer(a, sceKernelGetSystemTimeLow());
   return 1;
}

/* Harness `ret_dumps = 1`: after the frame is drawn, before the swap. */
static void ret_dump_frame(void)
{
   char nm[32];
   int k = g_ret_dump_k;
   g_ret_dump_k = 0;
   if (!g_ret_dump || !k ||
       (k != 1 && k != 4 && k != 8 && k != 12 && k != 15 &&
        k != UI_RETURN_FADE_FRAMES))
      return;
   snprintf(nm, sizeof(nm), "ge_ret%u_fade%02d", g_ret_n, k);
   browser_dump(nm);
}

/* ---- harness browser script (ui_browser_script = file) ------------------
 * The fixed BDEMO table photographs the states; a README shoot also needs
 * per-frame sequences (the flare, the star pop, the shelf slide) and layouts
 * the table does not visit.  A text file, one step per line, frames counted
 * as above:
 *     <frame> press <UP|DOWN|LEFT|RIGHT|CROSS|CIRCLE|TRIANGLE|SQUARE|
 *                    SELECT|START|L|R>
 *     <frame> dump <name>              -> log/<name>.bmp
 *     <frame> seq <last_frame> <name>  -> log/<name>_<frame>.bmp, every frame
 *     <frame> exit
 * Harness only (reached through the ini a release build cannot read). */
#define BSCRIPT_MAX 192
typedef struct { unsigned short at, until; unsigned btn; char name[24]; unsigned char verb; } bscript_step;
enum { BS_PRESS = 1, BS_DUMP, BS_SEQ, BS_EXIT };
static bscript_step g_bscript[BSCRIPT_MAX];
static int g_bscript_n;

static unsigned bscript_button(const char *s)
{
   static const struct { const char *n; unsigned b; } tab[] = {
      { "UP", PSP_CTRL_UP }, { "DOWN", PSP_CTRL_DOWN }, { "LEFT", PSP_CTRL_LEFT },
      { "RIGHT", PSP_CTRL_RIGHT }, { "CROSS", PSP_CTRL_CROSS },
      { "CIRCLE", PSP_CTRL_CIRCLE }, { "TRIANGLE", PSP_CTRL_TRIANGLE },
      { "SQUARE", PSP_CTRL_SQUARE }, { "SELECT", PSP_CTRL_SELECT },
      { "START", PSP_CTRL_START }, { "L", PSP_CTRL_LTRIGGER },
      { "R", PSP_CTRL_RTRIGGER },
   };
   unsigned k;
   for (k = 0; k < sizeof(tab) / sizeof(tab[0]); k++)
      if (strcmp(tab[k].n, s) == 0)
         return tab[k].b;
   return 0;
}

void ui_browser_script_load(const char *rel)
{
   extern char g_dir_base[];
   char path[176], line[96];
   FILE *fp;
   snprintf(path, sizeof(path), "%s/%s", g_dir_base, rel);
   fp = fopen(path, "r");
   if (!fp)
   {
      fe_evt("ui_browser_script file=%s MISSING", rel);
      return;
   }
   while (g_bscript_n < BSCRIPT_MAX && fgets(line, sizeof(line), fp))
   {
      bscript_step *s = &g_bscript[g_bscript_n];
      char verb[16], arg[24], arg2[24];
      unsigned at;
      int n = sscanf(line, "%u %15s %23s %23s", &at, verb, arg, arg2);
      if (n < 2 || line[0] == '#')
         continue;
      memset(s, 0, sizeof(*s));
      s->at = (unsigned short)at;
      if (!strcmp(verb, "press") && n >= 3)
      {
         s->verb = BS_PRESS;
         s->btn = bscript_button(arg);
      }
      else if (!strcmp(verb, "dump") && n >= 3)
      {
         s->verb = BS_DUMP;
         snprintf(s->name, sizeof(s->name), "%s", arg);
      }
      else if (!strcmp(verb, "seq") && n >= 4)
      {
         s->verb = BS_SEQ;
         s->until = (unsigned short)strtoul(arg, NULL, 10);
         snprintf(s->name, sizeof(s->name), "%s", arg2);
      }
      else if (!strcmp(verb, "exit"))
         s->verb = BS_EXIT;
      else
         continue;
      g_bscript_n++;
   }
   fclose(fp);
   g_ui_bdemo = 1;
   fe_evt("ui_browser_script file=%s steps=%d", rel, g_bscript_n);
}

/* Returns 1 when the script wants the browser to exit. */
static int browser_demo(int frame, unsigned *edges)
{
   unsigned k;
   if (!g_ui_bdemo)
      return 0;
   if (g_bscript_n)
   {
      int i;
      for (i = 0; i < g_bscript_n; i++)
      {
         bscript_step *s = &g_bscript[i];
         if (s->verb == BS_SEQ)
         {
            if (frame >= s->at && frame <= s->until)
            {
               char nm[40];
               snprintf(nm, sizeof(nm), "%s_%04d", s->name, frame);
               browser_dump(nm);
            }
            continue;
         }
         if (s->at != frame)
            continue;
         if (s->verb == BS_PRESS)
            *edges |= s->btn;
         else if (s->verb == BS_DUMP)
            browser_dump(s->name);
         else if (s->verb == BS_EXIT)
            return 1;
      }
      return 0;
   }
   for (k = 0; k < sizeof(BDEMO) / sizeof(BDEMO[0]); k++)
      if (BDEMO[k].at == frame)
      {
         if (BDEMO[k].dump)
            browser_dump(BDEMO[k].dump);
         else if (!BDEMO[k].btn)
            return 1;
         *edges |= BDEMO[k].btn;
      }
   return 0;
}

/* ---- the favourites list swap ---------------------------------------------
 * SELECT, and an untag inside the favourites view, replace the list with a
 * different one.  Ten frames: the rows sink 10 px and fade, the list is
 * swapped at frame 5, the new rows rise into place. */
#define SWAP_FRAMES 10
static struct { int active, f, rebuild; } g_swap;

static void swap_begin(int rebuild)
{
   g_swap.active = 1;
   g_swap.f = 0;
   g_swap.rebuild = rebuild;
}

/* Advance; returns 1 on the frame the list must change. */
static int swap_step(void)
{
   int e;
   if (!g_swap.active)
      return 0;
   g_swap.f++;
   if (g_swap.f < SWAP_FRAMES / 2)
   {
      e = (g_swap.f * 256) / (SWAP_FRAMES / 2);
      g_fx_fade = e;
      g_fx_dy = (10 * ease_in(e)) >> 8;
   }
   else
   {
      e = ease_out(((g_swap.f - SWAP_FRAMES / 2) * 256) / (SWAP_FRAMES / 2));
      g_fx_fade = 256 - e;
      g_fx_dy = (10 * (256 - e)) >> 8;
   }
   if (g_swap.f >= SWAP_FRAMES)
   {
      g_swap.active = 0;
      fx_reset();
   }
   return g_swap.f == SWAP_FRAMES / 2;
}

/* The console switch's rescan: the old TRIANGLE handler, run at the peak of
 * the flare.  Re-scan using the strict extension for the newly selected
 * console; start at the saved game when compatible.  The state shelf is
 * keyed by list index, so it is closed and its cache dropped before the
 * list changes under it. */
/* 1.3.1: a TRIANGLE press only changes what is on screen.  Writing the
 * console to config.ini and looking in covers/ wait until the list has
 * rested (browser_switch_settle), so pressing it quickly through the consoles
 * never waits on the memory card. */
static int g_sw_cfg_due, g_sw_inbox_due;
#ifdef VITA
static void ui_cover_inbox_match(int n_scan, int reload); /* ui_vita_cover.h */
#endif

static void browser_switch_settle(int n_scan, int idle, int now)
{
   if (g_sw_cfg_due && (now || idle >= 180))
   {
#ifdef VITA
      unsigned long long t = md_begin();
#endif
      g_sw_cfg_due = 0;
      if (pcfg_remember_console(g_pcfg.console) != 0)
         fe_log("Could not remember console: %d", g_pcfg.console);
#ifdef VITA
      fe_evt("ui_browser_settle what=config us=%llu", md_begin() - t);
#endif
   }
#ifdef VITA
   if (g_sw_inbox_due && !now && idle >= 20)
   {
      unsigned long long t = md_begin();
      g_sw_inbox_due = 0;
      ui_cover_inbox_match(n_scan, 0);
      fe_evt("ui_browser_settle what=covers us=%llu", md_begin() - t);
   }
#else
   (void)n_scan;
#endif
}

static void browser_switch_apply(const char *rom_dir, int *n_scan, int *n,
                                 int *cur, int *idle)
{
   int i;
#ifdef VITA
   unsigned long long t0 = md_begin(), t1, t2;
#endif
   if (g_sw.to < FE_CONSOLE_GBA || g_sw.to >= FE_CONSOLE_COUNT)
      return;
   g_pcfg.console = g_sw.to;
   pcfg_display_select(g_sw.to);
   g_sw_cfg_due = 1;
#ifdef VITA
   *n_scan = rom_scan_boot(rom_dir, (fe_console_t)g_pcfg.console);
#else
   *n_scan = rom_scan_cached(rom_dir, (fe_console_t)g_pcfg.console);
#endif
   if (*n_scan < 0)
      *n_scan = 0;
#ifdef VITA
   t1 = md_begin();
#endif
   favs_mark(*n_scan);
#ifdef VITA
   g_sw_inbox_due = 1;
   t2 = md_begin();
#endif
   *n = view_count(*n_scan);
   *cur = 0;
   for (i = 0; i < *n; i++)
      if (g_pcfg.last_rom[0] &&
          strcmp(g_roms[view_rom(i)].name, g_pcfg.last_rom) == 0)
         *cur = i;
   art_free_all();
   browser_state_cache_free();
   g_scroll_cur = -1;
   g_art_fade_idx = -1;
   g_marq_idx = -1;
   *idle = 0;
   g_sw.swapped = 1;
#ifdef VITA
   fe_evt("ui_browser_console console=%d roms=%d found=%d scan_us=%llu "
          "favs_us=%llu rest_us=%llu", g_pcfg.console, *n_scan, g_rom_found,
          t1 - t0, t2 - t1, md_begin() - t2);
#else
   fe_evt("ui_browser_console console=%d roms=%d found=%d",
          g_pcfg.console, *n_scan, g_rom_found);
#endif
}

#ifdef VITA
#include "ui_vita_lists.h"
#include "ui_vita_browser.h"
#include "ui_vita_home.h"
#include "ui_vita_cover.h"
#include "ui_vita_bubble.h"

/* Detect external art changes (artfetch downloads/resyncs, custom cover picks,
 * inbox matches, or a changed data root) and invalidate the 4-dir cache. */
static void art_dir_cache_sync(void)
{
   static char     last_root[128];
   static int      last_have = -1, last_seen = -1, last_any = 0, have_inv_set = 0;
   static unsigned last_epoch_sum = 0, last_have_inv_us = 0;
   int seen = 0, total = 0, have = 0;
   unsigned epoch_sum = 0;
   int i, dirty = 0;

   if (strcmp(last_root, g_dir_base) != 0)
   {
      snprintf(last_root, sizeof(last_root), "%s", g_dir_base);
      dirty = 1;
   }
   (void)artfetch_progress(&seen, &total, &have);
   if (seen < last_seen)
   {
      last_have = have;
      dirty = 1;
   }
   else if (have != last_have)
   {
      /* Throttle background download invalidations to avoid repeated UI-thread
       * directory rescans in Shelf/Marquee while artfetch is active; focused
       * ROM arrivals still invalidate immediately via g_hm_art_epoch / g_hm_art_any. */
      unsigned now = pspcompat_time_us();
      if (last_have < 0 || !have_inv_set ||
          (unsigned)(now - last_have_inv_us) >= 5000000u)
      {
         last_have = have;
         last_have_inv_us = now;
         have_inv_set = 1;
         dirty = 1;
      }
   }
   last_seen = seen;
   if (g_hm_art_any && !last_any)
      dirty = 1;
   last_any = g_hm_art_any;
   for (i = 0; i < BROWSER_MAX; i++)
      epoch_sum += g_hm_art_epoch[i];
   if (epoch_sum != last_epoch_sum)
   {
      last_epoch_sum = epoch_sum;
      dirty = 1;
   }
   if (g_cv.tex && g_cv.changed)
      dirty = 1;
   if (dirty)
      art_dir_cache_invalidate();
}

/* The browser below, with the toasts moved off its header for as long as
 * it runs (it has half a dozen ways out). */
static int ui_browser_run(const char *rom_dir, char *out, size_t out_sz,
                          int *out_state_slot, fe_console_t *console_out);
int ui_browser(const char *rom_dir, char *out, size_t out_sz,
               int *out_state_slot, fe_console_t *console_out)
{
   int rc;
   osd_toast_place(OSD_TOAST_LIST);
   pspcompat_io_mark_owner();
   md_start();
   rc = ui_browser_run(rom_dir, out, out_sz, out_state_slot, console_out);
   md_stop();
   osd_toast_place(OSD_TOAST_GAME);
   return rc;
}
#define ui_browser ui_browser_run
#endif

int ui_browser(const char *rom_dir, char *out, size_t out_sz,
               int *out_state_slot, fe_console_t *console_out)
{
#ifdef VITA
   int n_scan = rom_scan_boot(rom_dir, (fe_console_t)g_pcfg.console);
#else
   int n_scan = rom_scan_cached(rom_dir, (fe_console_t)g_pcfg.console);
#endif
   int n, cur = 0, i, idle = 0;
#ifdef VITA
   unsigned find_ignore_pad = 0;
   g_find[0] = '\0';
   g_find_n = 0;
#endif

   if (out_state_slot)
      *out_state_slot = 0;
   if (console_out)
      *console_out = (fe_console_t)g_pcfg.console;

   if (n_scan < 0)
   {
      g_ret_on = 0;
      for (i = 0; i < 180 && g_running; i++)
      {
         vid_overlay_begin(1);
         page(UI_APP_NAME, NULL);
         vid_text_center(110, tr("ui.rom_path_is_too_long"), C_WARN);
         vid_text_center(140, tr("ui.shorten_the_folder_or_filename"), C_ITEM);
         vid_overlay_end();
         sceDisplayWaitVblankStart();
         vid_swap();
      }
      return -1;
   }

   /* n == 0 is NOT an exit here: another console's ROMs may be one
    * TRIANGLE away, so the empty notice is drawn inside the browser loop. */
   fe_evt("ui_browser console=%d roms=%d found=%d pool=%u",
          g_pcfg.console, n_scan, g_rom_found, g_rom_pool_used);

   /* A LIST THAT IS TOO LONG SAYS SO.  The 2.0 bug was not really the size
    * of the cap, it was that hitting it looked identical to the games not
    * being on the stick -- so whatever the ceiling is, crossing it has to be
    * visible.  Shown for ~2.5 s, then the browser opens as normal. */
   if (g_rom_found > n_scan || g_rom_scan_path_errors)
   {
      char msg[80];
      char        cap_msg[48];
      const char *detail;
      g_ret_on = 0;   /* a full-screen notice: nothing to fade from */
      snprintf(cap_msg, sizeof(cap_msg), tr("ui.this_build_lists_at_a_time"),
               BROWSER_MAX);
      detail = g_rom_scan_path_errors
         ? tr("ui.some_paths_were_too_long_and")
         : (n_scan == BROWSER_MAX ? cap_msg
                                  : tr("ui.the_name_storage_limit_was_reached"));
      if (g_rom_found > n_scan)
         snprintf(msg, sizeof(msg), tr("ui.showing_of_games"), n_scan,
                  g_rom_found);
      else
         snprintf(msg, sizeof(msg), tr("ui.some_rom_folders_were_skipped"));
      for (i = 0; i < 150 && g_running; i++)
      {
         vid_overlay_begin(1);
         page(UI_APP_NAME, NULL);
         vid_text_center(104, msg, C_WARN);
         vid_text_center(134, detail, C_ITEM);
         if (g_rom_scan_path_errors)
            vid_text_center(156, tr("ui.shorten_folders_or_filenames_to_browse"), C_ITEM);
         else
         {
#ifdef VITA
            vid_text_center(156, tr("ui.the_others_are_still_on_the"),
                            C_ITEM);
            vid_text_center(178, tr("ui.is_lost_fewer_per_console_shows"),
                            C_ITEM);
#else
            vid_text_center(156, "Please open an issue on GitHub -- I want", C_ITEM);
            vid_text_center(178, "to know how big real libraries get.", C_ITEM);
#endif
         }
         vid_overlay_end();
         sceDisplayWaitVblankStart();
         vid_swap();
      }
   }

   /* Favourites: read once here, stamped onto the scan; the view opens on
    * the full list. */
   g_browser_favs = 0;
#ifdef VITA
   g_browser_recent = 0;
   g_swap_to = -1;
   g_view_kind = VK_ALL;
   g_view_which = 0;
   g_sel_stepped = g_sel_lists = 0;
#endif
   favs_load(rom_dir);
#ifdef VITA
   lib_load(rom_dir);               /* collections.txt; the playlists, once */
#endif
   favs_mark(n_scan);
#ifdef VITA
   ui_cover_inbox_scan(n_scan);       /* covers/: pictures named like games */
#endif
   n = n_scan;

   /* preselect last played */
   for (i = 0; i < n; i++)
      if (g_pcfg.last_rom[0] && strcmp(g_roms[i].name, g_pcfg.last_rom) == 0)
         cur = i;

   memset(g_art, 0, sizeof(g_art));
   for (i = 0; i < ART_SLOTS; i++)
      g_art[i].rom_idx = -1;
   g_ui_shell = g_pcfg.ui_shell;
#ifdef VITA
   g_ui_home = g_pcfg.ui_home;
   home_reset();
   g_pick_on = 0;
   g_pick_a = 0.0f;
   g_con_pick = -1;
#endif
   g_scroll_cur = -1;                 /* no slide on the first frame */
   g_art_fade_idx = -1;
   g_sw.active = 0;
   g_swap.active = 0;
   g_pop.active = 0;
   fx_reset();

   g_prev_pad = 0xFFFFFFFFu;
#ifdef VITA
   tch_reset();
   tch_scroll_stop(&g_br_ts);
   g_empty_for = -1;
#endif
   while (g_running)
   {
      SceCtrlData pd;
      unsigned edges;
      int rom;                        /* g_roms index of the cursor row */
#ifdef VITA
      int find_owns_input;
      const char *find_text;
      unsigned long long pre_draw_t;
#endif

      sceCtrlPeekBufferPositive(&pd, 1);
#ifdef VITA
      md_frame_begin(n > 0 ? view_rom(cur) : -1, g_pcfg.console,
                     pd.Buttons != 0);
      pre_draw_t = md_begin();
      if (md_sample_due())
      {
         clip_preview_diag sample;
         clip_preview_get_diag(&sample);
         menu_load_diag local;
         menu_files_diag files;
         pc_io_diag io;
         vb_ownership_diag gpu;
         menu_load_get_diag(&local);
         menu_files_get_diag(&files);
         pspcompat_io_get_diag(&io);
         vb_ownership_get(&gpu);
         fe_evt("menu_platform heap_free=%u vcount=%u swap_state=%d",
                (unsigned)plat_heap_free(), plat_vcount(), vb_present_state());
         fe_evt("menu_preview wanted=%u worker_token=%u phase=%u age_us=%llu "
                "open_us=%u read_us=%u decode_us=%u published=%u stale=%u "
                "bad=%u ready=%u pinned=%u coherent=%d", sample.wanted, sample.token,
                sample.phase, (unsigned long long)sample.age_us, sample.open_us,
                sample.read_us, sample.decode_us, sample.published, sample.stale,
                sample.bad, sample.ready, sample.pinned, sample.coherent);
         fe_evt("menu_local started=%u paused=%u phase=%u kind=%u ready=%u "
                "pinned=%u submitted=%u published=%u stale=%u errors=%u "
                "dropped=%u job_max_us=%u wait_max_us=%u", local.started,
                local.paused, local.phase, local.kind, local.ready, local.pinned,
                local.submitted, local.published, local.stale, local.errors,
                local.dropped, local.job_us, local.wait_us);
         fe_evt("menu_local_fs thread=%u calls=%u stat=%u fstat=%u open=%u read=%u "
                "seek=%u close=%u bytes=%u stat_us=%u read_us=%u meta_us=%u "
                "decode_us=%u resample_us=%u max_io_us=%u peak_bytes=%u live_bytes=%u",
                files.thread_tag, files.calls, files.stat_calls, files.fstat_calls,
                files.open_calls, files.read_calls, files.seek_calls, files.close_calls,
                files.bytes, files.stat_us, files.read_us, files.meta_us, files.decode_us,
                files.resample_us, files.max_io_us, files.peak_bytes, files.live_bytes);
         fe_evt("menu_compat_fs marked=%u owner_calls=%u owner_errors=%u "
                "owner_us=%u owner_max_us=%u owner_stat=%u owner_open=%u "
                "owner_read=%u other_calls=%u other_errors=%u other_us=%u "
                "other_max_us=%u", io.owner_marked, io.owner.calls,
                io.owner.errors, io.owner.total_us, io.owner.max_us,
                io.owner.op_calls[PC_IO_GETSTAT], io.owner.op_calls[PC_IO_OPEN],
                io.owner.op_calls[PC_IO_READ], io.other.calls, io.other.errors,
                io.other.total_us, io.other.max_us);
         fe_evt("menu_gpu started=%u skipped=%u submitted=%u swaps=%u bank=%u "
                "busy=%u scenes=%u vertex_pending=%u fragment_pending=%u "
                "texture_blocked=%u fatal=%u serial=%u vertex_word=%u fragment_word=%u",
                gpu.started_frames, gpu.skipped_frames, gpu.submitted_frames,
                gpu.pending_swaps, gpu.pool_bank, gpu.busy_banks,
                gpu.submitted_scenes, gpu.vertex_pending, gpu.fragment_pending,
                gpu.texture_blocked, gpu.fatal, gpu.scene_serial,
                gpu.vertex_word, gpu.fragment_word);
      }
      g_vframe++;
      names_prepare(n_scan);
      find_owns_input = ui_text_pump();
      if (ui_text_take(TXT_BROWSER_FIND, &find_text) > 0)
      {
         rom = n > 0 ? view_rom(cur) : -1;
         cur = browser_find_set(find_text, n_scan, rom);
         n = view_count(n_scan);
         browser_state_cache_free();
         g_scroll_cur = g_art_fade_idx = g_marq_idx = -1;
         idle = 0;
      }
      if (find_owns_input)
      {
         find_ignore_pad |= pd.Buttons;
         pd.Buttons = edges = 0;
         g_prev_pad = 0xFFFFFFFFu;
         tch_reset();
         g_tch.down = g_tch.dead = 1;
         tch_scroll_stop(&g_br_ts);
         idle = 0;
      }
      else
      {
         find_ignore_pad &= pd.Buttons;
         pd.Buttons &= ~find_ignore_pad;
         edges = pad_edges(pd.Buttons);
         tch_poll();
         {
            unsigned tapped = tch_buttons();
            /* Raw navigation wins over a simultaneous touch-button release. */
            if (!g_ui_home || !(pd.Buttons & (PSP_CTRL_UP | PSP_CTRL_DOWN |
                  PSP_CTRL_LEFT | PSP_CTRL_RIGHT | PSP_CTRL_LTRIGGER |
                  PSP_CTRL_RTRIGGER)))
               edges |= tapped;
         }
         vita_browser_touch(&cur, n, &edges, &idle, pd.Buttons,
                            g_ret_on || g_sw.active || g_swap.active ||
                            g_pop.active || (g_ui_home && !g_browser_state_open &&
                                             g_hm_lift > 0.02f));
         md_input(g_tch.down || g_br_ts.on);
         if (g_ui_home)
         {
            hm_pick_pad(&edges);
            edges = home_remap(edges);
         }
      }
#else
      edges = pad_edges(pd.Buttons);
#endif
      g_bframe++;

      /* L+R+SELECT in the browser: dump the gallery screen as displayed
       * pixels (plain file I/O — works in every build, including the
       * telemetry-stripped playable, which is the only build whose browser
       * ever shows: a harness ini suppresses it by design, ADR-0067). */
      if ((pd.Buttons & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_SELECT))
              == (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_SELECT))
      {
         static int shot_armed = 1;
         if (shot_armed)
         {
            browser_dump("ge_gallery");
            shot_armed = 0;
         }
      }

      /* Asset shoot: after the box art has streamed in, dump the gallery as
       * displayed pixels, then auto-pick so the run continues unattended
       * into the in-game menu demo. */
      if (g_ui_shots)
      {
         static int settle;
         if (++settle == 150)   /* let the box art fully stream in first */
         {
            browser_dump("ge_gallery");
            edges |= PSP_CTRL_CROSS;
         }
      }
      /* The crossfade from the game (ui_return_*): input waits for it. */
      if (g_ret_on)
         edges = 0;
      if (browser_demo(g_bframe, &edges))
         break;
      if (g_ctl_bdemo == 1 && g_bframe == 90)
      {
         g_ctl_bdemo = 2;
         ctl_bdemo_start();
         edges |= PSP_CTRL_START;
      }
      else if (g_ctl_bdemo == 2)
      {
         /* browser_settings() ran inside the previous iteration and has
          * returned, so the settings are closed: stop the script (its last
          * gap never plays out) and boot the game. */
         g_ctl_bdemo = 0;
         g_demo_on = -1;
         fe_evt("ui_demo_done");
         edges |= PSP_CTRL_CROSS;
      }
#ifdef VITA
      if (find_owns_input)
         edges = 0;
#endif

      /* TRIANGLE cycles the active hardware family, as a flare (see
       * switch_begin).  A press while one is running finishes it -- doing
       * the rescan now if the peak has not passed -- and starts the next
       * from the console it landed on.  The state shelf is keyed by list
       * index, so no switch starts while it is open. */
      /* The console picker (Home) asks for a console by g_con_pick: shown
       * at once, no flare -- a list that is walked row by row must not
       * flash bands at every step.  Every other layout keeps TRIANGLE as
       * the next console, as a flare. */
#ifdef VITA
      if (g_ui_home && g_con_pick >= 0 && !g_browser_state_open)
      {
         int to = g_con_pick;
         g_con_pick = -1;
         if (g_find[0])
         {
            rom = n > 0 ? view_rom(cur) : -1;
            cur = browser_find_set("", n_scan, rom);
            n = view_count(n_scan);
            tch_reset();
            tch_scroll_stop(&g_br_ts);
         }
         if (to != g_pcfg.console)
         {
            g_sw.to = to;
            browser_switch_apply(rom_dir, &n_scan, &n, &cur, &idle);
            g_pop.active = 0;
            g_swap.active = 0;
         }
      }
#endif
      if ((edges & PSP_CTRL_TRIANGLE) && !g_browser_state_open
#ifdef VITA
          && !g_ui_home
#endif
         )
      {
         int skipped = 0;
#ifdef VITA
         if (g_find[0])
         {
            rom = n > 0 ? view_rom(cur) : -1;
            cur = browser_find_set("", n_scan, rom);
            n = view_count(n_scan);
            tch_reset();
            tch_scroll_stop(&g_br_ts);
         }
#endif
         if (g_sw.active)
         {
            if (!g_sw.swapped)
               browser_switch_apply(rom_dir, &n_scan, &n, &cur, &idle);
            g_sw.active = 0;
            fx_reset();
            skipped = 1;
         }
         switch_begin(g_con_pick >= 0 ? g_con_pick
                                      : (g_pcfg.console + 1) % FE_CONSOLE_COUNT);
         g_con_pick = -1;
         g_pop.active = 0;
         g_swap.active = 0;
         fe_evt("ui_browser_switch from=%d to=%d skipped=%d",
                g_pcfg.console, g_sw.to, skipped);
         FE_EVT_ONLY(skipped);
      }
      if (g_sw.active)
      {
         if (switch_step())
            browser_switch_apply(rom_dir, &n_scan, &n, &cur, &idle);
         /* No decodes and no input mid-flare: a cover decode would stall
          * the animation, and the list is about to change under the
          * cursor.  START is the one thing still honoured, below. */
         idle = 0;
         edges &= PSP_CTRL_START;
      }
#ifdef VITA
      /* SELECT stepped the view when it went down.  SQUARE (the Lists page)
       * or any other button while it is still held takes that step back: the
       * animation is cancelled before the list changed, or the previous view
       * is set again.  Seen here, before the animation drops the buttons. */
      if (g_sel_stepped)
      {
         if (!(pd.Buttons & PSP_CTRL_SELECT))
            g_sel_stepped = 0;
         else if ((edges & PSP_CTRL_SQUARE) ||
                  (pd.Buttons & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER |
                                 PSP_CTRL_CROSS | PSP_CTRL_CIRCLE |
                                 PSP_CTRL_TRIANGLE | PSP_CTRL_START)) ||
                  g_browser_state_open || find_owns_input)
         {
            g_sel_stepped = 0;
            if (edges & PSP_CTRL_SQUARE)
            {
               g_sel_lists = 1;
               edges &= ~PSP_CTRL_SQUARE;
            }
            if (g_swap.active && !g_swap.rebuild && g_swap.f < SWAP_FRAMES / 2)
            {
               g_swap.active = 0;       /* the list had not changed yet */
               fx_reset();
            }
            else
            {
               int keep_rom = n > 0 ? view_rom(cur) : -1;
               lib_view_set(g_sel_prev_kind, g_sel_prev_which, n_scan);
               lib_view_evt(view_count(n_scan));
               n = view_count(n_scan);
               cur = 0;
               for (i = 0; i < n; i++)
                  if (view_rom(i) == keep_rom)
                     cur = i;
               g_swap.active = 0;
               fx_reset();
               browser_state_cache_free();
               g_scroll_cur = g_art_fade_idx = g_marq_idx = -1;
            }
         }
      }
#endif
      if (g_swap.active)
      {
         if (swap_step())
         {
            int found = 0, old_cur = cur;
            int keep_rom = n > 0 ? view_rom(cur) : -1;
            if (g_swap.rebuild)
               favs_build_view(n_scan);
            else
            {
#ifdef VITA
               /* SELECT: the next tab -- Games, Starred, then Recent when
                * something has been played (the Home only); a tab touched:
                * that one. */
               int vk, vw = 0;
               if (g_swap_to >= 0)
                  vk = g_swap_to == 1 ? VK_STAR : g_swap_to == 2 ? VK_RECENT
                                                                  : VK_ALL;
               else
                  lib_tab_next(n_scan, &vk, &vw);
               g_swap_to = -1;
               lib_view_set(vk, vw, n_scan);
#else
               g_browser_favs = !g_browser_favs;
#endif
#ifdef VITA
               lib_view_evt(view_count(n_scan));
               if (g_browser_recent)
                  fe_evt("ui_browser_view favs=0 shown=%d recent=1",
                         view_count(n_scan));
               else if (g_view_kind > VK_STAR)
                  fe_evt("ui_browser_view favs=1 shown=%d view=%s",
                         view_count(n_scan), LIB_VIEW_ID[g_view_kind]);
               else
#endif
               fe_evt("ui_browser_view favs=%d shown=%d", g_browser_favs,
                      view_count(n_scan));
            }
            /* Stay on the same game when it is in both lists; when the
             * row itself left (an untag), stay where the cursor was. */
            {
               n = view_count(n_scan);
               cur = 0;
               for (i = 0; i < n; i++)
                  if (view_rom(i) == keep_rom)
                  {
                     cur = i;
                     found = 1;
                  }
               if (!found && g_swap.rebuild && n > 0)
                  cur = old_cur < n ? old_cur : n - 1;
            }
            g_scroll_cur = -1;
            g_marq_idx = -1;
            g_art_fade_idx = -1;
            idle = 0;
         }
         edges &= PSP_CTRL_START;
      }
      if (pop_step() && !g_pop.add &&
#ifdef VITA
          LIB_STAR_VIEW()
#else
          g_browser_favs
#endif
         )
         swap_begin(1);                /* the untagged row leaves the view */

      rom = n > 0 ? view_rom(cur) : -1;

#ifdef VITA
      if (!find_owns_input && !g_browser_state_open && !g_ret_on &&
          !g_sw.active && !g_swap.active && !g_pop.active &&
          (!g_ui_home || g_hm_lift <= 0.02f) &&
          ((edges & BROWSER_FIND_BUTTON) ||
           ((edges & PSP_CTRL_CIRCLE) && (g_find[0] || n > 0 || g_browser_favs ||
                                          g_browser_recent))))
      {
         if ((edges & PSP_CTRL_CIRCLE) && !(edges & BROWSER_FIND_BUTTON) && g_find[0])
         {
            cur = browser_find_set("", n_scan, rom);
            n = view_count(n_scan);
            browser_state_cache_free();
            g_scroll_cur = g_art_fade_idx = g_marq_idx = -1;
         }
         else if (ui_text_open(TXT_BROWSER_FIND, tr("ui.find_a_game"), g_find, 63) != 0)
            osd_toast(tr("toast.the_keyboard_is_not_available"));
         edges = 0;
         idle = 0;
         tch_reset();
         tch_scroll_stop(&g_br_ts);
      }
#endif

      /* SELECT swaps the list for the favourites subset and back.  Not
       * while L+R are held: that is the screenshot chord above. */
#ifdef VITA
      /* SELECT steps through the views when it goes down.  If SQUARE comes
       * while it is held the step is taken back above and the game's
       * Collections page opens instead (the Home's Lists button is the same
       * page). */
      {
         int lists = (edges & BROWSER_LISTS_BUTTON) != 0 || g_sel_lists;
         edges &= ~BROWSER_LISTS_BUTTON;
         g_sel_lists = 0;
         if ((edges & PSP_CTRL_SELECT) && !g_browser_state_open &&
             !(pd.Buttons & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)))
         {
            if (edges & PSP_CTRL_SQUARE)
            {
               lists = 1;               /* both at once: no step at all */
               edges &= ~PSP_CTRL_SQUARE;
            }
            else if (!find_owns_input && !g_swap.active && !g_sw.active &&
                     !(pd.Buttons & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE |
                                     PSP_CTRL_TRIANGLE | PSP_CTRL_START)))
            {
               g_sel_prev_kind = g_view_kind;
               g_sel_prev_which = g_view_which;
               g_sel_stepped = 1;
               swap_begin(0);
            }
         }
         if (lists && n > 0 && !g_browser_state_open && !g_pop.active &&
             !g_swap.active && !g_sw.active && !g_pick_on)
         {
            int keep = view_rom(cur), kk;
            g_bpage.rom_dir = rom_dir;
            g_bpage.cur = cur;
            g_bpage.n = n;
            g_bpage.n_scan = n_scan;
            g_bpage.idle = idle;
            md_pause();
            if (g_ui_home) home_modal_enter();
            kk = ui_lists_run(rom_dir, keep, n_scan);
            if (g_ui_home) home_modal_leave(0);
            md_resume();
            if (kk)
            {
               /* collections changed: the counts, the view, the same game */
               lib_mark(n_scan);
               favs_build_view(n_scan);
               n = view_count(n_scan);
               cur = 0;
               for (i = 0; i < n; i++)
                  if (view_rom(i) == keep)
                     cur = i;
               browser_state_cache_free();
               g_scroll_cur = g_art_fade_idx = g_marq_idx = -1;
            }
            idle = 0;
            tch_reset();
            tch_scroll_stop(&g_br_ts);
            continue;
         }
      }
#else
      if ((edges & PSP_CTRL_SELECT) && !g_browser_state_open &&
          !(pd.Buttons & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)))
         swap_begin(0);
#endif
#ifdef VITA
      /* A tab touched (the Home's top bar): straight to it. */
      if ((edges & BROWSER_TAB_BUTTONS) && !g_browser_state_open &&
          !g_swap.active)
      {
         int k = (edges & BROWSER_TAB_BUTTON(0)) ? 0 :
                 (edges & BROWSER_TAB_BUTTON(1)) ? 1 : 2;
         if (k != browser_tab())
         {
            g_swap_to = k;
            swap_begin(0);
         }
      }
#endif

      /* SQUARE tags or untags the highlighted game and rewrites the file
       * at once.  In the favourites view an untag plays the pop first and
       * removes the row after it. */
      if ((edges & PSP_CTRL_SQUARE) && n > 0 && !g_browser_state_open &&
          !g_pop.active && !g_swap.active)
      {
         rom_entry *r = &g_roms[rom];
         int rc;
         if (r->is_fav)
         {
            rc = fe_favs_remove(&g_favs, r->name);
            r->is_fav = 0;
            g_fav_count--;
#ifdef VITA
            if (!LIB_STAR_VIEW())
#else
            if (!g_browser_favs)
#endif
               favs_build_view(n_scan);
            pop_begin(cur, 0);
         }
         else if ((rc = fe_favs_add(&g_favs, r->name)) == 0)
         {
            r->is_fav = 1;
            g_fav_count++;
            favs_build_view(n_scan);
            pop_begin(cur, 1);
         }
         else
            osd_toast(tr("toast.favourites_list_is_full"));
         if (rc == 0)
            rc = favs_save(rom_dir);
         fe_evt("ui_browser_fav op=%s rom=%s n=%u rc=%d",
                r->is_fav ? "add" : "remove", r->name, g_favs.n, rc);
         idle = 0;
      }

      /* LEFT opens the selected game's save-state shelf, for every
       * console. Shoulder buttons page the list. */
#ifdef VITA
      /* Home opens the shelf before the game's save metadata is known, and
       * a delete makes it unknown again until it is re-read: once it is
       * known that no slot holds a state, there is nothing to offer and the
       * shelf closes, as an emptied shelf always has. */
      if (g_browser_state_open && g_ui_home && !g_shelf_del &&
          home_states_known_empty(rom))
      {
         g_browser_state_open = 0;
         idle = 0;
         fe_evt("home_shelf_close reason=empty rom=%d", rom);
      }
#endif
      if (g_browser_state_open)
      {
         char state_path[PSP_FILE_PATH_CAP];
         SceIoStat st;
         /* SQUARE deletes the highlighted slot after an X on the panel's
          * plate; O or any other key keeps it, and while the question is
          * up nothing else acts (an X can never load instead). */
         if (g_shelf_del)
         {
            if (edges & PSP_CTRL_CROSS)
            {
               int s = g_shelf_del, ok;
               g_shelf_del = 0;
#ifdef VITA
               home_state_invalidate(rom);
#endif
               ok = browser_rom_state_path(rom_dir, rom, 1, state_path,
                                           sizeof(state_path)) == 0 &&
                    state_delete(state_path, (unsigned)s) == 0;
#ifdef VITA
               home_state_invalidate(rom);
               if (ok && g_ui_home) hm_cards_drop();
#endif
               snprintf(g_shelf_note, sizeof(g_shelf_note),
                        ok ? tr("ui.slot_deleted") : tr("ui.slot_not_deleted"), s);
               /* Refresh what the shelf shows: the slot list from the stick,
                * and the deleted slot's preview dropped (status 2 = none),
                * so not even the closing slide shows it.  An empty shelf has
                * nothing left to offer: it closes. */
               if (ok)
                  g_browser_preview_status[s - 1] = 2;
               if (!browser_rom_has_state(rom_dir, rom))
               {
                  g_browser_state_open = 0;
                  idle = 0;
               }
            }
            else if (edges)
               g_shelf_del = 0;
            edges = 0;
         }
         if (edges)
            g_shelf_note[0] = '\0';
         if ((edges & PSP_CTRL_SQUARE) &&
             g_browser_state_exists[g_browser_state_slot - 1])
         {
            g_shelf_del = g_browser_state_slot;
            edges = 0;
         }
         if (edges & PSP_CTRL_CIRCLE)
         {
            g_browser_state_open = 0;
            idle = 0;
         }
         else if (edges & PSP_CTRL_UP)
            g_browser_state_slot = g_browser_state_slot > 1
               ? g_browser_state_slot - 1 : PSP_STATE_SLOT_COUNT;
         else if (edges & PSP_CTRL_DOWN)
            g_browser_state_slot = g_browser_state_slot < PSP_STATE_SLOT_COUNT
               ? g_browser_state_slot + 1 : 1;
         else if ((edges & PSP_CTRL_RIGHT) && !(edges & PSP_CTRL_CROSS))
            g_browser_state_open = 0;
         else if (edges & PSP_CTRL_CROSS)
         {
#ifdef VITA
            home_state_invalidate(rom);
#endif
            if (browser_rom_state_path(rom_dir, rom,
                                       (unsigned)g_browser_state_slot,
                                       state_path, sizeof(state_path)) == 0 &&
                fe_host_state_recover(state_path) >= 0 &&
                sceIoGetstat(state_path, &st) >= 0 &&
                psp_rom_path_join(out, out_sz, rom_dir,
                                  g_roms[rom].name) == 0)
            {
               if (out_state_slot)
                  *out_state_slot = g_browser_state_slot;
               if (console_out)
                  *console_out = (fe_console_t)g_pcfg.console;
               launch_art_from_browser(rom);
               ui_loading_begin(out);
               if (pcfg_remember_rom(g_roms[rom].name) != 0)
                  fe_log("Could not remember last ROM: %s", g_roms[rom].name);
               fe_evt("ui_browser_pick rom=%s state_slot=%d",
                      g_roms[rom].name, g_browser_state_slot);
               art_free_all();
               browser_state_cache_free();
               browser_switch_settle(n_scan, idle, 1);
               return 0;
            }
#ifdef VITA
            home_state_invalidate(rom);
#endif
            osd_toast(tr("toast.no_saved_state_in_this_slot"));
         }
      }
      else if (n <= 0)
         ; /* nothing to move over; the empty notice below handles O */
      else if ((edges & PSP_CTRL_LEFT) && !g_ui_shots)
      {
         if (browser_rom_has_state(rom_dir, rom))
         {
            if (!g_browser_previews)
               g_browser_previews = (uint16_t *)memalign(16,
                  PSP_STATE_SLOT_COUNT * PSP_STATE_THUMB_WIDTH *
                  PSP_STATE_THUMB_TEX_HEIGHT * sizeof(uint16_t));
            g_browser_state_open = 1;
            g_browser_state_slot = 1;
#ifdef VITA
            /* the home screen's cards open on the first slot that holds
             * a state (browser_rom_has_state just filled the table) */
            if (g_ui_home)
            {
               int s;
               for (s = 0; s < PSP_STATE_SLOT_COUNT; s++)
                  if (g_browser_state_exists[s])
                  {
                     g_browser_state_slot = s + 1;
                     break;
                  }
            }
#endif
            g_shelf_del = 0;
            g_shelf_note[0] = '\0';
            g_browser_preview_rom = -1;
            memset(g_browser_preview_status, 0,
                   sizeof(g_browser_preview_status));
            idle = 0;
         }
      }
#ifdef GPSP_CHEATS
      /* RIGHT opens the selected game's cheats (LEFT is its save states). */
      else if ((edges & PSP_CTRL_RIGHT) && !g_ui_shots)
      {
         g_bpage.rom_dir = rom_dir;
         g_bpage.cur = cur;
         g_bpage.n = n;
         g_bpage.n_scan = n_scan;
         g_bpage.idle = idle;
#ifdef VITA
         md_pause();
         if (g_ui_home) home_modal_enter();
#endif
         browser_cheats(rom);
#ifdef VITA
         if (g_ui_home) home_modal_leave(0);
         md_resume();
#endif
         idle = 0;
         continue;
      }
#endif
      else if (edges & PSP_CTRL_UP)
         { cur = (cur + n - 1) % n; idle = 0; }
      else if (edges & PSP_CTRL_DOWN)
         { cur = (cur + 1) % n; idle = 0; }
#ifdef VITA
      else if (edges & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER))
      {
         cur = list_page(cur, n, (edges & PSP_CTRL_RTRIGGER) ? 1 : -1);
         idle = 0;
      }
#else
      else if (edges & PSP_CTRL_LTRIGGER)
         { cur = (cur + n - SHELF_ROWS % n) % n; idle = 0; }
      else if (edges & PSP_CTRL_RTRIGGER)
         { cur = (cur + SHELF_ROWS) % n; idle = 0; }
#endif
      if (edges & PSP_CTRL_START)
      {
         int settings_changed;
         g_bpage.rom_dir = rom_dir;
         g_bpage.cur = cur;
         g_bpage.n = n;
         g_bpage.n_scan = n_scan;
         g_bpage.idle = idle;
#ifdef VITA
         md_pause();
         if (g_ui_home) home_modal_enter();
#endif
         settings_changed = browser_settings();
#ifdef VITA
         art_dir_cache_invalidate();
         if (g_ui_home) home_modal_leave(1);
         md_resume();
         if (g_oc.launch)
         {
            /* Settings > Join online chose a game of the library to open
             * (vita/ui_vita_online.h): it boots as if picked from the list,
             * and ui_online_take_pending() tells the main loop to join the
             * room afterwards. */
            fe_console_t con = oc_console_of(g_oc.open_path);
            if (g_oc.snes_two && con != FE_CONSOLE_SNES && !ui_sega_two_ok((int)con))     /* a zip too */
               con = ui_sega_two_ok(pcfg_display_console()) ? (fe_console_t)pcfg_display_console() : FE_CONSOLE_SNES;
            g_oc.launch = 0;
            if (strlen(g_oc.open_path) >= out_sz)
               osd_toast(tr("toast.rom_path_is_too_long"));
            else
            {
               snprintf(out, out_sz, "%s", g_oc.open_path);
               if ((int)con != g_pcfg.console)
               {
                  g_pcfg.console = con;
                  pcfg_display_select(con);
               }
               if (console_out)
                  *console_out = con;
               if (out_state_slot)
                  *out_state_slot = 0;
               ui_loading_begin(out);
               fe_evt("ui_browser_pick rom=%s online=1", out);
               art_free_all();
               browser_state_cache_free();
               browser_switch_settle(n_scan, idle, 1);
               return 0;
            }
            g_oc.pending = 0;
            g_oc.snes_two = 0;
         }
#endif
#ifdef VITA
         if (g_library_resort)
         {
            /* Settings > Game order: the same game stays in focus. */
            int keep = n > 0 ? view_rom(cur) : -1;
            g_library_resort = 0;
            favs_build_view(n_scan);
            n = view_count(n_scan);
            cur = 0;
            for (i = 0; i < n; i++)
               if (view_rom(i) == keep)
                  cur = i;
            g_scroll_cur = g_art_fade_idx = g_marq_idx = -1;
            fe_evt("lib_order order=%d shown=%d", g_pcfg.lib_sort, n);
         }
#endif
         if (settings_changed)
         {
            art_free_all();
            browser_state_cache_free();
            browser_switch_settle(n_scan, idle, 1);
            return 1;
         }
         if (g_sh_quit)
            break;                    /* the harness script ended in there */
         if (g_sh_rescan
#ifdef VITA
             || g_library_refresh
#endif
            )
         {
            const char *remembered = g_pcfg.last_rom;
#ifdef VITA
            char focused[PSP_FILE_PATH_CAP];
            int manual_refresh = g_library_refresh;
            if (manual_refresh && n > 0)
            {
               snprintf(focused, sizeof(focused), "%s", g_roms[view_rom(cur)].name);
               remembered = focused;
            }
#endif
            /* Share game data walked the other consoles' ROMs, or a fetched
             * save changed what a row says: list this console again. */
            g_sh_rescan = 0;
#ifdef VITA
            rom_cache_clear();
            g_library_refresh = 0;
            g_empty_for = -1;
#endif
            art_free_all();
            browser_state_cache_free();
#ifdef VITA
            n_scan = rom_scan_boot(rom_dir, (fe_console_t)g_pcfg.console);
#else
            n_scan = rom_scan(rom_dir, (fe_console_t)g_pcfg.console);
#endif
            if (n_scan < 0)
               n_scan = 0;
#ifdef VITA
            if (manual_refresh && !g_scan_stop)
            {
               g_lpl_read = 0;       /* playlists RetroArch wrote since */
               lib_load(rom_dir);
            }
#endif
            favs_mark(n_scan);
#ifdef VITA
            ui_cover_inbox_scan(n_scan);
            if (g_scan_stop)
               g_prev_pad |= PSP_CTRL_CIRCLE | PSP_CTRL_CROSS;
#endif
            n = view_count(n_scan);
            cur = 0;
            for (i = 0; i < n; i++)
               if (remembered[0] &&
                   strcmp(g_roms[view_rom(i)].name, remembered) == 0)
                  cur = i;
#ifdef VITA
            if (manual_refresh)
            {
               if (!g_scan_stop)
                  osd_toast(n_scan == 1 ? tr("toast.game_found") : tr("toast.games_found"), n_scan);
               fe_evt("library_refresh_done console=%d roms=%d", g_pcfg.console, n_scan);
            }
#endif
            g_scroll_cur = -1;
            g_art_fade_idx = -1;
            g_marq_idx = -1;
            g_sw.active = 0;
            fx_reset();
         }
         idle = 0;
         continue;
      }
      rom = n > 0 ? view_rom(cur) : -1;
#ifdef VITA
      md_selection(rom, g_pcfg.console);
      browser_switch_settle(n_scan, idle, 0);
      ui_cover_pump(n_scan, idle);
      if (!g_ui_home || n <= 0)
      {
         artfetch_nav_busy(0);
         hm_art_poll(rom_dir, n_scan, idle);
         if (g_hm_art_any)
         {
            art_dir_cache_invalidate();
            g_hm_art_any = g_hm_art_all = 0;
         }
         hm_art_focus(rom_dir, rom, idle);
      }
#endif
#ifdef VITA
      /* Cover: a picture of your own for the game (Home's button). */
      if ((edges & BROWSER_COVER_BUTTON) && n > 0 && !g_browser_state_open)
      {
         ui_cover_enter(rom_dir, rom, n_scan);
         art_dir_cache_invalidate();
         edges = 0;
         idle = 0;
         tch_reset();
         tch_scroll_stop(&g_br_ts);
         continue;
      }
      edges &= ~BROWSER_COVER_BUTTON;
      if ((edges & BROWSER_BUBBLE_BUTTON) && n > 0 && !g_browser_state_open)
      {
         ui_bubble_enter(rom_dir, rom);
         edges = 0;
         idle = 0;
         tch_reset();
         tch_scroll_stop(&g_br_ts);
         continue;
      }
      edges &= ~BROWSER_BUBBLE_BUTTON;
      /* Title screen: the same launch, without continuing.  The game then
       * takes a new Continue point over the old one, so a thumb that slipped
       * off Left or Right must not do it: Up is asked for twice. */
      if ((edges & BROWSER_FRESH_BUTTON) && n > 0 && g_ui_home &&
          !g_browser_state_open && home_has_resume(rom))
      {
         static unsigned armed;
         static int armed_rom;
         const unsigned now = pspcompat_time_us();
         if (armed && armed_rom == rom && now - armed < 3000000u)
         {
            armed = 0;
            edges |= PSP_CTRL_CROSS;
         }
         else
         {
            armed = now ? now : 1;
            armed_rom = rom;
            osd_toast(tr("toast.press_up_again_to_start_at"));
            edges &= ~BROWSER_FRESH_BUTTON;
         }
      }
      else
         edges &= ~BROWSER_FRESH_BUTTON;
#endif
      if ((edges & PSP_CTRL_CROSS) && n > 0)
      {
         if (g_browser_state_open)
            continue;
         if (psp_rom_path_join(out, out_sz, rom_dir, g_roms[rom].name) != 0)
         {
            osd_toast(tr("toast.rom_path_is_too_long"));
            fe_evt("ui_browser_pick rejected=path_too_long rel=%s",
                   g_roms[rom].name);
            continue;
         }
         if (console_out)
            *console_out = (fe_console_t)g_pcfg.console;
         launch_art_from_browser(rom);
         ui_loading_begin(out);
         if (pcfg_remember_rom(g_roms[rom].name) != 0)
            fe_log("Could not remember last ROM: %s", g_roms[rom].name);
#ifdef VITA
         /* Home: Continue goes back to where the game was left; Title
          * screen (BROWSER_FRESH_BUTTON) plays from the battery save. */
         if (g_ui_home && !(edges & BROWSER_FRESH_BUTTON) &&
             home_has_resume(rom))
         {
            if (out_state_slot)
               *out_state_slot = PSP_STATE_RESUME;
            fe_evt("ui_browser_pick rom=%s continue=1", g_roms[rom].name);
         }
         else
#endif
         fe_evt("ui_browser_pick rom=%s", g_roms[rom].name);
         art_free_all();
         browser_state_cache_free();
         browser_switch_settle(n_scan, idle, 1);
         return 0;
      }

      if (n == 0)
      {
         /* No ROMs for this console, or no favourites in it.  The flare
          * still plays over this screen, so a switch out of an empty
          * console looks like any other. */
         vid_overlay_begin(1);
         browser_empty(rom_dir, n_scan);
#ifdef VITA
         if (g_ui_home)
            hm_pick_draw(n_scan);   /* the console list stays on screen over an empty console too (stepping through one) */
#endif
         switch_draw();
         ret_fade_layer();
         vid_overlay_end();
#ifdef VITA
         osd_draw();             /* the browser's own toasts ("3 games found") */
#endif
         ret_dump_frame();
         sceDisplayWaitVblankStart();
         vid_swap();
#ifdef VITA
         md_frame_end();
#endif
         if ((edges & PSP_CTRL_CIRCLE) && !g_browser_favs
#ifdef VITA
             && !g_find[0] && !g_browser_recent
#endif
            )
            break;
#ifdef VITA
         /* X on an empty console: look in the folder again (games copied
          * over FTP while this sat open appear without a restart). */
         if ((edges & PSP_CTRL_CROSS) && !g_browser_favs && !g_browser_recent &&
             !g_sw.active && !g_find[0])
         {
            rom_cache_clear();
            n_scan = rom_scan_boot(rom_dir, (fe_console_t)g_pcfg.console);
            if (n_scan < 0)
               n_scan = 0;
            favs_mark(n_scan);
            ui_cover_inbox_scan(n_scan);
            if (g_scan_stop)
               g_prev_pad |= PSP_CTRL_CIRCLE | PSP_CTRL_CROSS;
            n = view_count(n_scan);
            cur = 0;
            g_empty_for = -1;
            g_scroll_cur = -1;
            if (!g_scan_stop)
            {
               if (n_scan)
                  osd_toast(n_scan == 1 ? tr("toast.game_found") : tr("toast.games_found"),
                            n_scan);
               else
                  osd_toast(tr("toast.still_no_files_in_that_folder"),
                            skin_of(g_pcfg.console)->ext);
            }
            fe_evt("ui_browser_rescan console=%d roms=%d", g_pcfg.console,
                   n_scan);
         }
#endif
         continue;
      }

      /* Asset shoot: force the idle state so art loads unconditionally —
       * under PPSSPP, host input polling can produce phantom pad edges that
       * reset `idle` every few frames, silently starving the art loader
       * (the placeholder-cards mystery: no failure, no load, no evidence). */
      if (g_ui_shots)
         idle = 100;

#ifdef VITA
      md_end(MD_PRE_DRAW, pre_draw_t);
#endif
      vid_overlay_begin(1);

      /* Warm the cache around the cursor -- at most one decode per frame, so
       * holding a direction still scrolls smoothly. This is what removes the
       * art popping in as you move. */
      if (idle >= IDLE_PREFETCH && scroll_settled()
#ifdef VITA
          && !g_ui_home
#endif
         )
      {
         unsigned long long t = UI_DIAG_BEGIN();
         art_prefetch(rom_dir, cur, n);
         UI_DIAG_END(MD_PREFETCH, t);
      }

      unsigned long long draw_t = UI_DIAG_BEGIN();
#ifdef VITA
      if (g_ui_home)
         shell_home(rom_dir, cur, n, n_scan, idle);
      else
#endif
      if (g_ui_shell)
         shell_marquee(rom_dir, cur, n, n_scan, idle);
      else
         shell_shelf(rom_dir, cur, n, n_scan, idle);
#ifdef VITA
      if (g_ui_home)
         hm_pick_draw(n_scan);      /* over the whole page, under the flare */
#endif
#ifdef VITA
      if (!g_ui_home)
#endif
      browser_state_panel(rom_dir, rom, n);
      switch_draw();
      ret_fade_layer();

      vid_overlay_end();
#ifdef VITA
      osd_draw();                /* "Favourites list is full" and the like:
                                  * the PSP queues them for the next game */
#endif
      ret_dump_frame();
      UI_DIAG_END(MD_DRAW, draw_t);
      unsigned long long present_t = UI_DIAG_BEGIN();
      unsigned long long vblank_t = UI_DIAG_BEGIN();
      sceDisplayWaitVblankStart();
      UI_DIAG_END(MD_VBLANK, vblank_t);
      vid_swap();
      UI_DIAG_END(MD_PRESENT, present_t);
#ifdef VITA
      md_frame_end();
#endif
      if (idle < 1000)
         idle++;
   }
   art_free_all();
   browser_state_cache_free();
   browser_switch_settle(n_scan, idle, 1);
   return -1;
}
