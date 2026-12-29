/* config_psp.c — persisted frontend settings (see config_psp.h). */
#include <stdio.h>
#include <string.h>

#include "config_psp.h"
#include "video_psp.h"
#include "fe_util.h"
#include "fe_evt.h"
#include "../gbcore/gbcore.h"   /* GBCORE_PALETTE_* */
#ifdef VITA
#include <stdlib.h>
#include "pspcompat.h"        /* pspcompat_user_name: the default nick */
#include "i18n.h"
#include "vglyph.h"            /* the Chinese forms of the Han characters */
#include "plat.h"
#include "ui_host_hooks.h"   /* ui_host_link_direct */
#endif

psp_config g_pcfg;

/* 1 while the config file predates the Game Boy colours default (no
 * `gb_colours` key): a stored 0 is then the old, never-chosen "Auto". */
static int g_gbpal_legacy;
static int gbpal_load(int v)
{
   if (v < 0 || v >= GBCORE_PALETTE_COUNT)
      return GBCORE_PALETTE_GBC_AUTO;
   return v == GBCORE_PALETTE_AUTO && g_gbpal_legacy ? GBCORE_PALETTE_GBC_AUTO
                                                     : v;
}

static char cfg_path[256];

#ifdef VITA
/* SCREEN, TEXT SIZE, HIGH CONTRAST, LANGUAGE, THEME and TAP MENU: shared across
 * every console, the app and both players, so they live in <root>/display.ini
 * (the folder of config.ini) which snes.bin and md.bin read too (playerkit/src/
 * pk_uiprefs.h is the same file from their side).  screen=auto|oled|lcd|pstv
 * text_size=normal|large  contrast=off|on  language=auto|en|es|fr|de|it|
 * pt-BR|ja|zh-Hans (i18n.h; xx-long is the pseudo-locale of the tests)
 * theme=dark|light  tap_menu=on|off.  Written only when a value changed, with
 * the safe write of fe_ini_set. */
static const char *const ui_screen_tag[4] = { "auto", "oled", "lcd", "pstv" };
static int g_ui_saved[6] = { -1, -1, -1, -1, -1, -1 }; /* what the file holds */

static void ui_path(char *out, size_t n)
{
   const char *slash = strrchr(cfg_path, '/');
   const char *c2 = strrchr(cfg_path, '\\');
   size_t len;
   if (c2 > slash)
      slash = c2;
   len = slash ? (size_t)(slash - cfg_path) + 1 : 0;
   if (len + 12 >= n)
      len = 0;
   memcpy(out, cfg_path, len);
   snprintf(out + len, n - len, "display.ini");
}

/* The value of `key` in lower case (the players read display.ini that way,
 * playerkit/src/pk_uiprefs.h: "Large" and "ON" mean the same as "large" and
 * "on"); 0 when it is not there. */
static int ui_get_lower(const char *path, const char *key, char *v, size_t n)
{
   size_t i;
   if (!fe_ini_get(path, key, v, n))
      return 0;
   for (i = 0; v[i]; i++)
      if (v[i] >= 'A' && v[i] <= 'Z')
         v[i] = (char)(v[i] + 'a' - 'A');
   return 1;
}

/* The catalogue of display.ini's language, loaded: at start and when Settings
 * changes the row.  English whenever the file is not there. */
void pcfg_language_apply(void)
{
   i18n_dir(plat_app_dir());
   i18n_use(g_pcfg.language, pspcompat_system_lang());
   vglyph_region(i18n_current() == I18N_ZHS);      /* Chinese forms of the Han characters */
}

static void ui_prefs_load(void)
{
   char path[300], v[24];
   int i, have_theme = 0, have_tap = 0;
   ui_path(path, sizeof(path));
   g_pcfg.screen = 0;
   g_pcfg.text_large = 0;
   g_pcfg.contrast = 0;
   g_pcfg.language = I18N_AUTO;
   if (ui_get_lower(path, "language", v, sizeof(v)))
      g_pcfg.language = i18n_index(v);
   if (ui_get_lower(path, "screen", v, sizeof(v)))
      for (i = 0; i < 4; i++)
         if (!strcmp(v, ui_screen_tag[i]))
            g_pcfg.screen = i;
   if (ui_get_lower(path, "text_size", v, sizeof(v)))
      g_pcfg.text_large = !strcmp(v, "large") ? 1 : 0;
   if (ui_get_lower(path, "contrast", v, sizeof(v)))
      g_pcfg.contrast = !strcmp(v, "on") || !strcmp(v, "1") ? 1 : 0;
   if (ui_get_lower(path, "theme", v, sizeof(v)))
   {
      if (!strcmp(v, "light") || !strcmp(v, "1"))
      {
         g_pcfg.theme = 1;
         have_theme = 1;
      }
      else if (!strcmp(v, "dark") || !strcmp(v, "0"))
      {
         g_pcfg.theme = 0;
         have_theme = 1;
      }
   }
   if (ui_get_lower(path, "tap_menu", v, sizeof(v)))
   {
      if (!strcmp(v, "off") || !strcmp(v, "0"))
      {
         g_pcfg.tap_menu = 0;
         have_tap = 1;
      }
      else if (!strcmp(v, "on") || !strcmp(v, "1"))
      {
         g_pcfg.tap_menu = 1;
         have_tap = 1;
      }
   }
   g_ui_saved[0] = g_pcfg.screen;
   g_ui_saved[1] = g_pcfg.text_large;
   g_ui_saved[2] = g_pcfg.contrast;
   g_ui_saved[3] = g_pcfg.language;
   g_ui_saved[4] = have_theme ? g_pcfg.theme : 0;
   g_ui_saved[5] = have_tap ? g_pcfg.tap_menu : 1;
   pcfg_language_apply();
}

static void ui_prefs_save(void)
{
   char path[300];
   if (g_pcfg.screen < 0 || g_pcfg.screen > 3)
      g_pcfg.screen = 0;
   g_pcfg.text_large = g_pcfg.text_large ? 1 : 0;
   g_pcfg.contrast = g_pcfg.contrast ? 1 : 0;
   if (g_pcfg.language < 0 || g_pcfg.language >= I18N_LANGS)
      g_pcfg.language = I18N_AUTO;
   g_pcfg.theme = g_pcfg.theme ? 1 : 0;
   g_pcfg.tap_menu = g_pcfg.tap_menu ? 1 : 0;
   if (g_ui_saved[0] == g_pcfg.screen && g_ui_saved[1] == g_pcfg.text_large &&
       g_ui_saved[2] == g_pcfg.contrast && g_ui_saved[3] == g_pcfg.language &&
       g_ui_saved[4] == g_pcfg.theme && g_ui_saved[5] == g_pcfg.tap_menu)
      return;
   ui_path(path, sizeof(path));
   fe_ini_set(path, "screen", ui_screen_tag[g_pcfg.screen]);
   fe_ini_set(path, "text_size", g_pcfg.text_large ? "large" : "normal");
   fe_ini_set(path, "contrast", g_pcfg.contrast ? "on" : "off");
   fe_ini_set(path, "language", i18n_code[g_pcfg.language]);
   fe_ini_set(path, "theme", g_pcfg.theme ? "light" : "dark");
   fe_ini_set(path, "tap_menu", g_pcfg.tap_menu ? "on" : "off");
   g_ui_saved[0] = g_pcfg.screen;
   g_ui_saved[1] = g_pcfg.text_large;
   g_ui_saved[2] = g_pcfg.contrast;
   g_ui_saved[3] = g_pcfg.language;
   g_ui_saved[4] = g_pcfg.theme;
   g_ui_saved[5] = g_pcfg.tap_menu;
}
#endif

#ifdef VITA
/* vita.ini's old grid_strength, for a filter of LCD grid / scanlines that
 * becomes a Scanlines or LCD grid strength (config_psp.h). */
int g_pcfg_legacy_grid = 5;
#endif

/* PER-CONSOLE DISPLAY PROFILES, at the end of this file. */
static void pdisp_load(void);
static int  pdisp_write(int console);

/* VID_FILTER_*: 0 nearest, 2 sharp bilinear, and any other non-zero value is
 * bilinear -- what every value but 0 meant before sharp existed, so a file
 * written by anything older loads exactly as it did. */
/* What an out-of-range scale becomes: the PSP's 1x, as it always was; on
 * the Vita its own default (value 0 there is the small 2x picture). */
#ifdef VITA
#define PCFG_SCALE_BAD PCFG_SCALE_DEF
#else
#define PCFG_SCALE_BAD VID_SCALE_1X
#endif

static int pcfg_filter_clamp(int f)
{
#ifdef VITA
   /* 3..6, Vita only: the LCD grid, xBRZ, Scale3x, scanlines */
   if (f >= VID_FILTER_LCD && f < VID_FILTER_MODES)
      return f;
#endif
   if (f == VID_FILTER_SHARP)
      return VID_FILTER_SHARP;
   return f ? VID_FILTER_BILINEAR : VID_FILTER_NEAREST;
}

int pcfg_ff_mode(void)
{
#ifdef VITA
   if (g_pcfg.ff_mult_x10 == 20)
      return PCFG_FF_2X;          /* 1.3; a PSP reads any speed as 3x */
#endif
   if (g_pcfg.ff_mult_x10 != 0)
      return PCFG_FF_3X;
   return g_pcfg.ff_smooth ? PCFG_FF_SMOOTH : PCFG_FF_UNLIMITED;
}

void pcfg_ff_set_mode(int mode)
{
   if (mode < 0 || mode >= PCFG_FF_COUNT)
      mode = PCFG_FF_3X;
   g_pcfg.ff_mult_x10 = mode == PCFG_FF_3X ? 30 : mode == PCFG_FF_2X ? 20 : 0;
   g_pcfg.ff_smooth = mode != PCFG_FF_UNLIMITED;
}

const char *pcfg_ff_name(void)
{
   static const char *const names[PCFG_FF_COUNT] = {
      "3x", "Unlimited", "Unlimited Smooth", "2x"
   };
   return names[pcfg_ff_mode()];
}

/* Decimal fps -> hundredths, without pulling in strtod (and its locale) for
 * one key.  Accepts "40", "40.5", "40.00"; anything else falls back to `def`
 * rather than half-parsing, because a silently-wrong session rate is a desync
 * the field log would not explain. */
int pcfg_fps_x100(const char *ini, const char *key, int def)
{
   char buf[16];
   const char *p;
   int whole = 0, frac = 0, digits = 0, seen = 0, v;

   if (!fe_ini_get(ini, key, buf, sizeof(buf)) || !buf[0])
      return def;

   for (p = buf; *p == ' ' || *p == '\t'; p++)
      ;
   for (; *p >= '0' && *p <= '9'; p++, seen++)
   {
      int digit = *p - '0';
      /* Reject values above 1000 before multiplication can overflow. */
      if (whole > 100 || (whole == 100 && digit > 0))
         return def;
      whole = whole * 10 + digit;
   }
   if (*p == '.')
      for (p++; *p >= '0' && *p <= '9' && digits < 2; p++, digits++, seen++)
         frac = frac * 10 + (*p - '0');
   while (*p >= '0' && *p <= '9')            /* extra precision: ignore */
      p++;
   while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
      p++;
   if (!seen || *p)
      return def;                            /* junk in the value: keep `def` */

   if (digits == 1)
      frac *= 10;
   else if (digits == 0)
      frac = 0;
   if (whole > 1000)
      return def;
   v = whole * 100 + frac;
   if (v < PCFG_SESSION_FPS_MIN) v = PCFG_SESSION_FPS_MIN;
   if (v > PCFG_SESSION_FPS_MAX) v = PCFG_SESSION_FPS_MAX;
   return v;
}

/* Bind a document to cfg_path for a run of fe_ini_set calls: 0 = bound,
 * -1 = the file could not be held (too big / unreadable): nothing is
 * written, so nothing in it is lost. */
static int pcfg_doc_begin(fe_ini_doc *d, const char *why)
{
   if (fe_ini_doc_load(d, cfg_path) != 0)
   {
      fe_evt("config_save_refused why=%s reason=unreadable_or_over_%u_bytes",
             why, (unsigned)FE_INI_DOC_CAP - 1);
      FE_EVT_ONLY(why);
      return -1;
   }
   fe_ini_doc_bind(d, cfg_path);
   return 0;
}

static int pcfg_doc_end(fe_ini_doc *d, const char *why)
{
   int rc;
   fe_ini_doc_bind(NULL, NULL);
   rc = fe_ini_doc_save(d, cfg_path);
   if (rc != 0 || d->save_fallback)
      fe_evt("config_save why=%s rc=%d overflow=%d in_place=%d", why, rc,
             d->overflow, d->save_fallback);
   FE_EVT_ONLY(why);
   return rc;
}

void pcfg_load(const char *ini_path)
{
   fe_ini_doc doc;                     /* 8 KiB of stack, no heap */
   snprintf(cfg_path, sizeof(cfg_path), "%s", ini_path);
   pcfg_load_doc(ini_path, fe_ini_doc_load(&doc, cfg_path) == 0 ? &doc : NULL);
}

void pcfg_load_doc(const char *ini_path, fe_ini_doc *doc)
{
   snprintf(cfg_path, sizeof(cfg_path), "%s", ini_path);
   if (doc && doc->ok)
      fe_ini_doc_bind(doc, cfg_path);

   /* ADR-0071: the playable/variant builds default to an UPSCALED picture;
    * the harness stays at 1x so its frame-time numbers remain comparable with
    * every run recorded before this existed.  PCFG_SCALE_DEF / PCFG_PROFILE_DEF
    * come from the build, not from a runtime branch. */
   g_pcfg.scale       = (int)fe_ini_get_int(cfg_path, "scale", PCFG_SCALE_DEF);
   g_pcfg.profile     = (int)fe_ini_get_int(cfg_path, "profile",
                                            PCFG_PROFILE_SPEED);
   g_pcfg.me_mode     = (int)fe_ini_get_int(cfg_path, "me_mode",
                                            PCFG_ME_MODE_DEF);
   /* 1.4 (docs/DEFAULTS-1.4.md): the Vita's base filter is sharp bilinear
    * -- what Auto falls back to when it does not smooth: never nearest,
    * whose uneven pixels at 960 x 544 are the look to avoid */
   g_pcfg.filter      = (int)fe_ini_get_int(cfg_path, "filter",
#ifdef VITA
                                            VID_FILTER_SHARP);
#else
                                            VID_FILTER_NEAREST);
#endif
   g_pcfg.ff_mult_x10 = (int)fe_ini_get_int(cfg_path, "ff_mult_x10", 30);
   g_pcfg.ff_hold     = (int)fe_ini_get_int(cfg_path, "ff_hold", 1);
   g_pcfg.frameskip_sparse = (int)fe_ini_get_int(cfg_path, "frameskip_sparse", 0);
   if (g_pcfg.frameskip_sparse < 0 || g_pcfg.frameskip_sparse > 15)
      g_pcfg.frameskip_sparse = 0;
   g_pcfg.ff_smooth   = (int)fe_ini_get_int(cfg_path, "ff_smooth", 0) ? 1 : 0;
   g_pcfg.ff_audio    = (int)fe_ini_get_int(cfg_path, "ff_audio", 0);
   if (g_pcfg.ff_audio < 0 || g_pcfg.ff_audio > 2)
      g_pcfg.ff_audio = g_pcfg.ff_audio ? 1 : 0;
   g_pcfg.theme       = (int)fe_ini_get_int(cfg_path, "theme", 0) ? 1 : 0;
#ifdef VITA
   g_pcfg.tap_menu    = (int)fe_ini_get_int(cfg_path, "tap_menu", 1) ? 1 : 0;
   ui_prefs_load();
#endif
   g_pcfg.ui_shell    = (int)fe_ini_get_int(cfg_path, "ui_shell", 0) ? 1 : 0;
#ifdef VITA
   g_pcfg.ui_home     = (int)fe_ini_get_int(cfg_path, "ui_home", 1) ? 1 : 0;
   g_pcfg.previews    = (int)fe_ini_get_int(cfg_path, "previews", 1) ? 1 : 0;
   g_pcfg.full_speed  = (int)fe_ini_get_int(cfg_path, "full_speed", 1) ? 1 : 0;
   g_pcfg.lib_sort    = (int)fe_ini_get_int(cfg_path, "lib_sort", 0);
   if (g_pcfg.lib_sort < 0 || g_pcfg.lib_sort > 2)
      g_pcfg.lib_sort = 0;
   g_pcfg.lib_names   = (int)fe_ini_get_int(cfg_path, "lib_names", 0) ? 1 : 0;
   g_pcfg.ab_buttons  = (int)fe_ini_get_int(cfg_path, "ab_buttons", -1);
   if (g_pcfg.ab_buttons < -1 || g_pcfg.ab_buttons > 1)
      g_pcfg.ab_buttons = -1;
   g_pcfg.stick_rewind = (int)fe_ini_get_int(cfg_path, "stick_rewind", 1) ? 1 : 0;
   g_pcfg.rear_touch = (int)fe_ini_get_int(cfg_path, "rear_touch", 0) ? 1 : 0;
   g_pcfg.update_check = (int)fe_ini_get_int(cfg_path, "update_check", 1) ? 1 : 0;
   g_pcfg.ws_blend = (int)fe_ini_get_int(cfg_path, "ws_blend", 1) ? 1 : 0;
   g_pcfg.nes_wide = (int)fe_ini_get_int(cfg_path, "nes_wide", 0);
   g_pcfg.nes_pal_smooth = (int)fe_ini_get_int(cfg_path, "nes_pal_smooth", 1) ? 1 : 0;
   g_pcfg.steady_pacing = (int)fe_ini_get_int(cfg_path, "steady_pacing", 1) ? 1 : 0;
   g_pcfg.gb_printer = (int)fe_ini_get_int(cfg_path, "gb_printer", 1) ? 1 : 0;
   g_pcfg.smooth_handoff = (int)fe_ini_get_int(cfg_path, "smooth_handoff", 1) ? 1 : 0;
   {
      char c4[16];
      g_pcfg.core4_off = fe_ini_get(cfg_path, "core4", c4, sizeof(c4)) &&
                         (c4[0] == 'o' || c4[0] == 'O' || c4[0] == '0') ? 1 : 0;
   }
   g_pcfg.quick_response = (int)fe_ini_get_int(cfg_path, "quick_response", -1);
   if (g_pcfg.quick_response < -1 || g_pcfg.quick_response > 2)
      g_pcfg.quick_response = -1;
   g_pcfg.gb_core = (int)fe_ini_get_int(cfg_path, "gb_core", 0) == 1 ? 1 : 0;
   if (g_pcfg.nes_wide < 0 || g_pcfg.nes_wide > 2)
      g_pcfg.nes_wide = 0;
#endif
   g_pcfg.me_dirty    = (int)fe_ini_get_int(cfg_path, "me_dirty", 1) ? 1 : 0;
   g_pcfg.rom_resident = (int)fe_ini_get_int(cfg_path, "rom_resident", 1) ? 1 : 0;
   g_pcfg.show_fps    = (int)fe_ini_get_int(cfg_path, "show_fps", 0) ? 1 : 0;
#ifdef REWIND
   g_pcfg.rewind      = (int)fe_ini_get_int(cfg_path, "rewind", PCFG_REWIND_DEFAULT) ? 1 : 0;
   /* No key: Medium.  Any other number (a 1..8 written by an earlier build,
    * a hand edit) becomes the nearest named length not above it. */
   g_pcfg.rewind_mb   = pcfg_rewind_mb_snap(
      fe_ini_get_int(cfg_path, "rewind_mb", PCFG_REWIND_MB_DEFAULT));
#endif
   g_pcfg.rtc_realtime = (int)fe_ini_get_int(cfg_path, "rtc_realtime", 1) ? 1 : 0;
   {
      /* A value we do not know is OFF (or on Vita, d-pad move by default,
       * off when chosen for a drifting stick). */
      char sv[24];
#ifdef VITA
      g_pcfg.stick = CTL_STICK_MOVE;
#else
      g_pcfg.stick = CTL_STICK_OFF;
#endif
      if (fe_ini_get(cfg_path, "stick", sv, sizeof(sv)) &&
          ctl_stick_parse(sv, &g_pcfg.stick) != 0)
      {
         fe_evt("config_stick_invalid value=\"%s\" -> off", sv);
         g_pcfg.stick = CTL_STICK_OFF;
      }
      g_pcfg.stick_warned =
         (int)fe_ini_get_int(cfg_path, "stick_warned", 0) ? 1 : 0;
   }
   /* 2.0: Game Boy colours default to GBC auto (the Game Boy Color's own
    * colours for each game).  A file written before it carries no
    * `gb_colours` key, and its 0 meant "Auto" (Super Game Boy colours),
    * which nobody chose on purpose: it becomes the new default. */
   {
      char gv[16];
      g_gbpal_legacy = !fe_ini_get(cfg_path, "gb_colours", gv, sizeof(gv));
   }
   g_pcfg.gb_palette  = gbpal_load((int)fe_ini_get_int(cfg_path, "gb_palette",
                                                         GBCORE_PALETTE_GBC_AUTO));
   g_pcfg.bench_mode  = (int)fe_ini_get_int(cfg_path, "bench_mode", 0) ? 1 : 0;
#ifdef GPSP_PLAYABLE
   /* Bench mode is a HARNESS facility: it forces uncapped + every-frame
    * render and hijacks the FF chip, which reads as "fast-forward is
    * broken" to anyone who is not benchmarking.  A release build must not
    * be able to enter it, however stale the config.ini on the card is. */
   g_pcfg.bench_mode  = 0;
#endif
   /* ADR-0019: default OFF — a session must not cost rendered frames on a
    * console that is holding real time (which the field says both are). */
   g_pcfg.net_frameskip = (int)fe_ini_get_int(cfg_path, "net_frameskip", 0);
   {
      int thr = (int)fe_ini_get_int(cfg_path, "net_skip_threshold", 25);
      if (thr < 5)  thr = 5;
      if (thr > 90) thr = 90;
      snprintf(g_pcfg.net_skip_threshold_str,
               sizeof(g_pcfg.net_skip_threshold_str), "%d", thr);
   }
   if (g_pcfg.net_frameskip < 0 || g_pcfg.net_frameskip > 2)
      g_pcfg.net_frameskip = 0;
   /* ADR-0021: default 1 (prompt) — PdpSend is the one per-frame session
    * cost whose price is only knowable on hardware, so keep it off the emu
    * thread.  2 = deferred (drains in the vblank slack); 0 = inline. */
   g_pcfg.net_tx_thread = (int)fe_ini_get_int(cfg_path, "net_tx_thread", 1);
   if (g_pcfg.net_tx_thread < 0 || g_pcfg.net_tx_thread > 2)
      g_pcfg.net_tx_thread = 1;
   /* ADR-0024: default 1 — no memory-stick write on the emulation thread.
    * Both spellings are accepted so the A/B never silently no-ops. */
   g_pcfg.log_thread =
      (int)fe_ini_get_int(cfg_path, "log_thread",
                          fe_ini_get_int(cfg_path, "net_log_thread", 1));
   if (g_pcfg.log_thread < 0 || g_pcfg.log_thread > 1)
      g_pcfg.log_thread = 1;
   /* ADR-0025: default 1 — the .sav block writes leave the emulation thread
    * too.  0 restores ADR-0020's budgeted in-frame drain for an A/B. */
   g_pcfg.sram_thread = (int)fe_ini_get_int(cfg_path, "sram_thread", 1);
   if (g_pcfg.sram_thread < 0 || g_pcfg.sram_thread > 1)
      g_pcfg.sram_thread = 1;
   /* ADR-0033 REMAPS THIS KEY.  0 = off (unchanged), 1 = default, now
    * FIXED-RATE session clamping (was: ADR-0027/0028's adaptive matcher),
    * 2 = that adaptive matcher, kept for the A/B.  An existing config.ini
    * with `net_pace_match=1` silently adopts the new policy — intended: 1
    * still means "pace during a session", only the how changed. */
   /* ADR-0078 adds 3 = backpressure: FIXED's clamp with a floating base
    * driven by live TX-queue depth.  Host-only in effect; a join running 3
    * degrades to plain fixed. */
   g_pcfg.net_pace_match =
      (int)fe_ini_get_int(cfg_path, "net_pace_match", 1);
   if (g_pcfg.net_pace_match < 0 || g_pcfg.net_pace_match > 3)
      g_pcfg.net_pace_match = 1;
   g_pcfg.net_session_fps_x100 =
      pcfg_fps_x100(cfg_path, "net_session_fps", PCFG_SESSION_FPS_DEF);
   /* ADR-0035: default 1 = snap to a whole-vblank rate.  0 restores the raw
    * fractional target for the A/B. */
   g_pcfg.net_session_fps_snap =
      /* Default 0, not 1: the shipping rate (45.00) is not on the
       * 59.94/N ladder, and snapping would silently demote it to 29.97.
       * See PCFG_SESSION_FPS_DEF. */
      (int)fe_ini_get_int(cfg_path, "net_session_fps_snap", 0);
   if (g_pcfg.net_session_fps_snap < 0 || g_pcfg.net_session_fps_snap > 1)
      g_pcfg.net_session_fps_snap = 1;
   /* Phase 5h: default 2 — the field run has to come back with the video
    * split, and level 1 is one config edit away for the probe-cost A/B. */
   g_pcfg.core_phase = (int)fe_ini_get_int(cfg_path, "core_phase", 2);
#ifdef CORE_PHASE_FORCE
   /* Pin the probe level for a measurement build.  Editing core_phase in
    * config.ini does not stick -- pcfg_save() rewrites the file from g_pcfg
    * on exit -- so a hand edit is lost every run, which is why the OSD j%/f%
    * fields have always read 0.  Applied HERE, at the config read, not later
    * in main: subsystems branch on core_phase during init, and forcing it
    * after they have already decided leaves them inconsistent (a late
    * override built fine and then would not boot). */
   g_pcfg.core_phase = CORE_PHASE_FORCE;
#endif
   if (g_pcfg.core_phase < 0 || g_pcfg.core_phase > 3)
      g_pcfg.core_phase = 2;
   /* ADR-0034 (amended): default **2 = VRAM**.  The hardware A/B is in and it
    * is not close — PSP-1000, per frame: cached 2513 us, uncached 2215,
    * **VRAM 1800**.  713 us/frame saved against the old default, and most of
    * it came from `gu` (1176 -> 728), not the copy.  Modes 0 and 1 stay for
    * the A/B.  vid_set_blit_mode() falls back to 0 if the VRAM bump does not
    * fit, so a console with a different VRAM layout still boots. */
   g_pcfg.blit_mode = (int)fe_ini_get_int(cfg_path, "blit_mode",
                                          VID_BLIT_VRAM);
   if (g_pcfg.blit_mode < 0 || g_pcfg.blit_mode >= VID_BLIT_MODES)
      g_pcfg.blit_mode = VID_BLIT_CACHED;
   /* ADR-0040: OFF until hardware says otherwise.  The rig can prove the
    * deferred path draws the right pixels; it cannot tell us what the
    * overlap is worth, so the user decides with a config edit. */
   g_pcfg.gu_defer = (int)fe_ini_get_int(cfg_path, "gu_defer", 0);
   g_pcfg.rfu_rx_cap = (int)fe_ini_get_int(cfg_path, "rfu_rx_cap", 0);
   g_pcfg.rfu_pace_max_hold =
      (int)fe_ini_get_int(cfg_path, "rfu_pace_max_hold", 24);
   g_pcfg.net_session_fps_force =
      (int)fe_ini_get_int(cfg_path, "net_session_fps_force", 0) ? 1 : 0;
   g_pcfg.nd_rto_min_us =
      (int)fe_ini_get_int(cfg_path, "nd_rto_min_us", 50000);
   g_pcfg.standby = (int)fe_ini_get_int(cfg_path, "standby", 1);
   g_pcfg.quick_return =
      (int)fe_ini_get_int(cfg_path, "quick_return", 1) ? 1 : 0;
   g_pcfg.me_boot = (int)fe_ini_get_int(cfg_path, "me_boot", 1) ? 1 : 0;
   /* Session overlay chip; the WLAN-off warning is never gated by this. */
   g_pcfg.osd_wireless = (int)fe_ini_get_int(cfg_path, "osd_wireless", 1);
   g_pcfg.osd_wireless = g_pcfg.osd_wireless ? 1 : 0;
   g_pcfg.fast_link = (int)fe_ini_get_int(cfg_path, "fast_link", 0) ? 1 : 0;
   if (!fe_ini_get(cfg_path, "group", g_pcfg.group, sizeof(g_pcfg.group)))
      strcpy(g_pcfg.group, "GPSP07");
   if (!fe_ini_get(cfg_path, "nick", g_pcfg.nick, sizeof(g_pcfg.nick)))
#ifdef VITA
   {
      /* A first run: the name the console's owner gave it, so the other
       * player's room list says who is hosting without any setup. */
      pspcompat_user_name(g_pcfg.nick, 16);
      if (!g_pcfg.nick[0])
         strcpy(g_pcfg.nick, "Vita");
   }
   /* lan_room_info.nick is 16 bytes: a longer name from an old file is cut
    * here, once, instead of differently on every screen. */
   g_pcfg.nick[15] = '\0';
   g_pcfg.net_conn = (int)fe_ini_get_int(cfg_path, "net_conn", 0);
   if (g_pcfg.net_conn < 0 || g_pcfg.net_conn > 3)
      g_pcfg.net_conn = 0;
   /* 2.0: Connection "Internet" (the typed address) became Online (a room
    * code).  The typed-address row is hidden unless vita.ini link_direct = 1,
    * so a saved 1 would pick a connection the page does not show: it is
    * Online now (the file is rewritten when anything is saved). */
   if (g_pcfg.net_conn == 1 && !ui_host_link_direct())
      g_pcfg.net_conn = 3;
   g_pcfg.online_relay = (int)fe_ini_get_int(cfg_path, "online_relay", 0) ? 1 : 0;
   g_pcfg.link_delay = (int)fe_ini_get_int(cfg_path, "link_delay", 0);
   if (g_pcfg.link_delay < 0 || g_pcfg.link_delay > PCFG_LINK_DELAY_MAX)
      g_pcfg.link_delay = 0;
   g_pcfg.local_partner =
      (int)fe_ini_get_int(cfg_path, "local_partner", 0) ? 1 : 0;
   g_pcfg.local_layout =
      (int)fe_ini_get_int(cfg_path, "local_layout", 0) ? 1 : 0;
   g_pcfg.local_touch2 =
      (int)fe_ini_get_int(cfg_path, "local_touch2", 0) ? 1 : 0;
   {
      char v[8];
      g_pcfg.touch_keep = fe_ini_get(cfg_path, "touch", v, sizeof(v)) ? 1 : 0;
      g_pcfg.touch = (int)fe_ini_get_int(cfg_path, "touch", 1) ? 1 : 0;
   }
   {
      /* The nearest of the menu's choices: a hand-edited 45 is 30 or 60,
       * never a value the Settings row cannot show. */
      int want = (int)fe_ini_get_int(cfg_path, "rewind", PCFG_REWIND_DEFAULT);
      int i, best = 0;
      char v[8];
      for (i = 1; i < PCFG_REWIND_STEPS; i++)
         if (abs(pcfg_rewind_steps[i] - want) <
             abs(pcfg_rewind_steps[best] - want))
            best = i;
      g_pcfg.rewind = pcfg_rewind_steps[best];
      g_pcfg.rewind_mb_keep =
         fe_ini_get(cfg_path, "rewind_mb", v, sizeof(v)) ? 1 : 0;
      g_pcfg.rewind_mb =
         (int)fe_ini_get_int(cfg_path, "rewind_mb", PCFG_REWIND_MB_DEFAULT);
      if (g_pcfg.rewind_mb < 4)  g_pcfg.rewind_mb = 4;
      if (g_pcfg.rewind_mb > 64) g_pcfg.rewind_mb = 64;
      g_pcfg.hints = (int)fe_ini_get_int(cfg_path, "hints", 1);
      if (g_pcfg.hints < 0 || g_pcfg.hints > 3)
         g_pcfg.hints = 0;
      g_pcfg.chord_guard =
         fe_ini_get_int(cfg_path, "chord_guard", 1) ? 1 : 0;
   }
   {
      int i, n = 0;
      memset(g_pcfg.net_addr, 0, sizeof(g_pcfg.net_addr));
      for (i = 0; i < PCFG_NET_ADDRS; i++)
      {
         char key[16], v[24];
         snprintf(key, sizeof(key), "net_addr%d", i + 1);
         if (fe_ini_get(cfg_path, key, v, sizeof(v)) && v[0])
            snprintf(g_pcfg.net_addr[n++], sizeof(g_pcfg.net_addr[0]), "%s",
                     v);
      }
   }
#else
      strcpy(g_pcfg.nick, "PSP");
#endif
   g_pcfg.console = (int)fe_ini_get_int(cfg_path, "console", FE_CONSOLE_GBA);
   if (g_pcfg.console < FE_CONSOLE_GBA || g_pcfg.console >= FE_CONSOLE_COUNT)
      g_pcfg.console = FE_CONSOLE_GBA;
   fe_ini_get(cfg_path, "last_rom", g_pcfg.last_rom, sizeof(g_pcfg.last_rom));
   /* Every bind_* key is validated here; a bad one is reported
    * (config_bind_invalid) and falls back to its DEFAULT, never to unbound.
    * The legacy `btn_swap` key is read in there too, and only there: a 3.0
    * swapped-A/B config becomes explicit bind_a/bind_b (ctl_load_ini). */
   ctl_load_ini(&g_pcfg.controls, cfg_path);

   if (g_pcfg.scale < 0 || g_pcfg.scale >= VID_SCALE_MODES)
      g_pcfg.scale = PCFG_SCALE_BAD;
   g_pcfg.filter = pcfg_filter_clamp(g_pcfg.filter);
   g_pcfg.loading_art =
      (int)fe_ini_get_int(cfg_path, "loading_art", 1) ? 1 : 0;
   g_pcfg.gbc_color_correction =
      (int)fe_ini_get_int(cfg_path, "gbc_color_correction", 1) ? 1 : 0;
   /* Last: the legacy scale/filter/gb_palette above are the migration
    * defaults for every console's profile, so they must be final first. */
   pdisp_load();
   /* All former capped profiles migrate to the former 3x Smooth policy.
    * Max and Max Smooth retain their respective unlimited selections. */
   pcfg_ff_set_mode(pcfg_ff_mode());
   g_pcfg.gblink_delay_cfg = (int)fe_ini_get_int(cfg_path, "gblink_delay", -1);
   fe_ini_doc_bind(NULL, NULL);

   fe_log("config loaded: scale=%s filter=%s ff_mult_x10=%d ff_hold=%d "
          "group=%s net_frameskip=%d net_skip_threshold=%s net_tx_thread=%d "
          "log_thread=%d sram_thread=%d net_pace_match=%d "
          "net_session_fps=%d.%02d snap=%d core_phase=%d blit_mode=%d "
          "gu_defer=%d rfu_rx_cap=%d",
          vid_scale_name(g_pcfg.scale),
          vid_filter_name(g_pcfg.filter), g_pcfg.ff_mult_x10, g_pcfg.ff_hold,
          g_pcfg.group, g_pcfg.net_frameskip, g_pcfg.net_skip_threshold_str,
          g_pcfg.net_tx_thread, g_pcfg.log_thread, g_pcfg.sram_thread,
          g_pcfg.net_pace_match,
          g_pcfg.net_session_fps_x100 / 100, g_pcfg.net_session_fps_x100 % 100,
          g_pcfg.net_session_fps_snap, g_pcfg.core_phase, g_pcfg.blit_mode,
          g_pcfg.gu_defer, g_pcfg.rfu_rx_cap);
}

/* ADR-0035.  The load path already clamps every enum, so a bad value in the
 * FILE is harmless — but a bad value in MEMORY at save time means something
 * wrote where it should not have, and clamping on the way out would erase the
 * only evidence.  So check before writing, say so loudly, and then clamp.
 *
 * This is the guard the field build did not have: it shipped
 * `blit_mode = 1347637319` into the user's config.ini with no log line, and
 * the corruption was only noticed because a human read the ini.  Every one of
 * these fields is a small enum, so "outside its range" is proof, not
 * suspicion.  Returns the number of fields that were wrong. */
static int pcfg_validate(const char *when)
{
   int bad = 0;

   (void)when; /* FE_EVT_ONLY may compile away all uses in host builds. */
   FE_EVT_ONLY(when);   /* names the caller in the report only */

#define PCFG_CHK(field, lo, hi, fallback)                                     \
   do {                                                                       \
      if ((int)g_pcfg.field < (lo) || (int)g_pcfg.field > (hi))               \
      {                                                                       \
         fe_evt("config_corrupt when=%s field=%s value=%d range=%d..%d "       \
                "-> %d", when, #field, (int)g_pcfg.field, (lo), (hi),         \
                (fallback));                                                  \
         g_pcfg.field = (fallback);                                           \
         bad++;                                                               \
      }                                                                       \
   } while (0)

   PCFG_CHK(scale,                0, VID_SCALE_MODES - 1, PCFG_SCALE_DEF);
   PCFG_CHK(profile,              0, 1, PCFG_PROFILE_SPEED);
   PCFG_CHK(me_mode,              0, 1, PCFG_ME_MODE_DEF);
   PCFG_CHK(filter,               0, VID_FILTER_MODES - 1, 0);
   PCFG_CHK(ambient,              0, PCFG_AMB_MODES - 1, PCFG_AMBIENT_DEF);
   PCFG_CHK(ff_hold,              0, 1, 1);
   PCFG_CHK(net_frameskip,        0, 2, 0);
   PCFG_CHK(net_tx_thread,        0, 2, 1);
   PCFG_CHK(log_thread,           0, 1, 1);
   PCFG_CHK(sram_thread,          0, 1, 1);
   PCFG_CHK(net_pace_match,       0, 3, 1);   /* 3 = ADR-0078 backpressure */
   PCFG_CHK(core_phase,           0, 3, 2);
   PCFG_CHK(blit_mode,            0, VID_BLIT_MODES - 1, VID_BLIT_CACHED);
   PCFG_CHK(gu_defer,             0, 1, 0);
   PCFG_CHK(rfu_rx_cap,           0, 16, 0);   /* RFU_PKT_QUEUE deep */
   PCFG_CHK(rfu_pace_max_hold,    0, 28, 24);  /* 32 = the game's timeout */
   PCFG_CHK(net_session_fps_force, 0, 1, 0);
   PCFG_CHK(nd_rto_min_us,        0, 2000000, 50000);
   PCFG_CHK(standby,              0, 3, 1);   /* ON: see me_standby_down */
   PCFG_CHK(quick_return,         0, 1, 1);
   PCFG_CHK(me_boot,              0, 1, 1);
   PCFG_CHK(osd_wireless,         0, 1, 1);
   PCFG_CHK(fast_link,            0, 1, 0);
   PCFG_CHK(net_session_fps_x100, PCFG_SESSION_FPS_MIN, PCFG_SESSION_FPS_MAX,
            PCFG_SESSION_FPS_DEF);
   PCFG_CHK(net_session_fps_snap, 0, 1, 1);
#undef PCFG_CHK

   /* The strings are the other half of the story: the field's corruption put
    * a room code's first four bytes into an int and left "07" in `group`, so
    * a short/unterminated `group` is the same event seen from the other
    * side.  `nick` and `last_rom` are only length-checked. */
   g_pcfg.group[sizeof(g_pcfg.group) - 1]     = '\0';
   g_pcfg.nick[sizeof(g_pcfg.nick) - 1]       = '\0';
   g_pcfg.last_rom[sizeof(g_pcfg.last_rom) - 1] = '\0';
   /* Bindings: same evidence rule.  The load path only ever stores legal,
    * duplicate-free tables, so a repair here means memory went wrong. */
   {
      int fixed = ctl_repair(&g_pcfg.controls, NULL, NULL);
      if (fixed)
      {
         FE_EVT_ONLY(fixed);
         fe_evt("config_corrupt when=%s field=controls repaired=%d", when,
                fixed);
         bad++;
      }
   }
   if (g_pcfg.group[0] && strlen(g_pcfg.group) < 5)
   {
      fe_evt("config_corrupt when=%s field=group value=\"%s\" "
             "-> GPSP07 (too short for a room code)", when, g_pcfg.group);
      strcpy(g_pcfg.group, "GPSP07");
      bad++;
   }
   if (bad)
      fe_evt("config_corrupt when=%s fields=%d — MEMORY was wrong, not the "
             "file; suspect a stale object or an overrun", when, bad);
   return bad;
}

int pcfg_remember_rom(const char *name)
{
   if (!cfg_path[0] || !name || !name[0] ||
       strlen(name) >= sizeof(g_pcfg.last_rom))
      return -1;
   if (strcmp(g_pcfg.last_rom, name) == 0)
      return 0;
   /* Settings are already saved when their menu closes. Rewriting every
    * setting here did 36 complete INI read/truncate/write/close cycles
    * before the ROM loader could even start.  One key, one atomic save. */
   {
      fe_ini_doc doc;
      int rc;
      if (pcfg_doc_begin(&doc, "last_rom") != 0)
         return -1;
      rc = fe_ini_set(cfg_path, "last_rom", name);
      if (pcfg_doc_end(&doc, "last_rom") != 0 || rc != 0)
         return -1;
   }
   snprintf(g_pcfg.last_rom, sizeof(g_pcfg.last_rom), "%s", name);
   return 0;
}

/* gb_rtc_utc_since: this console's LOCAL time when a release that stamps
 * GB/GBC clock saves in UTC first booted a GB/GBC game here.  Written once
 * and never moved: every save an older release wrote on this console is
 * stamped at or before it (fe_host.c gb_rtc_from_legacy).  0 = no clock
 * reading. */
long pcfg_gb_rtc_utc_since(long now_local)
{
   long since;
   if (!cfg_path[0])
      return now_local > 0 ? now_local : 0;
   since = fe_ini_get_int(cfg_path, "gb_rtc_utc_since", 0);
   if (since > 0 || now_local <= 0)
      return since > 0 ? since : 0;
   {
      fe_ini_doc doc;
      int rc;
      /* Not stored: still "now" for this boot, so every save already on
       * the card is read as the old releases read it, and asked again at
       * the next boot. */
      if (pcfg_doc_begin(&doc, "gb_rtc_utc_since") != 0)
         return now_local;
      rc = fe_ini_set_int(cfg_path, "gb_rtc_utc_since", now_local);
      if (pcfg_doc_end(&doc, "gb_rtc_utc_since") != 0 || rc != 0)
         return now_local;
   }
   fe_evt("gb_rtc_utc_since set=%ld", now_local);
   return now_local;
}

int pcfg_remember_console(int console)
{
   if (console < FE_CONSOLE_GBA || console >= FE_CONSOLE_COUNT)
      return -1;
   g_pcfg.console = console;
   /* The browser's console switch is the settings context: the next
    * Settings screen edits THIS console's display profile. */
   pcfg_display_select(console);
   /* One key, for the reason pcfg_remember_rom gives: pcfg_save() is ~37
    * whole-file INI rewrites, which every TRIANGLE press used to pay. */
   if (!cfg_path[0])
      return -1;
   {
      fe_ini_doc doc;
      int rc;
      if (pcfg_doc_begin(&doc, "console") != 0)
         return -1;
      rc = fe_ini_set_int(cfg_path, "console", console);
      if (pcfg_doc_end(&doc, "console") != 0 || rc != 0)
         return -1;
   }
   return 0;
}

void pcfg_save(void)
{
   fe_ini_doc doc;
   if (!cfg_path[0])
      return;
   pcfg_validate("save");
   pcfg_display_commit();
#ifdef VITA
   ui_prefs_save();
#endif
#ifdef VITA
   if (g_pgame.on)
      (void)pcfg_game_save();
#endif
   /* ONE read, ONE atomic write: every fe_ini_set below edits `doc`. */
   if (pcfg_doc_begin(&doc, "save") != 0)
      return;
   /* Legacy keys: what a pre-profile build reads -- GBA's look for it. */
   fe_ini_set_int(cfg_path, "scale", g_pdisp[FE_CONSOLE_GBA].scale);
   fe_ini_set_int(cfg_path, "profile", g_pcfg.profile);
   /* PCFG_PSP_KEY: a key that configures PSP HARDWARE -- the Media Engine,
    * the GE's staging placement and deferred sync, standby's engine
    * teardown -- or exists for a downgrade to PSP 3.0.  The Vita reads them
    * if a file carried over from a PSP has them (harmless: nothing there
    * consults them) and never writes them, so its config.ini lists only
    * what it can act on.  A key already in the file is left as it is. */
#ifdef VITA
#define PCFG_PSP_KEY(stmt) do { } while (0)
#else
#define PCFG_PSP_KEY(stmt) do { stmt; } while (0)
#endif
   PCFG_PSP_KEY(fe_ini_set_int(cfg_path, "me_mode", g_pcfg.me_mode));
   /* A write-only mirror of the A/B pair for 3.0 (downgrade) -- this build
    * never reads it while bind_a/bind_b are in the file, and a 1 here always
    * comes with both (ctl_legacy_swap).  0 for a player who never remapped,
    * so their file stays byte-identical to 3.0's. */
   PCFG_PSP_KEY(fe_ini_set_int(cfg_path, "btn_swap",
                               ctl_legacy_swap(&g_pcfg.controls)));
   fe_ini_set_int(cfg_path, "filter", g_pdisp[FE_CONSOLE_GBA].filter);
   fe_ini_set_int(cfg_path, "ff_mult_x10", g_pcfg.ff_mult_x10);
   fe_ini_set_int(cfg_path, "ff_hold", g_pcfg.ff_hold);
   fe_ini_set_int(cfg_path, "frameskip_sparse", g_pcfg.frameskip_sparse);
   fe_ini_set_int(cfg_path, "ff_smooth", g_pcfg.ff_smooth);
   fe_ini_set_int(cfg_path, "ff_audio", g_pcfg.ff_audio);
   fe_ini_set_int(cfg_path, "theme", g_pcfg.theme);
   fe_ini_set_int(cfg_path, "ui_shell", g_pcfg.ui_shell);
#ifdef VITA
   fe_ini_set_int(cfg_path, "ui_home", g_pcfg.ui_home);
   fe_ini_set_int(cfg_path, "previews", g_pcfg.previews);
   fe_ini_set_int(cfg_path, "full_speed", g_pcfg.full_speed);
   {
      /* Written once someone changes it: older files stay byte-identical. */
      char was[8];
      if (g_pcfg.lib_sort || fe_ini_get(cfg_path, "lib_sort", was, sizeof(was)))
         fe_ini_set_int(cfg_path, "lib_sort", g_pcfg.lib_sort);
   }
   {
      char was[8];
      if (g_pcfg.lib_names || fe_ini_get(cfg_path, "lib_names", was, sizeof(was)))
         fe_ini_set_int(cfg_path, "lib_names", g_pcfg.lib_names);
   }
   /* ab_buttons: only once chosen, so "as the Vita says" stays no key. */
   if (g_pcfg.ab_buttons >= 0)
      fe_ini_set_int(cfg_path, "ab_buttons", g_pcfg.ab_buttons);
   fe_ini_set_int(cfg_path, "stick_rewind", g_pcfg.stick_rewind);
   if (!g_pcfg.tap_menu || fe_ini_get_int(cfg_path, "tap_menu", 1) == 0)
      fe_ini_set_int(cfg_path, "tap_menu", g_pcfg.tap_menu);
   if (!g_pcfg.gb_printer || fe_ini_get_int(cfg_path, "gb_printer", 1) == 0)
      fe_ini_set_int(cfg_path, "gb_printer", g_pcfg.gb_printer);
   /* only once chosen: a player who never turns it on keeps the same file */
   if (g_pcfg.rear_touch || fe_ini_get_int(cfg_path, "rear_touch", 0))
      fe_ini_set_int(cfg_path, "rear_touch", g_pcfg.rear_touch);
   if (!g_pcfg.update_check || fe_ini_get_int(cfg_path, "update_check", 1) == 0)
      fe_ini_set_int(cfg_path, "update_check", g_pcfg.update_check);
   if (!g_pcfg.steady_pacing || fe_ini_get_int(cfg_path, "steady_pacing", 1) == 0)
      fe_ini_set_int(cfg_path, "steady_pacing", g_pcfg.steady_pacing);
   if (!g_pcfg.smooth_handoff || fe_ini_get_int(cfg_path, "smooth_handoff", 1) == 0)
      fe_ini_set_int(cfg_path, "smooth_handoff", g_pcfg.smooth_handoff);
   /* "off" once chosen; "auto" is written only to undo it (no new key in
    * every config file) */
   {
      char c4[16];
      if (g_pcfg.core4_off)
         fe_ini_set(cfg_path, "core4", "off");
      else if (fe_ini_get(cfg_path, "core4", c4, sizeof(c4)))
         fe_ini_set(cfg_path, "core4", "auto");
   }
   /* only once chosen: "the console's default" stays no key */
   if (g_pcfg.quick_response >= 0)
      fe_ini_set_int(cfg_path, "quick_response", g_pcfg.quick_response);
   if (g_pcfg.gb_core || fe_ini_get_int(cfg_path, "gb_core", 0))
      fe_ini_set_int(cfg_path, "gb_core", g_pcfg.gb_core);
   if (g_pcfg.nes_wide || fe_ini_get_int(cfg_path, "nes_wide", 0))
      fe_ini_set_int(cfg_path, "nes_wide", g_pcfg.nes_wide);
   if (!g_pcfg.nes_pal_smooth || fe_ini_get_int(cfg_path, "nes_pal_smooth", 1) == 0)
      fe_ini_set_int(cfg_path, "nes_pal_smooth", g_pcfg.nes_pal_smooth);
   if (!g_pcfg.ws_blend)
      fe_ini_set_int(cfg_path, "ws_blend", 0);
   else if (fe_ini_get_int(cfg_path, "ws_blend", -1) == 0)
      fe_ini_set_int(cfg_path, "ws_blend", 1);
#endif
   PCFG_PSP_KEY(fe_ini_set_int(cfg_path, "me_dirty", g_pcfg.me_dirty));
   fe_ini_set_int(cfg_path, "show_fps", g_pcfg.show_fps);
#ifdef REWIND
   fe_ini_set_int(cfg_path, "rewind", g_pcfg.rewind);
   fe_ini_set_int(cfg_path, "rewind_mb", g_pcfg.rewind_mb);
#endif
   {
      /* The kill switch is not a menu setting: written only when it is
       * already in the file (or off), so nobody's config.ini changes. */
      char rv[16];
      if (!g_pcfg.rtc_realtime ||
          fe_ini_get(cfg_path, "rtc_realtime", rv, sizeof(rv)))
         fe_ini_set_int(cfg_path, "rtc_realtime", g_pcfg.rtc_realtime);
      /* Written only once changed (or already in the file): a player who
       * never touches the stick keeps the config.ini 3.5.0 wrote. */
      char sv[24];
#ifdef VITA
      if (g_pcfg.stick != CTL_STICK_MOVE ||
          fe_ini_get(cfg_path, "stick", sv, sizeof(sv)))
         fe_ini_set(cfg_path, "stick", ctl_stick_name(g_pcfg.stick));
#else
      if (g_pcfg.stick != CTL_STICK_OFF ||
          fe_ini_get(cfg_path, "stick", sv, sizeof(sv)))
         fe_ini_set(cfg_path, "stick", ctl_stick_name(g_pcfg.stick));
#endif
      if (g_pcfg.stick_warned ||
          fe_ini_get(cfg_path, "stick_warned", sv, sizeof(sv)))
         fe_ini_set_int(cfg_path, "stick_warned", g_pcfg.stick_warned);
   }
   fe_ini_set_int(cfg_path, "gbc_color_correction",
                  g_pcfg.gbc_color_correction);
   fe_ini_set_int(cfg_path, "gb_palette",
                  g_pdisp[FE_CONSOLE_GB].gb_palette);
   fe_ini_set_int(cfg_path, "gb_colours", 2);   /* see pcfg_load_doc */
   fe_ini_set_int(cfg_path, "bench_mode", g_pcfg.bench_mode);
   fe_ini_set_int(cfg_path, "net_frameskip", g_pcfg.net_frameskip);
   fe_ini_set_int(cfg_path, "net_tx_thread", g_pcfg.net_tx_thread);
   fe_ini_set_int(cfg_path, "log_thread", g_pcfg.log_thread);
   fe_ini_set_int(cfg_path, "sram_thread", g_pcfg.sram_thread);
   fe_ini_set_int(cfg_path, "net_pace_match", g_pcfg.net_pace_match);
   {
      /* Written back as a decimal so the file keeps reading the way the user
       * typed it; pcfg_fps_x100 round-trips this exactly. */
      char fps[16];
      snprintf(fps, sizeof(fps), "%d.%02d",
               g_pcfg.net_session_fps_x100 / 100,
               g_pcfg.net_session_fps_x100 % 100);
      fe_ini_set(cfg_path, "net_session_fps", fps);
   }
   fe_ini_set_int(cfg_path, "net_session_fps_snap", g_pcfg.net_session_fps_snap);
   fe_ini_set_int(cfg_path, "core_phase", g_pcfg.core_phase);
   PCFG_PSP_KEY(fe_ini_set_int(cfg_path, "blit_mode", g_pcfg.blit_mode));
   PCFG_PSP_KEY(fe_ini_set_int(cfg_path, "gu_defer", g_pcfg.gu_defer));
   fe_ini_set_int(cfg_path, "rfu_rx_cap", g_pcfg.rfu_rx_cap);
   fe_ini_set_int(cfg_path, "rfu_pace_max_hold", g_pcfg.rfu_pace_max_hold);
   fe_ini_set_int(cfg_path, "net_session_fps_force",
                  g_pcfg.net_session_fps_force);
   fe_ini_set_int(cfg_path, "nd_rto_min_us", g_pcfg.nd_rto_min_us);
   PCFG_PSP_KEY(fe_ini_set_int(cfg_path, "standby", g_pcfg.standby));
   fe_ini_set_int(cfg_path, "quick_return", g_pcfg.quick_return);
   PCFG_PSP_KEY(fe_ini_set_int(cfg_path, "me_boot", g_pcfg.me_boot));
   fe_ini_set_int(cfg_path, "osd_wireless", g_pcfg.osd_wireless);
   fe_ini_set_int(cfg_path, "fast_link", g_pcfg.fast_link);
   fe_ini_set(cfg_path, "group", g_pcfg.group);
   fe_ini_set(cfg_path, "nick", g_pcfg.nick);
#ifdef VITA
   fe_ini_set_int(cfg_path, "net_conn", g_pcfg.net_conn);
   fe_ini_set_int(cfg_path, "link_delay", g_pcfg.link_delay);
   fe_ini_set_int(cfg_path, "online_relay", g_pcfg.online_relay);
   fe_ini_set_int(cfg_path, "local_partner", g_pcfg.local_partner);
   fe_ini_set_int(cfg_path, "local_layout", g_pcfg.local_layout);
   fe_ini_set_int(cfg_path, "local_touch2", g_pcfg.local_touch2);
   if (g_pcfg.touch_keep || !g_pcfg.touch)
      fe_ini_set_int(cfg_path, "touch", g_pcfg.touch);
   fe_ini_set_int(cfg_path, "rewind", g_pcfg.rewind);
   fe_ini_set_int(cfg_path, "hints", g_pcfg.hints);
   if (!g_pcfg.chord_guard)
      fe_ini_set_int(cfg_path, "chord_guard", 0);
   if (g_pcfg.rewind_mb_keep)
      fe_ini_set_int(cfg_path, "rewind_mb", g_pcfg.rewind_mb);
   {
      int i;
      for (i = 0; i < PCFG_NET_ADDRS; i++)
      {
         char key[16];
         snprintf(key, sizeof(key), "net_addr%d", i + 1);
         /* An empty slot is written too once any address exists, so a
          * forgotten one does not come back from the file. */
         if (g_pcfg.net_addr[i][0] || g_pcfg.net_addr[0][0])
            fe_ini_set(cfg_path, key, g_pcfg.net_addr[i]);
      }
   }
#endif
   fe_ini_set_int(cfg_path, "console", g_pcfg.console);
   if (g_pcfg.last_rom[0])
      fe_ini_set(cfg_path, "last_rom", g_pcfg.last_rom);
   /* Writes nothing for a player who never remapped (see ctl_map.keep). */
   ctl_save_ini(&g_pcfg.controls, cfg_path);
   {
      int c;
      for (c = 0; c < FE_CONSOLE_COUNT; c++)
         pdisp_write(c);
   }
   {
      int rc = pcfg_doc_end(&doc, "save");
      FE_EVT_ONLY(rc);
      fe_evt("config_saved scale=%d filter=%d ff_mult_x10=%d ff_hold=%d "
             "rc=%d bytes=%u", g_pcfg.scale, g_pcfg.filter,
             g_pcfg.ff_mult_x10, g_pcfg.ff_hold, rc, (unsigned)doc.len);
   }
}

#ifdef VITA
const int pcfg_rewind_steps[PCFG_REWIND_STEPS] = { 0, 30, 60, 180, 300 };

void pcfg_net_addr_push(const char *addr)
{
   char keep[PCFG_NET_ADDRS][24];
   int i, n = 0;
   if (!addr || !addr[0])
      return;
   memset(keep, 0, sizeof(keep));
   snprintf(keep[n++], sizeof(keep[0]), "%s", addr);
   for (i = 0; i < PCFG_NET_ADDRS && n < PCFG_NET_ADDRS; i++)
      if (g_pcfg.net_addr[i][0] && strcmp(g_pcfg.net_addr[i], keep[0]) != 0)
         snprintf(keep[n++], sizeof(keep[0]), "%s", g_pcfg.net_addr[i]);
   memcpy(g_pcfg.net_addr, keep, sizeof(keep));
}
#endif

/* ---- PER-CONSOLE DISPLAY PROFILES (see config_psp.h) ---------------------
 *
 * Kept in this file because the profiles ARE config: same INI, same
 * validation, same host tests (tools/test_rom_selection.c links config_psp.c
 * with only fe_util.c, so nothing here may reach the video layer). */

pcfg_display g_pdisp[FE_CONSOLE_COUNT];
static int g_pdisp_live = FE_CONSOLE_GBA;

static const char *const pdisp_tag_lc[FE_CONSOLE_COUNT] = { "gba", "gb", "gbc", "snes", "nes", "ws", "md", "sms", "gg", "sg", "scd" };

const char *pcfg_console_tag(int console)
{
   static const char *const tag[FE_CONSOLE_COUNT] = { "GBA", "GB", "GBC", "SNES", "NES", "WS", "MD", "SMS", "GG", "SG", "SCD" };
   return (console >= 0 && console < FE_CONSOLE_COUNT) ? tag[console] : "GBA";
}

const char *pcfg_ambient_name(int mode)
{
   switch (mode)
   {
   case PCFG_AMB_ART:      return "art";
   case PCFG_AMB_ART_GAME: return "art, else game";
   default:                return "off";
   }
}

/* Same bounds pcfg_load applies to the legacy keys. */
static void pdisp_clamp(pcfg_display *d)
{
   if (d->scale < 0 || d->scale >= VID_SCALE_MODES)
      d->scale = PCFG_SCALE_BAD;
   d->filter = pcfg_filter_clamp(d->filter);
   if (d->ambient < 0 || d->ambient >= PCFG_AMB_MODES)
      d->ambient = PCFG_AMBIENT_DEF;
   if (d->gb_palette < 0 || d->gb_palette >= GBCORE_PALETTE_COUNT)
      d->gb_palette = GBCORE_PALETTE_GBC_AUTO;
#ifdef VITA
   /* the LCD grid and scanlines are not filters any more (migrated before
    * this: pdisp_migrate_filter) */
   if (d->filter == VID_FILTER_LCD || d->filter == VID_FILTER_SCANLINES)
      d->filter = VID_FILTER_SHARP;
   {
      /* a console's profile, or a game's own (pcfg_game: its console) */
      int c = d >= g_pdisp && d < g_pdisp + FE_CONSOLE_COUNT
            ? (int)(d - g_pdisp) : g_pgame.console;
      d->sgb_border = c == FE_CONSOLE_GB && d->sgb_border ? 1 : 0;
      if (d->quality < 0 || d->quality >= PCFG_QUALITY_MODES)
         d->quality = PCFG_QUALITY_AUTO;
      if (d->quality >= PCFG_QUALITY_2X &&
          d->filter != VID_FILTER_XBRZ && d->filter != VID_FILTER_SCALE)
         d->filter = VID_FILTER_XBRZ;
      if (d->color < 0 || d->color >= pcfg_color_modes(c))
         d->color = 0;
      if (d->ghost < 0 || d->ghost > 10 || !pcfg_ghost_modes(c))
         d->ghost = PCFG_GHOST_DEF;
      if (d->scan < 0 || d->scan > 10)
         d->scan = PCFG_SCAN_DEF;
      if (d->grid < 0 || d->grid > 10)
         d->grid = PCFG_GRID_DEF;
      if (d->crt < 0 || d->crt > 10)
         d->crt = PCFG_CRT_DEF;
      if (d->curve < 0 || d->curve > 10)
         d->curve = PCFG_CURVE_DEF;
      if (d->glow < 0 || d->glow > 10)
         d->glow = PCFG_GLOW_DEF;
      if (d->wide < 0 || d->wide >= pcfg_wide_modes(c))
         d->wide = 0;
      if (d->wide_fill < 0 || d->wide_fill > 2)
         d->wide_fill = PCFG_WIDE_FILL_DEF;
   }
#endif
}

#ifdef VITA
const char *pcfg_quality_name(int quality)
{
   return quality == PCFG_QUALITY_ORIGINAL ? "Original"
        : quality == PCFG_QUALITY_2X ? "Enhanced 2x"
        : quality == PCFG_QUALITY_3X ? "Enhanced 3x"
        : quality == PCFG_QUALITY_4X ? "Enhanced 4x"
        : quality == PCFG_QUALITY_MMPX ? "MMPX 2x" : "Auto";
}

int pcfg_wide_modes(int console)
{
   return console == FE_CONSOLE_GBA ? 4 : 0;
}

const char *pcfg_wide_name(int wide)
{
   return wide == 3 ? "On + any game" : wide == 2 ? "On + 3D tracks"
        : wide == 1 ? "On" : "Off";
}

const char *pcfg_wide_fill_name(int fill)
{
   return fill == 2 ? "Stretch" : fill == 1 ? "Soft edges" : "Bars";
}

int pcfg_color_modes(int console)
{
   return console == FE_CONSOLE_GBA ? 3
        : console == FE_CONSOLE_GBC || console == FE_CONSOLE_WSWAN ||
          console == FE_CONSOLE_NES ? 2 : 0;
}

int pcfg_ghost_modes(int console)
{
   return console == FE_CONSOLE_GBA || console == FE_CONSOLE_GB ||
          console == FE_CONSOLE_GBC || console == FE_CONSOLE_WSWAN ? 1 : 0;
}

const char *pcfg_color_name(int console, int color)
{
   if (console == FE_CONSOLE_GBA)
      return color == 2 ? "GBA screen, dark"
           : color == 1 ? "GBA screen" : "vivid";
   if (console == FE_CONSOLE_GBC)
      return color ? "GBC screen" : "vivid";
   if (console == FE_CONSOLE_WSWAN)
      return color ? "WonderSwan screen" : "vivid";
   if (console == FE_CONSOLE_NES)
      return color ? "NTSC TV" : "vivid";
   return "none";
}
#endif

static int pdisp_key(char *out, size_t sz, const char *what, int console)
{
   int n = snprintf(out, sz, "%s_%s", what, pdisp_tag_lc[console]);
   return n > 0 && (size_t)n < sz;
}

static long pdisp_get(const char *what, int console, long def)
{
   char key[24];
   return pdisp_key(key, sizeof(key), what, console)
      ? fe_ini_get_int(cfg_path, key, def) : def;
}

static int pdisp_set(const char *what, int console, long v)
{
   char key[24];
   return pdisp_key(key, sizeof(key), what, console)
      ? fe_ini_set_int(cfg_path, key, v) : -1;
}

#ifdef VITA
static int pdisp_seed(const char *what, int console, long value)
{
   char key[24], existing[24];
   if (!pdisp_key(key, sizeof(key), what, console))
      return -1;
   return fe_ini_get(cfg_path, key, existing, sizeof(existing))
      ? 0 : pdisp_set(what, console, value);
}
#endif

#ifdef VITA
/* The colour choice a console starts with.  GBA: the GBA screen (1).  The
 * raw colours of a GBA game were made for a dim, washed-out reflective
 * screen; on the Vita's saturated OLED, and on the LCD that is brighter
 * than a GBA ever was, they are garish and glaring (docs/LOOKS.md for how
 * the choice was made).  The others start vivid, as the core draws them:
 * the GBC's own correction is a hidden key that already defaults on (it is
 * the default of the GBC branch of pdisp_load, not this). */
static int pcfg_color_default(int console)
{
   return console == FE_CONSOLE_GBA ? 1 : 0;
}

/* A `filter` of LCD grid (3) or scanlines (6) -- they were filters, with
 * one global strength in vita.ini -- becomes sharp bilinear (what drew
 * under them) plus that look at that strength; a scan_ / grid_ key that is
 * present wins.  Absent keys read -1 here. */
static void pdisp_migrate_filter(pcfg_display *d)
{
   const int lvl = g_pcfg_legacy_grid < 1 || g_pcfg_legacy_grid > 10
                 ? 5 : g_pcfg_legacy_grid;
   if (d->scan < 0)
      d->scan = d->filter == VID_FILTER_SCANLINES ? lvl : PCFG_SCAN_DEF;
   if (d->grid < 0)
      d->grid = d->filter == VID_FILTER_LCD ? lvl : PCFG_GRID_DEF;
   if (d->filter == VID_FILTER_LCD || d->filter == VID_FILTER_SCANLINES)
      d->filter = VID_FILTER_SHARP;
}

/* Ambient glow strength from the 1.x three-way row: off stays off, art and
 * "art, else game" become the default strength; `ambient` is from now on
 * the source (a hidden preference) and never "off". */
static void pdisp_migrate_glow(pcfg_display *d)
{
   if (d->glow < 0)
      d->glow = d->ambient == PCFG_AMB_OFF ? 0 : PCFG_GLOW_DEF;
   if (d->ambient == PCFG_AMB_OFF)
      d->ambient = PCFG_AMB_ART_GAME;
}
#endif

/* MIGRATION lives in the defaults: each absent key falls back to the legacy
 * value pcfg_load has already read and clamped, independently, so a
 * hand-edited file that names only `scale_gb` keeps everything else.
 * Nothing is written here -- the first save writes the new keys. */
static void pdisp_load(void)
{
   int c, migrated = 0;
   for (c = 0; c < FE_CONSOLE_COUNT; c++)
   {
      pcfg_display *d = &g_pdisp[c];
      char key[24], val[16];
      if (pdisp_key(key, sizeof(key), "scale", c) &&
          !fe_ini_get(cfg_path, key, val, sizeof(val)))
         migrated++;
      d->scale   = (int)pdisp_get("scale", c, g_pcfg.scale);
      d->filter  = (int)pdisp_get("filter", c, g_pcfg.filter);
      d->ambient = (int)pdisp_get("ambient", c, PCFG_AMBIENT_DEF);
      /* GBA has no DMG palette; its slot just carries the legacy value. */
      d->gb_palette = c == FE_CONSOLE_GBA ? g_pcfg.gb_palette
                    : gbpal_load((int)pdisp_get("gb_palette", c,
                                                g_pcfg.gb_palette));
#ifdef VITA
      {
         char key[24], value[24];
         int legacy = fe_ini_get(cfg_path, "scale", value, sizeof(value)) ||
                      fe_ini_get(cfg_path, "filter", value, sizeof(value));
         if (pdisp_key(key, sizeof(key), "scale", c))
            legacy |= fe_ini_get(cfg_path, key, value, sizeof(value));
         if (pdisp_key(key, sizeof(key), "filter", c))
            legacy |= fe_ini_get(cfg_path, key, value, sizeof(value));
         /* 1.4: Auto for every install (the governed xBRZ ladder,
          * look_glue.h); it was Original on a fresh one and Auto on an
          * upgraded one -- two looks for one version */
         (void)legacy;
         d->quality = (int)pdisp_get("quality", c, PCFG_QUALITY_AUTO);
      }
      /* The GBC's correction was a hidden key before it was a row. */
      d->color = c == FE_CONSOLE_GB ? 0
               : (int)pdisp_get("color", c, c == FE_CONSOLE_GBC
                                            ? g_pcfg.gbc_color_correction
                                            : pcfg_color_default(c));
      /* LCD ghosting 0..10 (was blend 0/1: on is 5, half and half) */
      d->ghost = (int)pdisp_get("ghost", c,
                                pdisp_get("blend", c, 0) ? 5 : PCFG_GHOST_DEF);
      /* Scanlines, LCD grid, Ambient glow 0..10; the 1.x forms migrate */
      d->scan = (int)pdisp_get("scan", c, -1);
      d->grid = (int)pdisp_get("grid", c, -1);
      d->crt = (int)pdisp_get("crt", c, PCFG_CRT_DEF);
      d->curve = (int)pdisp_get("curve", c, PCFG_CURVE_DEF);
      pdisp_migrate_filter(d);
      d->glow = (int)pdisp_get("glow", c, -1);
      pdisp_migrate_glow(d);
      d->wide = c == FE_CONSOLE_GBA
              ? (int)pdisp_get("wide", c, PCFG_WIDE_DEF) : 0;
      d->wide_fill = c == FE_CONSOLE_GBA
              ? (int)pdisp_get("wide_fill", c, PCFG_WIDE_FILL_DEF)
              : PCFG_WIDE_FILL_DEF;
      d->sgb_border = c == FE_CONSOLE_GB
              ? (pdisp_get("sgb_border", c, 1) ? 1 : 0) : 0;
#endif
      pdisp_clamp(d);
   }
#ifdef VITA
   g_pcfg.gbc_color_correction = g_pdisp[FE_CONSOLE_GBC].color ? 1 : 0;
#endif
   pcfg_display_select(g_pcfg.console);
   fe_log("display profiles (scale/filter/ambient/palette): gba=%d/%d/%d "
          "gb=%d/%d/%d/%d gbc=%d/%d/%d/%d migrated=%d live=%s",
          g_pdisp[0].scale, g_pdisp[0].filter, g_pdisp[0].ambient,
          g_pdisp[1].scale, g_pdisp[1].filter, g_pdisp[1].ambient,
          g_pdisp[1].gb_palette, g_pdisp[2].scale, g_pdisp[2].filter,
          g_pdisp[2].ambient, g_pdisp[2].gb_palette, migrated,
          pcfg_console_tag(g_pdisp_live));
}

#ifdef VITA
pcfg_game g_pgame;
/* The profile the live console's settings are read from and written to: the
 * running game's own when it has one, else the console's. */
static pcfg_display *pdisp_target(int console)
{
   if (g_pgame.on && g_pgame.override && console == g_pgame.console)
      return &g_pgame.disp;
   return &g_pdisp[console];
}
#else
#define pdisp_target(c) (&g_pdisp[(c)])
#endif

void pcfg_display_select(int console)
{
   const pcfg_display *d;
   if (console < 0 || console >= FE_CONSOLE_COUNT)
      console = FE_CONSOLE_GBA;
   g_pdisp_live = console;
   d = pdisp_target(console);
   g_pcfg.scale      = d->scale;
   g_pcfg.filter     = d->filter;
   g_pcfg.ambient    = d->ambient;
   g_pcfg.gb_palette = d->gb_palette;
#ifdef VITA
   g_pcfg.color      = d->color;
   g_pcfg.quality    = d->quality;
   g_pcfg.ghost      = d->ghost;
   g_pcfg.scan       = d->scan;
   g_pcfg.grid       = d->grid;
   g_pcfg.crt        = d->crt;
   g_pcfg.curve      = d->curve;
   g_pcfg.glow       = d->glow;
   g_pcfg.wide       = d->wide;
   g_pcfg.wide_fill  = d->wide_fill;
   g_pcfg.sgb_border = d->sgb_border;
#endif
}

void pcfg_display_commit(void)
{
   pcfg_display *d = pdisp_target(g_pdisp_live);
   d->scale      = g_pcfg.scale;
   d->filter     = g_pcfg.filter;
   d->ambient    = g_pcfg.ambient;
   d->gb_palette = g_pcfg.gb_palette;
#ifdef VITA
   d->color      = g_pcfg.color;
   d->quality    = g_pcfg.quality;
   d->ghost      = g_pcfg.ghost;
   d->scan       = g_pcfg.scan;
   d->grid       = g_pcfg.grid;
   d->crt        = g_pcfg.crt;
   d->curve      = g_pcfg.curve;
   d->glow       = g_pcfg.glow;
   d->wide       = g_pcfg.wide;
   d->wide_fill  = g_pcfg.wide_fill;
   d->sgb_border = g_pcfg.sgb_border;
#endif
   pdisp_clamp(d);
#ifdef VITA
   /* the boot of a GBC game reads the old key (main_vita.c) */
   g_pcfg.gbc_color_correction = g_pdisp[FE_CONSOLE_GBC].color ? 1 : 0;
#endif
}

int pcfg_display_console(void)
{
   return g_pdisp_live;
}

static int pdisp_write(int c)
{
   const pcfg_display *d = &g_pdisp[c];
   int rc = 0;
   rc |= pdisp_set("scale", c, d->scale);
   rc |= pdisp_set("filter", c, d->filter);
#ifdef VITA
   /* ambient_<c> stays what a 1.x build reads: 0 = off, else the source */
   rc |= pdisp_set("ambient", c, d->glow ? d->ambient : PCFG_AMB_OFF);
   rc |= pdisp_set("glow", c, d->glow);
   rc |= pdisp_set("scan", c, d->scan);
   rc |= pdisp_set("grid", c, d->grid);
   rc |= pdisp_set("crt", c, d->crt);
   rc |= pdisp_set("curve", c, d->curve);
#else
   rc |= pdisp_set("ambient", c, d->ambient);
#endif
   if (c != FE_CONSOLE_GBA)
   {
      rc |= pdisp_set("gb_palette", c, d->gb_palette);
      rc |= fe_ini_set_int(cfg_path, "gb_colours", 2);   /* pcfg_load_doc */
   }
#ifdef VITA
   rc |= pdisp_set("quality", c, d->quality);
   if (c != FE_CONSOLE_GB)
      rc |= pdisp_set("color", c, d->color);
   rc |= pdisp_set("ghost", c, d->ghost);
   rc |= pdisp_set("blend", c, d->ghost ? 1 : 0);   /* what a 1.x build reads */
   if (c == FE_CONSOLE_GBA)
   {
      rc |= pdisp_set("wide", c, d->wide);
      rc |= pdisp_set("wide_fill", c, d->wide_fill);
   }
   if (c == FE_CONSOLE_GB)
   {
      /* written once someone turns it off: older files stay as they were */
      char key[24], was[8];
      if (!d->sgb_border ||
          (pdisp_key(key, sizeof(key), "sgb_border", c) &&
           fe_ini_get(cfg_path, key, was, sizeof(was))))
         rc |= pdisp_set("sgb_border", c, d->sgb_border);
   }
#endif
   return rc ? -1 : 0;
}

int pcfg_display_save(void)
{
   int rc;
   fe_ini_doc doc;
   if (!cfg_path[0])
      return -1;
   pcfg_display_commit();
#ifdef VITA
   if (pdisp_target(g_pdisp_live) == &g_pgame.disp)
      return pcfg_game_save();       /* the game's own look: its file only */
#endif
   if (pcfg_doc_begin(&doc, "display") != 0)
      return -1;
   rc = pdisp_write(g_pdisp_live);
#ifdef VITA
   {
      int c;
      /* Freeze absent profiles before writing legacy mirrors. Never replace
       * another console's existing keys during this sparse save. */
      for (c = 0; c < FE_CONSOLE_COUNT; c++)
      {
         rc |= pdisp_seed("quality", c, g_pdisp[c].quality);
         rc |= pdisp_seed("scale", c, g_pdisp[c].scale);
         rc |= pdisp_seed("filter", c, g_pdisp[c].filter);
      }
   }
#endif
   /* Keep the legacy mirror honest (see pcfg_save). */
   if (g_pdisp_live == FE_CONSOLE_GBA)
   {
      rc |= fe_ini_set_int(cfg_path, "scale", g_pdisp[FE_CONSOLE_GBA].scale);
      rc |= fe_ini_set_int(cfg_path, "filter",
                           g_pdisp[FE_CONSOLE_GBA].filter);
   }
   rc |= pcfg_doc_end(&doc, "display");
   fe_evt("config_saved display=%s scale=%d filter=%d ambient=%d rc=%d",
          pcfg_console_tag(g_pdisp_live), g_pcfg.scale, g_pcfg.filter,
          g_pcfg.ambient, rc);
   return rc ? -1 : 0;
}

#ifdef VITA
/* ---- PER-GAME SETTINGS (config_psp.h) ------------------------------------- */

#define PGAME_DISP_KEYS 15
static const char *const pgame_disp_keys[PGAME_DISP_KEYS] = {
   "scale", "filter", "ambient", "gb_palette", "quality", "color", "ghost",
   "wide", "wide_fill", "sgb_border", "scan", "grid", "glow", "crt",
   "curve" };

static int *pgame_disp_field(pcfg_display *d, int i)
{
   switch (i)
   {
      case 0: return &d->scale;
      case 1: return &d->filter;
      case 2: return &d->ambient;
      case 3: return &d->gb_palette;
      case 4: return &d->quality;
      case 5: return &d->color;
      case 6: return &d->ghost;
      case 7: return &d->wide;
      case 8: return &d->wide_fill;
      case 9: return &d->sgb_border;
      case 10: return &d->scan;
      case 11: return &d->grid;
      case 12: return &d->glow;
      case 13: return &d->crt;
      default: return &d->curve;
   }
}

const char *pcfg_sensor_mode_name(int m)
{
   return m == PCFG_SENSOR_STICK ? "right stick" : "tilt the Vita";
}

const char *pcfg_sens_name(int s)
{
   return s == PCFG_SENS_LOW ? "low" : s == PCFG_SENS_HIGH ? "high" : "normal";
}

const char *pcfg_save_type_name(int t)
{
   static const char *const n[PCFG_SAVE_MODES] = {
      "Auto", "SRAM", "Flash 64 KB", "Flash 128 KB", "EEPROM 512 B",
      "EEPROM 8 KB" };
   return t >= 0 && t < PCFG_SAVE_MODES ? n[t] : n[0];
}

const char *pcfg_rtc_mode_name(int m)
{
   return m == PCFG_RTC_ON ? "On" : m == PCFG_RTC_OFF ? "Off" : "Auto";
}

const char *pcfg_ws_rotation_name(int m)
{
   return m == PCFG_WS_ROT_HORIZONTAL ? "Horizontal"
        : m == PCFG_WS_ROT_VERTICAL ? "Vertical" : "Auto";
}

const char *pcfg_camera_name(int m)
{
   return m == PCFG_CAM_BACK ? "Back" : m == PCFG_CAM_FILE ? "Picture file" : "Front";
}

static void pgame_defaults(void)
{
   g_pgame.quick = -1;
   g_pgame.gb_core = -1;
   g_pgame.camera = PCFG_CAM_FRONT;
   g_pgame.rear = -1;
   g_pgame.nes_port2 = PCFG_PORT2_AUTO;
   g_pgame.ws_rotation = PCFG_WS_ROT_AUTO;
   g_pgame.ws_vplay = 0;
   g_pgame.ws_palette = 0;
   g_pgame.save_type = PCFG_SAVE_AUTO;
   g_pgame.rtc_mode = PCFG_RTC_AUTO;
   g_pgame.override = 0;
   g_pgame.sensor_mode = PCFG_SENSOR_MOTION;
   g_pgame.sensor_sens = PCFG_SENS_NORMAL;
   g_pgame.sensor_rev = 0;
   g_pgame.sunlight = PCFG_SUN_DEF;
   g_pgame.level_set = 0;
   g_pgame.level_right = g_pgame.level_down = 0;
}

static int pgame_clampi(long v, int lo, int hi, int def)
{
   return v < lo || v > hi ? def : (int)v;
}

/* What the file held at load (or last write): a save writes nothing when
 * nothing changed, and never creates a file for a game that only ever had
 * the defaults. */
static char pgame_written[512];

static void pgame_render(char *out, size_t cap)
{
   int i, n;
   n = snprintf(out, cap, "%d %d %d %d %d %d %d %d %d %d", g_pgame.save_type,
                g_pgame.rtc_mode, g_pgame.override,
                g_pgame.sensor_mode, g_pgame.sensor_sens, g_pgame.sensor_rev,
                g_pgame.sunlight, g_pgame.level_set, g_pgame.level_right,
                g_pgame.level_down);
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - (size_t)n, " q%d", g_pgame.quick);
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - (size_t)n, " g%d", g_pgame.gb_core);
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - (size_t)n, " c%d", g_pgame.camera);
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - (size_t)n, " r%d/p%d", g_pgame.rear,
                    g_pgame.nes_port2);
   if (n > 0 && (size_t)n < cap)
      n += snprintf(out + n, cap - (size_t)n, " ws%d/%d/%d", g_pgame.ws_rotation,
                    g_pgame.ws_vplay, g_pgame.ws_palette);
   for (i = 0; i < PGAME_DISP_KEYS && n > 0 && (size_t)n < cap; i++)
      n += snprintf(out + n, cap - (size_t)n, " %d",
                    g_pgame.override ? *pgame_disp_field(&g_pgame.disp, i) : 0);
}

void pcfg_game_begin(const char *path, int console)
{
   fe_ini_doc doc;
   int i, loaded;
   pcfg_game_end();
   memset(&g_pgame, 0, sizeof(g_pgame));
   pgame_defaults();
   if (console < 0 || console >= FE_CONSOLE_COUNT)
      console = FE_CONSOLE_GBA;
   g_pgame.console = console;
   snprintf(g_pgame.path, sizeof(g_pgame.path), "%s", path ? path : "");
   g_pgame.disp = g_pdisp[console];
   loaded = g_pgame.path[0] && fe_ini_doc_load(&doc, g_pgame.path) == 0 &&
            doc.existed;
   if (loaded)
   {
      g_pgame.override = fe_ini_doc_get_int(&doc, "override", 0) == 1;
      for (i = 0; i < PGAME_DISP_KEYS; i++)
         *pgame_disp_field(&g_pgame.disp, i) = (int)fe_ini_doc_get_int(
               &doc, pgame_disp_keys[i], *pgame_disp_field(&g_pgame.disp, i));
      /* a file written before the looks were rows: blend, a filter of LCD
       * grid / scanlines, the three-way ambient (pdisp_migrate_*) */
      {
         const long absent = -99;
         pcfg_display *gd = &g_pgame.disp;
         const long b = fe_ini_doc_get_int(&doc, "blend", absent);
         const int lvl = g_pcfg_legacy_grid < 1 || g_pcfg_legacy_grid > 10
                       ? 5 : g_pcfg_legacy_grid;
         if (fe_ini_doc_get_int(&doc, "ghost", absent) == absent && b != absent)
            gd->ghost = b ? 5 : 0;
         if (fe_ini_doc_get_int(&doc, "scan", absent) == absent &&
             gd->filter == VID_FILTER_SCANLINES)
            gd->scan = lvl;
         if (fe_ini_doc_get_int(&doc, "grid", absent) == absent &&
             gd->filter == VID_FILTER_LCD)
            gd->grid = lvl;
         if (fe_ini_doc_get_int(&doc, "glow", absent) == absent &&
             fe_ini_doc_get_int(&doc, "ambient", absent) != absent)
            gd->glow = gd->ambient == PCFG_AMB_OFF ? 0 : PCFG_GLOW_DEF;
         if (gd->ambient == PCFG_AMB_OFF)
            gd->ambient = PCFG_AMB_ART_GAME;
      }
      pdisp_clamp(&g_pgame.disp);
      g_pgame.sensor_mode = pgame_clampi(fe_ini_doc_get_int(&doc, "sensor_mode", 0),
                                         0, PCFG_SENSOR_MODES - 1, 0);
      g_pgame.sensor_sens = pgame_clampi(fe_ini_doc_get_int(&doc, "sensor_sens",
                                         PCFG_SENS_NORMAL), 0,
                                         PCFG_SENS_MODES - 1, PCFG_SENS_NORMAL);
      g_pgame.sensor_rev = fe_ini_doc_get_int(&doc, "sensor_reverse", 0) == 1;
      g_pgame.sunlight = pgame_clampi(fe_ini_doc_get_int(&doc, "sunlight",
                                      PCFG_SUN_DEF), 0, PCFG_SUN_CLOCK,
                                      PCFG_SUN_DEF);
      g_pgame.save_type = pgame_clampi(fe_ini_doc_get_int(&doc, "save_type", 0),
                                       0, PCFG_SAVE_MODES - 1, PCFG_SAVE_AUTO);
      g_pgame.rtc_mode = pgame_clampi(fe_ini_doc_get_int(&doc, "rtc", 0),
                                      0, PCFG_RTC_MODES - 1, PCFG_RTC_AUTO);
      g_pgame.level_set = fe_ini_doc_get_int(&doc, "level_set", 0) == 1;
      g_pgame.level_right = pgame_clampi(fe_ini_doc_get_int(&doc, "level_right", 0),
                                         -2000, 2000, 0);
      g_pgame.level_down = pgame_clampi(fe_ini_doc_get_int(&doc, "level_down", 0),
                                        -2000, 2000, 0);
      if (!g_pgame.level_set)
         g_pgame.level_right = g_pgame.level_down = 0;
      g_pgame.ws_rotation = pgame_clampi(fe_ini_doc_get_int(&doc, "ws_rotation", 0),
                                         0, PCFG_WS_ROT_MODES - 1, PCFG_WS_ROT_AUTO);
      g_pgame.ws_vplay = fe_ini_doc_get_int(&doc, "ws_vertical_play", 0) == 1;
      g_pgame.ws_palette = fe_ini_doc_get_int(&doc, "ws_palette", 0) == 1;
      g_pgame.quick = pgame_clampi(fe_ini_doc_get_int(&doc, "quick_response", -1),
                                   0, 2, -1);
      g_pgame.gb_core = pgame_clampi(fe_ini_doc_get_int(&doc, "gb_core", -1), 0, 1, -1);
      g_pgame.camera = pgame_clampi(fe_ini_doc_get_int(&doc, "camera", 0),
                                    0, PCFG_CAM_MODES - 1, PCFG_CAM_FRONT);
      g_pgame.rear = pgame_clampi(fe_ini_doc_get_int(&doc, "rear_touch", -1),
                                  0, 1, -1);
      g_pgame.nes_port2 = pgame_clampi(fe_ini_doc_get_int(&doc, "nes_port2", 0),
                                       0, PCFG_PORT2_MODES - 1, PCFG_PORT2_AUTO);
   }
   g_pgame.on = 1;
   pgame_render(pgame_written, sizeof(pgame_written));
   if (!loaded)
      pgame_written[0] = 0;         /* (a later change creates the file) */
   pcfg_display_select(console);
   fe_evt("game_settings_clock save_type=%d rtc=%d", g_pgame.save_type,
          g_pgame.rtc_mode);
   fe_evt("game_settings load=%d override=%d sensor=%d/%d/%d sun=%d level=%d",
          loaded, g_pgame.override, g_pgame.sensor_mode, g_pgame.sensor_sens,
          g_pgame.sensor_rev, g_pgame.sunlight, g_pgame.level_set);
}

int pcfg_game_save(void)
{
   fe_ini_doc doc;
   char now[512];
   int i, rc = 0;
   if (!g_pgame.on || !g_pgame.path[0])
      return 0;
   if (g_pgame.override && g_pdisp_live == g_pgame.console)
      pcfg_display_commit();
   pgame_render(now, sizeof(now));
   if (!strcmp(now, pgame_written))
      return 0;
   {
      /* Nothing but defaults and no file yet: nothing to keep. */
      char def[512];
      pcfg_game keep = g_pgame;
      pgame_defaults();
      pgame_render(def, sizeof(def));
      g_pgame = keep;
      if (!pgame_written[0] && !strcmp(now, def))
         return 0;
   }
   if (fe_ini_doc_load(&doc, g_pgame.path) != 0)
   {
      fe_evt("game_settings_save rc=-1 reason=unreadable");
      return -1;
   }
   rc |= fe_ini_doc_set_int(&doc, "override", g_pgame.override);
   for (i = 0; i < PGAME_DISP_KEYS; i++)
      rc |= fe_ini_doc_set_int(&doc, pgame_disp_keys[i],
                               *pgame_disp_field(&g_pgame.disp, i));
   rc |= fe_ini_doc_set_int(&doc, "sensor_mode", g_pgame.sensor_mode);
   rc |= fe_ini_doc_set_int(&doc, "sensor_sens", g_pgame.sensor_sens);
   rc |= fe_ini_doc_set_int(&doc, "sensor_reverse", g_pgame.sensor_rev);
   rc |= fe_ini_doc_set_int(&doc, "sunlight", g_pgame.sunlight);
   rc |= fe_ini_doc_set_int(&doc, "save_type", g_pgame.save_type);
   rc |= fe_ini_doc_set_int(&doc, "rtc", g_pgame.rtc_mode);
   rc |= fe_ini_doc_set_int(&doc, "level_set", g_pgame.level_set);
   rc |= fe_ini_doc_set_int(&doc, "level_right", g_pgame.level_right);
   rc |= fe_ini_doc_set_int(&doc, "level_down", g_pgame.level_down);
   if (g_pgame.camera != PCFG_CAM_FRONT || fe_ini_doc_get_int(&doc, "camera", 0) != 0)
      rc |= fe_ini_doc_set_int(&doc, "camera", g_pgame.camera);
   if (g_pgame.quick >= 0 || fe_ini_doc_get_int(&doc, "quick_response", -1) >= 0)
      rc |= fe_ini_doc_set_int(&doc, "quick_response", g_pgame.quick);
   if (g_pgame.gb_core >= 0 || fe_ini_doc_get_int(&doc, "gb_core", -1) >= 0)
      rc |= fe_ini_doc_set_int(&doc, "gb_core", g_pgame.gb_core);
   if (g_pgame.rear >= 0 || fe_ini_doc_get_int(&doc, "rear_touch", -1) >= 0)
      rc |= fe_ini_doc_set_int(&doc, "rear_touch", g_pgame.rear);
   if (g_pgame.nes_port2 != PCFG_PORT2_AUTO ||
       fe_ini_doc_get_int(&doc, "nes_port2", 0) != 0)
      rc |= fe_ini_doc_set_int(&doc, "nes_port2", g_pgame.nes_port2);
   if (g_pgame.console == FE_CONSOLE_WSWAN)
   {
      rc |= fe_ini_doc_set_int(&doc, "ws_rotation", g_pgame.ws_rotation);
      rc |= fe_ini_doc_set_int(&doc, "ws_vertical_play", g_pgame.ws_vplay);
      rc |= fe_ini_doc_set_int(&doc, "ws_palette", g_pgame.ws_palette);
   }
   rc |= fe_ini_doc_save(&doc, g_pgame.path);
   if (!rc)
      snprintf(pgame_written, sizeof(pgame_written), "%s", now);
   fe_evt("game_settings_save rc=%d override=%d sensor=%d/%d/%d sun=%d level=%d",
          rc ? -1 : 0, g_pgame.override, g_pgame.sensor_mode,
          g_pgame.sensor_sens, g_pgame.sensor_rev, g_pgame.sunlight,
          g_pgame.level_set);
   return rc ? -1 : 0;
}

void pcfg_game_set_override(int on)
{
   if (!g_pgame.on || !!on == !!g_pgame.override)
      return;
   if (on)
   {
      /* Start from what is on screen: the console's profile, now this
       * game's own copy. */
      pcfg_display_commit();
      g_pgame.disp = g_pdisp[g_pgame.console];
      g_pgame.override = 1;
   }
   else
      g_pgame.override = 0;
   pcfg_display_select(g_pgame.console);
   (void)pcfg_game_save();
}

void pcfg_game_end(void)
{
   if (!g_pgame.on)
      return;
   (void)pcfg_game_save();
   g_pgame.on = 0;
   pcfg_display_select(g_pdisp_live);
}

/* The crash-loop guard (vita/boot_guard.h) ------------------------------- */

/* The running game's own look gets the safe picture: Wide view off, Image
 * quality Original.  Written to games/<ROM>.ini (the game's own look, so
 * Settings > This game shows and changes it). */
void pcfg_game_safe_look(void)
{
   if (!g_pgame.on)
      return;
   if (!g_pgame.override)
      pcfg_game_set_override(1);
   g_pgame.disp.wide = 0;
   g_pgame.disp.quality = PCFG_QUALITY_ORIGINAL;
   pcfg_display_select(g_pgame.console);
   (void)pcfg_game_save();
}

/* The app closed twice before the game list: every risky setting back to
 * its safe value, in every console's profile, and written. */
void pcfg_revert_risky(void)
{
   int c;
   g_pcfg.smooth_handoff = 0;
   g_pcfg.steady_pacing = 0;
   g_pcfg.core4_off = 1;
   g_pcfg.quick_response = 0;
   g_pcfg.gb_core = 0;
   g_pcfg.nes_wide = 2;
   for (c = 0; c < FE_CONSOLE_COUNT; c++)
   {
      g_pdisp[c].wide = 0;
      g_pdisp[c].quality = PCFG_QUALITY_ORIGINAL;
   }
   pcfg_display_select(pcfg_display_console());
   pcfg_save();
}
#endif
