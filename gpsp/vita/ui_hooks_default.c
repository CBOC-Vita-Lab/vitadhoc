/* ui_hooks_default.c -- "not available" answers for the hooks the Vita UI
 * added (vita/ui_host_hooks.h sections 2..6), all WEAK.
 *
 * The UI's pages are written against hooks that vita/link_vita.c,
 * vita/local_vita.c and vita/cheats_vita.c implement.  Until each of those
 * is in the build, the application links against these instead and the
 * pages say what they say on a console with no network: "Not connected to
 * Wi-Fi", an empty room list, "not for this game", "No cheats for this game
 * yet".  A real definition anywhere in the link replaces the one here; no
 * flag, no #ifdef.
 *
 * Listed in vita/ui.mk (VITA_UI_SRCS_C).
 */
#include <stddef.h>
#include <string.h>

#include "fe_console.h"
#include "ui_host_hooks.h"
#include "cheats_vita.h"
#include "config_psp.h"
#include "video_vita.h"
#include "play_log.h"
#include "ra_vita.h"
#include "rom_patch.h"

#define UI_WEAK __attribute__((weak))

UI_WEAK int ui_host_sensor_level(void)
{
   return -1;
}

/* ---- section 2: the look ------------------------------------------------- */
UI_WEAK void ui_host_look_changed(void)
{
   vid_set_look(pcfg_display_console() == FE_CONSOLE_GBA ? g_pcfg.color
                                                          : VID_COLOR_RAW,
                g_pcfg.ghost);
   vid_set_overlays(g_pcfg.scan, g_pcfg.grid);
   vid_set_crt(g_pcfg.crt);
   vid_set_curve(g_pcfg.curve);
   vid_set_text_look(g_pcfg.text_large, g_pcfg.contrast);
   vid_ambient_strength(g_pcfg.glow);
   vid_ambient_mode(g_pcfg.glow ? g_pcfg.ambient : 0);
}

/* ---- section 2: ROM folders beside roms/ ---------------------------------- */
UI_WEAK void        ui_host_bubble_go(void)     { }
UI_WEAK void        app_ws_options(void)        { }
UI_WEAK void        app_nes_options(void)       { }
UI_WEAK void        app_steady_options(void)    { }
UI_WEAK void        app_handoff_options(void)   { }
UI_WEAK void        app_core4_options(void)     { }
UI_WEAK void        app_update_options(void)    { }
UI_WEAK void        ui_host_update_now(void)    { }
UI_WEAK void        ui_host_home_idle(int idle) { (void)idle; }
UI_WEAK int         ui_host_clip_save(void)     { return 1; }
UI_WEAK void        app_quick_options(void)     { }
UI_WEAK int         app_quick_supported(int c)  { (void)c; return 0; }
UI_WEAK int         app_quick_default(int c)    { return (c == FE_CONSOLE_GB || c == FE_CONSOLE_GBC || c == FE_CONSOLE_NES) ? 1 : 0; }
UI_WEAK const char *ui_host_core4_status(void)  { return "not available"; }
UI_WEAK const char *ui_host_look_label(void)    { return NULL; }
UI_WEAK int ui_host_export_save(int dest, char *where, size_t wcap, char *note,
                                size_t cap)
{ (void)dest; (void)where; (void)wcap; (void)note; (void)cap; return -1; }
UI_WEAK int ui_host_import_save(char *note, size_t cap)
{ (void)note; (void)cap; return -1; }
UI_WEAK int         ui_host_gb_kind_get(void)   { return 0; }
UI_WEAK int         ui_host_gb_kind_set(int k)  { (void)k; return -1; }
UI_WEAK int         ui_host_extra_roots(void)   { return 0; }
UI_WEAK int         ui_host_extra_root_toggle(const char *f) { (void)f; return -3; }
UI_WEAK int         ui_host_zip_console(const char *p, unsigned n) { (void)p; (void)n; return -1; }
UI_WEAK int         ui_host_md_bin_ok(const char *p) { (void)p; return 1; }
UI_WEAK int         ui_host_name_by_crc(unsigned c, char *o, size_t n) { (void)c; (void)o; (void)n; return 0; }
UI_WEAK int         ui_host_sync_ra_on(void) { return 0; }
UI_WEAK void        ui_host_sync_ra_set(int on) { (void)on; }
UI_WEAK int         ui_host_cpu_fast(void) { return 1; }
UI_WEAK void        ui_host_cpu_set(int fast) { (void)fast; }
UI_WEAK const char *ui_host_cpu_note(void) { return ""; }
UI_WEAK int         ui_host_overlay_on(void) { return 0; }
UI_WEAK void        ui_host_overlay_step(int dir) { (void)dir; }
UI_WEAK const char *ui_host_overlay_name(void) { return ""; }
UI_WEAK const char *ui_host_overlay_choice(void) { return ""; }
UI_WEAK int         ui_host_overlay_has_files(void) { return 0; }
UI_WEAK void        ui_host_overlay_preview(int x, int y, int w, int h)
{ (void)x; (void)y; (void)w; (void)h; }
UI_WEAK int         ui_host_bezel_fit(void) { return 1; }
UI_WEAK void        ui_host_bezel_fit_set(int on) { (void)on; }
UI_WEAK void        ui_host_btn_read(ui_btn_state *s)
{
   memset(s, 0, sizeof(*s));
   s->lx = s->ly = s->rx = s->ry = 128;
   s->front_use = "Nothing";
}
UI_WEAK int         ui_host_ab_circle(void) { return g_pcfg.ab_buttons == 1; }
UI_WEAK void        ui_host_buttons_changed(void) { }
UI_WEAK const char *ui_host_shot_dir(void) { return ""; }
UI_WEAK const char *ui_host_pictures_dir(void) { return "ux0:picture"; }
UI_WEAK int         ui_host_shot_dir_set(const char *d) { (void)d; return -1; }
UI_WEAK const char *ui_host_extra_root(int i)   { (void)i; return ""; }

/* ---- section 2: Mystery Gift -------------------------------------------- */
UI_WEAK int         ui_host_mgift_available(void) { return 0; }
UI_WEAK int         mgift_ui_active(void)         { return 0; }
UI_WEAK const char *mgift_ui_line1(void)          { return ""; }
UI_WEAK const char *mgift_ui_line2(void)          { return ""; }

/* ---- section 3: the network's state ---------------------------------------- */
UI_WEAK void ui_host_net_status(ui_net_status *out)
{
   if (!out)
      return;
   memset(out, 0, sizeof(*out));
   out->wifi = UI_WIFI_OFF;
   out->signal_pct = -1;
}

/* ---- section 4: rooms -------------------------------------------------------- */
UI_WEAK int ui_host_rooms_begin(const char *addr)
{
   (void)addr;
   return UI_ROOMS_E_NO_WIFI;
}

UI_WEAK int ui_host_rooms_poll(ui_room *out, int max)
{
   (void)out; (void)max;
   return UI_ROOMS_E_FAILED;
}

UI_WEAK void ui_host_rooms_end(void) { }

/* ---- section 4b: online play (2.0) ----------------------------------------- */
UI_WEAK int ui_host_online_rom_id(const char *path, char out[9])
{
   (void)path;
   if (out)
      out[0] = 0;
   return -1;
}

UI_WEAK int ui_host_pad_game(char out[9])
{
   if (out)
      out[0] = 0;
   return 0;
}

UI_WEAK int ui_host_snes_game_id(const char *path, char out[9])
{
   (void)path;
   if (out)
      out[0] = 0;
   return 0;
}

UI_WEAK int ui_host_online_available(void) { return 0; }

UI_WEAK int ui_host_online_lookup(const char *code)
{
   (void)code;
   return UI_ROOMS_E_NO_WIFI;
}

UI_WEAK void ui_host_online_card(ui_online_card *out)
{
   if (!out)
      return;
   memset(out, 0, sizeof(*out));
   out->state = 2;
}

UI_WEAK void ui_host_online_cancel(void) { }

UI_WEAK int ui_host_link_direct(void) { return 0; }

/* ---- section 5: the local link ------------------------------------------- */
UI_WEAK void ui_host_local_state(ui_local_state *out)
{
   if (!out)
      return;
   memset(out, 0, sizeof(*out));
   out->why_not = "Two players on one console is not in this build yet.";
}

UI_WEAK int         ui_host_local_roms(void)            { return 0; }
UI_WEAK const char *ui_host_local_rom_name(int i)       { (void)i; return ""; }
UI_WEAK int         ui_host_local_rom_pick(int i)       { (void)i; return -1; }

/* ---- section 6: cheats (vita/cheats_vita.h) -- the list is empty and
 * nothing can be added, so the page shows its empty state. ---------------- */
UI_WEAK int  cheats_count(void)                        { return 0; }
UI_WEAK const cheat_entry *cheats_get(int i)           { (void)i; return NULL; }
UI_WEAK int  cheats_enabled_count(void)                { return 0; }
UI_WEAK int  cheats_set_enabled(int i, int on)
{
   (void)i; (void)on;
   return CHEATS_E_RANGE;
}
UI_WEAK int  cheats_validate(const char *code, fe_console_t console)
{
   (void)code; (void)console;
   return CHEATS_E_UNSUPPORTED;
}
UI_WEAK int  cheats_add(const char *name, const char *code)
{
   (void)name; (void)code;
   return CHEATS_E_UNSUPPORTED;
}
UI_WEAK int  cheats_remove(int i)                      { (void)i; return CHEATS_E_RANGE; }
UI_WEAK int  cheats_rename(int i, const char *name)
{
   (void)i; (void)name;
   return CHEATS_E_RANGE;
}
UI_WEAK int  cheats_suspended(void)                    { return 0; }
UI_WEAK const char *cheats_db_game(void)               { return ""; }
UI_WEAK const char *cheats_error_text(int rc)
{
   (void)rc;
   return "Cheats are not in this build yet.";
}
UI_WEAK const char *cheats_kind_name(int kind)         { (void)kind; return "code"; }
UI_WEAK const char *cheats_format_hint(fe_console_t console)
{
   (void)console;
   return "hexadecimal digits";
}
UI_WEAK const char *cheats_note(int i)                 { (void)i; return ""; }
UI_WEAK int  cheats_db_match(void)                     { return 0; }

/* ---- what has been played (play_log.c) and RetroAchievements (ra_vita.c):
 * nothing played, nobody signed in, for builds of the UI without them ---- */
UI_WEAK const play_rec *play_log_get(const char *name) { (void)name; return NULL; }
UI_WEAK void play_log_when(uint32_t last, uint32_t now, char *out, size_t cap)
{
   (void)last; (void)now;
   if (cap) out[0] = '\0';
}
UI_WEAK void play_log_duration(uint32_t secs, char *out, size_t cap)
{
   (void)secs;
   if (cap) out[0] = '\0';
}
UI_WEAK int  ra_account(char *name, size_t cap)
{
   if (cap) name[0] = '\0';
   return RA_ACCT_OUT;
}
UI_WEAK int  ra_login(const char *user, const char *password)
{ (void)user; (void)password; return -1; }
UI_WEAK void ra_logout(void) { }
UI_WEAK int  ra_hardcore_pref(void) { return 0; }
UI_WEAK void ra_hardcore_set(int on) { (void)on; }
UI_WEAK int  ra_summary(unsigned *unlocked, unsigned *total,
                        unsigned *points_have, unsigned *points_total,
                        int *hardcore)
{
   (void)unlocked; (void)total; (void)points_have; (void)points_total;
   (void)hardcore;
   return 0;
}
UI_WEAK const char *ra_game_title(void) { return ""; }
UI_WEAK int  ra_list_build(void) { return 0; }
UI_WEAK const ra_ach *ra_list_get(int i) { (void)i; return NULL; }
UI_WEAK void ra_list_free(void) { }

/* The game loop's side of the same three (main_vita.c), for the test
 * programs that link the app's main from a fixed list of objects: no log,
 * no patch, no achievements.  The app links the real ones. */
UI_WEAK int  play_log_load(const char *path) { (void)path; return 0; }
UI_WEAK int  play_log_save(void) { return -1; }
UI_WEAK int  play_log_add(const char *name, uint32_t now, uint32_t secs,
                          int started)
{ (void)name; (void)now; (void)secs; (void)started; return -1; }
UI_WEAK int  rom_patch_kind(const uint8_t *patch, size_t plen)
{ (void)patch; (void)plen; return 0; }
UI_WEAK size_t rom_patch_size(const uint8_t *patch, size_t plen, size_t slen,
                              const char **why)
{ (void)patch; (void)plen; (void)slen; if (why) *why = "patches not built"; return 0; }
UI_WEAK int  rom_patch_apply(const uint8_t *patch, size_t plen,
                             const uint8_t *src, size_t slen,
                             uint8_t *dst, size_t dcap, size_t *dlen,
                             const char **why)
{
   (void)patch; (void)plen; (void)src; (void)slen; (void)dst; (void)dcap;
   if (dlen) *dlen = 0;
   if (why) *why = "patches not built";
   return -1;
}
UI_WEAK void ra_boot(const char *data, const char *host, const char *version,
                     int (*online)(void))
{ (void)data; (void)host; (void)version; (void)online; }
UI_WEAK void ra_shutdown(void) { }
UI_WEAK void ra_pump(void) { }
UI_WEAK void ra_game_begin(const char *boot_path, fe_console_t console)
{ (void)boot_path; (void)console; }
UI_WEAK void ra_game_end(void) { }
UI_WEAK void ra_frame(int linked) { (void)linked; }
UI_WEAK void ra_state_loaded(void) { }
UI_WEAK void ra_game_reset(void) { }
UI_WEAK int  ra_hardcore_active(void) { return 0; }
UI_WEAK int  ra_hardcore_pending(void) { return 0; }
