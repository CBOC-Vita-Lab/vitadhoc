/* main_vita.c -- GBAdhoc on the PS Vita: the application.
 *
 * The Vita's counterpart of psp/main_psp.c.  It owns the session:
 *
 *   boot  ->  [ game list  ->  load  ->  game loop  ->  unload ]*  ->  exit
 *
 * and everything a single console does in it: the in-game menu, save states
 * in five slots with their previews, battery saves, the control map, the
 * video presets, fast forward, the OSD, screenshots, the pause and
 * wake-from-suspend overlays, and going back to the game list in this
 * process, as many times as the player likes.
 *
 * WHAT IT IS BUILT FROM.  The screens are the PSP frontend's own
 * (psp/ui_psp.c, osd_psp.c, config_psp.c, ctl_map.c, compiled -DVITA) drawn
 * through vita/video_vita.c; the cores sit behind frontend-common/fe_host.
 * This file is the loop between them.  psp/main_psp.c is its reference for
 * behaviour -- the order of things in a frame, what each menu action does --
 * and four fifths of that file are absent here because the Vita has no use
 * for them: the PSP's memory budget and its relaunch tricks, the Media
 * Engine, the measurement rigs.
 *
 * WHAT IT DOES NOT OWN.  Linking (app_vita.h: link_vita.c for the network,
 * local_vita.c for two players on this console) and cheats (cheats_vita.h:
 * cheats_vita.c) are other files.  They are called here at every point of
 * the session where they have work to do -- app_vita.h has the order, and
 * the two link files are never called from anywhere else, so writing them
 * changes nothing here.  Until they exist, stubs_vita.c answers.
 *
 * BESIDE THE CONTROL MAP (which is the PSP's: buttons and the left stick):
 * the right stick pulled down is the cheat cartridge's button; held LEFT it
 * rewinds (as the Rewind shortcut does: rewind_vita.h; only when Settings >
 * Controls > Rewind with right stick is on, off by default) and held RIGHT it
 * fast-forwards for as long as it is held, whatever the fast-forward
 * button's mode -- time, on one stick; in the local link, where neither
 * exists, a sideways flick switches machines instead.  A short tap on the
 * game's picture opens the menu (config.ini touch = 0 and vita.ini
 * touch_menu = 0 both switch that off) or, in the local link, goes to
 * link_local_tap.  The menus read the touch screen themselves.
 *
 * PORTABILITY: there is no Sony call in this file.  The machine is behind
 * plat.h, so the same source builds for Linux against hostcore/plat_host.c
 * and runs headless there (x86-64, and armhf under qemu-arm with the ARM
 * dynarec the Vita uses) -- which is where its logic is tested.
 *
 *   ux0:data/GBAdhoc/           (the PSP's layout: a PSP folder copies over)
 *     roms/         cartridges (.gba .gb .gbc), in folders if you like, and
 *                   BESIDE each one its battery save, named as the PSP
 *                   names it:  Game.sav   Game.gb.sav   Game.gbc.sav
 *     states/<gba|gb|gbc>/  Game.st0 .. .st9, their .thumb/.shot, Game.rsm
 *                   (Continue) and Game.rsm.pt; a game outside roms/ gets
 *                   "Game~<hash of its folder>" (psp/sidecar.h)
 *     cache/        boxart/<stem>.t2.565 and other rebuildable pictures
 *     boxart/ hero/ artwork for the game list
 *     cheats/       <rom name>.cht
 *     screenshots/  <rom name>-<date>-<time>.png
 *     log/          gbadhoc.log (EVT lines; the validation tools grep these)
 *     config.ini    the settings (psp/config_psp.h)
 *     gba_bios.bin  optional; without it the built-in open BIOS is used
 *     autoboot.txt  optional, one line: a ROM under roms/ or a full path;
 *                   the first game starts without the game list
 *     vita.ini      optional test switches: the g_sw struct below
 */
#include <ctype.h>
#include <stdarg.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>
#include <dirent.h>

#include "cover_preload.h"
#include "i18n.h"
#include "fe_host.h"
#include "menu_load.h"
#include "../gbcore/gbcore.h"   /* gbcore_set_color_correction */
#include "../nescore/gbcore_mux.h"   /* gbmux_nes_fps, gbmux_nes_system_dir */
#include "../wscore/wscore.h"        /* the WonderSwan's rotation, pad, blend */
#include "../nescore/nescore.h"      /* the NES wide view */
#include "pace_steady.h"             /* Steady pacing (playerkit's pk_pace) */
#include "handoff_glue.h"            /* Smooth hand-over (playerkit's pk_handoff) */
#include "look_glue.h"               /* the look governor (playerkit's pk_look) */
#include "ahead_glue.h"              /* Quick response: run-ahead by one frame (playerkit's pk_ahead) */
#include "fe_gbadual.h"
#include "fe_evt.h"
#include "fe_util.h"
#include "link_games.h"

#define PSPCOMPAT_IMPL            /* the declarations, not the name remapping */
#include "pspcompat.h"
#include "ui_psp.h"
#include "osd_psp.h"
#include "config_psp.h"
#include "ctl_map.h"
#include "video_vita.h"
#include "vglyph.h"
#include "vback.h"                   /* vb_ownership_get: the GXM error census */
#include "upscale_vita.h"
#include "render_thread.h"
#include "ui_host_hooks.h"
#include "state_slots.h"
#include "sidecar.h"
#include "rom_paths.h"
#include "ff_gate.h"
#include "stb_image_write.h"

#include "plat.h"
#include "pk_screen.h"          /* screen profile (playerkit/src, MIT) */
#include "cpuclock.h"
#include "boot_guard.h"
#include "fe_sensor.h"
#include "fe_gbcam_fit.h"
#include "stb_image.h"
#include "play_log.h"
#include "save_sync.h"
#include "rom_patch.h"
#include "zip_rom.h"
#include "sz_rom.h"
#include "bubble_app.h"      /* a game's own home screen icon */
#include "audio_vita.h"
#include "app_vita.h"
#include "link_snes.h"
#include "ui_vita_md.h"       /* the four Sega consoles (md.bin) */
#include "zapper_map.h"       /* the NES Zapper on the touch screen */
#include "stb_image.h"
#include "pk_bezel.h"         /* the bezel files and the choice */
#include "mgift_vita.h"
#include "mgift_net.h"       /* MGNET_LISTEN_PORT */
#include "cheats_vita.h"
#include "rewind_vita.h"
#include "clip_vita.h"
#include "preview_vita.h"
#include "menu_diag.h"
#include "gamedb.h"
#include "artfetch.h"
#ifdef __vita__
#include "nethttps/np_https.h"
#endif
#include "update_check.h"
#include "clip_export.h"
#include "online_vita.h"    /* ONLINE_APP_VERSION: the app's version */
#include "ra_vita.h"
#include "net_vita.h"
#include "../wide.h"
#include "vstyle.h"
#include "diskspace.h"
#include "../../playerkit/src/pk_ffnorm.h"   /* fast forward at normal pitch */
#include "gbkind.h"
#include "../gbalink/gbalink_script.h"

/* The control map's bits are the PSP's pad bits (psp/ctl_map.h says so of
 * the PSP SDK; pspcompat.h is that SDK here). */
typedef char app_pad_bits_agree[(CTL_SELECT == PSP_CTRL_SELECT &&
                                 CTL_START == PSP_CTRL_START &&
                                 CTL_CROSS == PSP_CTRL_CROSS &&
                                 CTL_CIRCLE == PSP_CTRL_CIRCLE) ? 1 : -1];

/* ---- test switches (vita.ini) -------------------------------------------- */

/* PACING.  The GBA draws 59.7275 frames a second; the Vita's panel refreshes
 * at 60.00 Hz (59.94 on the OLED model).  Two honest ways to reconcile them:
 *
 *   PACE_VSYNC  one emulated frame per refresh.  Every refresh shows a new
 *               frame, so scrolling is perfectly even; the game runs 0.36 to
 *               0.46 % fast and the sound is resampled by the same amount
 *               (audio_vita.c's rate follow), which nobody can hear.  The
 *               PSP frontend is refresh-locked too, but sheds the surplus
 *               sound by waiting an extra refresh every few seconds (its
 *               audio-ring nudge), which shows as a hitch.
 *   PACE_TIMER  frames timed against the clock at exactly 59.7275 Hz.  The
 *               speed is exact, and once every 3.7 s (4.7 s on an OLED) a
 *               refresh passes with no new frame: a visible judder in any
 *               scrolling game.
 *
 * VSYNC is the default because the judder is visible and the speed-up is
 * not.  TIMER stays one switch away for anything that needs the exact rate
 * (and as the fallback if a display mode reports a refresh we do not
 * expect).  Link sessions are lockstep and do not care: a console that is
 * ahead simply waits for its partner's input. */
#define PACE_VSYNC 0
#define PACE_TIMER 1

static struct
{
   int      pace_mode;        /* pace_mode = 0 | 1                             */
   int      drc;              /* drc = 0: interpreter (first hardware bring-up:
                               * rules the dynarec in or out of a crash)       */
   unsigned autoexit_frames;  /* autoexit_frames = N: leave the app after N
                               * emulated frames of a game                     */
   int      link_bench;       /* link_bench = 1: fe_host's one-console bench
                               * pair (GBA-LINK-MIRROR.md 4): from the next
                               * state LOAD on, the partner's machine
                               * (instance B) runs beside the player's with
                               * the cable between them and the player's own
                               * buttons, and both machines' per-frame hashes
                               * go to log/linkhash.txt.  It is how instance
                               * B is exercised before any network exists.  */
   int      io_thread;        /* io_thread = 0: no worker thread; the log is
                               * flushed line by line on the emulation thread
                               * (nothing is lost if the app dies) and the
                               * save is written from it too                */
   int      touch_menu;       /* touch_menu = 0: a tap on the game's picture
                               * does not open the in-game menu (config.ini
                               * touch = 0 switches every touch off)        */
   int      up_bench;         /* up_bench = N: time every upscaler on the
                               * frame on screen, N times (upscale_vita.h)  */
   int      wide;             /* wide = 0..4: gpsp/wide.h's WIDE_* in place
                               * of the Settings row; + 8: the strips are
                               * checked against the picture (selftest);
                               * + 16: a log line for every look ahead    */
   int      wide_fill;        /* wide_fill = 0 / 1 / 2 in place of the row
                               * (bars, soft edges, stretch)             */
   int      xbrz_dist;        /* xbrz_dist = 0 / 1 / 2: how xBRZ compares
                               * colours (large table, compact, arithmetic) */
   int      vm_probe;         /* vm_probe = 1 / 2 / 3: at start, ask the
                               * console whether a second thread may write
                               * and run translated code; the answer goes to
                               * log/vm_probe.txt (plat.h).  May end the app:
                               * take the line out again afterwards         */
   int      pad_trace;        /* pad_trace = N: log the first N changes of
                               * the pad as the console reports it, and
                               * what the game was given (a console driven
                               * from afar: did the presses arrive?)      */
   int      keys_script;      /* keys_script = 1: the first game of the run
                               * is also given the buttons of keys.txt in
                               * the data folder, frame by frame
                               * (gbalink_script.h's grammar: wait N,
                               * press KEY [N], hold KEY N, dump = the
                               * app's screenshot, evt TEXT) -- a measured
                               * run that reaches the same place each time,
                               * with nobody at the console               */
   int      clips;            /* clips = 0: no preview is recorded, whatever
                               * Settings say (clip_vita.h)               */
   int      up_slide;         /* up_slide = 0 / 1 / 2: how the upscalers
                               * follow a scrolled picture
                               * (upscale_slide_mode; 2 the default)      */
   int      main_cpu;         /* main_cpu = 0..2: keep the emulator's thread
                               * on that core (0 default); -1 leave it to
                               * the system */
   int      drain;            /* drain = 0 / 1 / 2: a frame starts only once
                               * the last picture is on the glass (1, the
                               * default) / taken by the display queue (2) /
                               * at once (0, as before build 18): pace_frame */
   int      art;              /* art = 0: no box art is fetched (artfetch.h) */
   char     art_url[128];     /* art_url = http://host[:port]: where from
                               * (the twin fetches only when this is set) */
   int      tex_mem;          /* tex_mem = 1: the textures rewritten every
                               * frame in the main RAM, uncached (measured
                               * on a console: no faster to write, and
                               * 80 ms to make; video_vita.h)            */
   int      fade_drop;        /* fade_drop = 0..2: upscale_fade_drop    */
   int      render_thread;    /* render_thread = 1: the GBA's picture is
                               * drawn on another core (render_thread.h,
                               * the default); 2: drawn both ways and
                               * compared (the log's vita_render line);
                               * 0: on the emulator's thread, as before */
   int      core_phase;       /* core_phase = 1..3: the core's own split of
                               * a frame (cpu / vid = the GBA's picture,
                               * line by line / jit / sound), `EVT
                               * core_phase` every ten seconds (main.h has
                               * what each level costs); 0 = off        */
   int      gpu_time;         /* gpu_time = 1: each present waits for the
                               * GPU to finish, and the log's vita_gpu
                               * line says how long (measuring only)     */
   /* FASTER LINK PLAY (GBAdhoc 4.0; the PSP's PLAY_* defaults): the GBA
    * Link Cable's fast path with the lean hooks (gba_link_fast = 0..3; 0 =
    * every bus walk, as up to build 19) and a network session's partner
    * machine mixing no sound at all (gba_link_headless_audio = 2; 1 = mixed
    * and dropped, 0 = mixed).  Both consoles of a session agree by
    * construction: the switches change the cost, not the machine. */
   int      gba_link_fast;
   int      gba_link_headless_audio;
   int      art_titles;       /* art_titles = 0: box art only, no title
                                 screens (artfetch_titles)              */
   int      overlays;         /* overlays = 0: no picture from overlays/
                               * over the game (vid_set_overlay)        */
   int      cpu_fast;         /* cpu_mhz = 500 (default) or 444: Settings >
                               * CPU speed (cpuclock.h)                 */
   int      smc_partial;      /* smc_partial = 0 | 1 (default 1): GBA code
                               * writes flush only the code they touch  */
   int      dispatch_cache;   /* dispatch_cache = 0 | 1 (default 1)    */
   int      handoff;          /* smooth_handoff = 0 | 1: this launch's
                               * override of the setting (-1: as set)  */
   int      draw_core;        /* draw_core = 0..2 (-1 default), draw_prio:
                               * smooth hand-over's drawing thread     */
   int      draw_prio;
   /* Last: the initializer below is positional, and "" is its default. */
   char     shot_dir[200];    /* screenshots = ux0:pictures/VitAdhoc: where
                                 * screenshots go (empty: screenshots/) */
   char     ra_host[128];     /* ra_host = http://host[:port]: another
                               * RetroAchievements server (the twin's
                               * tests; "" = retroachievements.org)    */
   int snes_two;              /* snes_two = host | join (1 | 2): a SNES game picked from the list starts a Two players
                               * link first (the test switch; players use Join online) */
   char     update_url[160];  /* update_url = http://host[:port]/path: the
                               * update check's answer, on the twin only
                               * (it asks nobody without it) */
   int      update_timeout;   /* update_timeout = ms: the twin's tests */
#ifdef __vita__
#define SW_XBRZ_DIST_DEF 2
#else
#define SW_XBRZ_DIST_DEF 0
#endif

} g_sw = { PACE_VSYNC, 1, 0, 0, 1, 1, 0, -1, -1, SW_XBRZ_DIST_DEF, 0, 0, 0, 1, 2, 0, 1, 1,
           "", 0, 2, 1, 0, 0, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1,
           "", "", 0, "", 0 };

/* The A/B keys of 1.4's layers, so the owner can run a "1.3 baseline"
 * profile (docs/TECHNICAL.md, "A/B keys"): vita.ini
 *   smooth_handoff = 0   no drawing thread (also a Settings row)
 *   look_gov = 0         the look governor never eases anything
 *   core4 = off          no fourth-core probe, every thread where 1.3 had it
 *   handoff_check = 0    keep hand-over on even when its boot self-check
 *                        (below) would give it up
 * Not in g_sw: its initializer is positional. */
static int g_look_gov = 1;
static int g_ho_check = 1;
static int g_core4_off;

/* jit_lazy_exits = 0 | 1 and jit_lazy_budget = N (GBA recompiler, cpu_threaded.c
 * "LAZY EXITS"): exits to untranslated ROM code are linked on first execution
 * once N speculative blocks were translated by one lookup.  Not in g_sw: that
 * initializer is positional. */
static int g_jit_lazy = 0;
static int g_jit_lazy_budget = 0;

/* sync_ra_saves = 0: RetroArch's save file is left alone (save_sync.h) */
static int g_sync_ra = 1;

/* vita.ini pictures: see ui_host_pictures_dir */
static char g_pictures_dir[200] = "ux0:picture";

/* vita.ini core_phase: the core's per-phase split of a frame (main.h,
 * "Phase 5h").  Declared here, not through the core's main.h (the whole
 * emulator header set), as main_psp.c does. */
extern unsigned int (*smc_prof_clock)(void);
extern unsigned int wide_prof_hook_us, wide_prof_strip_us, wide_prof_rest_us;
void core_phase_set_level(unsigned lvl);
void core_phase_take(unsigned *lvl, unsigned *clk_ns, unsigned *frames,
                     unsigned *reads, unsigned *mean, unsigned *max,
                     unsigned *worst, unsigned nph,
                     unsigned *bkr, unsigned *bkw, unsigned *wbkr,
                     unsigned *wbkw, unsigned *ugba, unsigned *dman,
                     unsigned *stmr, unsigned *negc, unsigned *nego,
                     unsigned *rfux, unsigned *rfut,
                     unsigned *wrfux, unsigned *wrfut);

static unsigned int app_prof_clock(void)
{
   return (unsigned int)plat_time_us();
}

static void app_core_phase(unsigned *lvl, unsigned *clk_ns, unsigned *frames,
                           unsigned *reads, unsigned *mean, unsigned *max,
                           unsigned *worst, unsigned nph,
                           unsigned *bkr, unsigned *bkw, unsigned *wbkr,
                           unsigned *wbkw, unsigned *ugba, unsigned *dman,
                           unsigned *stmr, unsigned *negc, unsigned *nego,
                           unsigned *rfux, unsigned *rfut,
                           unsigned *wrfux, unsigned *wrfut)
{
   core_phase_take(lvl, clk_ns, frames, reads, mean, max, worst, nph,
                   bkr, bkw, wbkr, wbkw, ugba, dman, stmr, negc, nego,
                   rfux, rfut, wrfux, wrfut);
}

/* The GBA's frame period: 280896 cycles of a 16.777216 MHz clock. */
#define GBA_FRAME_NS   16742706ull
static uint64_t g_frame_ns = GBA_FRAME_NS;   /* the running core's frame (the NES differs) */
#define GBA_FPS_X1000  59727.5

/* A frame this many refreshes behind is not chased: the debt is forgiven.
 * Without it a console that was genuinely too slow for a moment would sprint
 * afterwards, which looks worse than having been late. */
#define PACE_RESYNC_VB 3

/* CATCHING UP (Settings > Keep full speed, config.ini full_speed).  A frame
 * that overran by a whole refresh or more leaves the game that many frames
 * behind the display -- and behind its own sound, which the port goes on
 * playing: the ring drained, and a slow moment (the recompiler meeting a new
 * scene's code: 30-45 ms frames on a console) was a break in the music.  So
 * pace_frame notes the debt and the next iteration runs those frames first,
 * emulated in full but neither drawn nor presented (the core's frameskip;
 * no present means no wait for the display), then the frame it draws.  The
 * game's time and its sound keep full speed; the picture skips what it had
 * to.  At most CATCHUP_PER_FRAME a refresh, so the picture never stops for
 * long; a debt beyond CATCHUP_HORIZON is a stall (a load, the system's own
 * pause), not a slow frame, and is forgiven as before.  Not in fast forward,
 * a link of either kind (their timing is the link layer's), the bench pair,
 * rewind or a menu. */
#define CATCHUP_PER_FRAME 2
#define CATCHUP_HORIZON   8
static unsigned g_catchup;        /* frames owed (pace_frame)              */
/* The display queue at the start of a frame (vb_present_state), this
 * window: frames whose last picture was not yet taken / not yet shown, and
 * the refreshes waited for it (drain). */
static unsigned g_q_taken, g_q_glass, g_q_waits;
static int      g_catchup_ok;     /* this iteration may run them           */
static unsigned g_caught, g_caught_us;   /* this window's: run, their time */
static unsigned g_caught_us_frame;       /* ...this iteration's time */
/* A frame whose own work took more than this (of 16.7 ms) is a bad one for
 * the smoothing governor (upscale_gov_frame). */
#define GOV_WORK_US 16000u

/* START+SELECT held this many refreshes opens the in-game menu (a quarter of
 * a second, as on the PSP).  The PSP's longer hold that ends the run is not
 * here: it exists there because HOME is unreliable under the PSP's harness,
 * and on the Vita the PS button always works. */
#define MENU_CHORD_FRAMES 15
#define MENU_CHORD_US     240000u   /* ...or this long, at a low frame rate */

/* How far into a 16.7 ms frame the emulator's thread still starts a stripe
 * of upscaling in its idle time (a stripe of xBRZ is 1 to 2.5 ms on a
 * console). */
#define HELP_UNTIL_US     11000u
/* ...and how far into it the wide view's scout still starts a frame of the
 * second machine.  The scout is worth little unless it runs faster than the
 * player walks -- two or three of its frames in one of ours (fe_gbadual.c)
 * -- and this is what decides that.  On the console (9 Oct 2026, build 12)
 * a frame of it was about 1.1 ms in a light game, and with the old limit of
 * 8 ms while xBRZ was on it got one frame in each of ours: never ahead.
 * The upscalers run on their own threads; what the main thread lends them
 * after this is a bonus (HELP_UNTIL_US). */
#define SCOUT_UNTIL_US       12500u

/* The right stick counts as pushed this far from its centre (of 128). */
#define RSTICK_PUSH 80
/* ...and held LEFT for this many refreshes it rewinds, held RIGHT it
 * fast-forwards. */
#define RSTICK_REWIND_HOLD 6
/* ctl_shortcuts' bits are the control map's; this one is the loop's own:
 * fast forward asked for by the stick (ff_frame). */
#define FIRE_FF_STICK 0x10000u

/* ---- what app_vita.h publishes --------------------------------------------- */

app_game g_game;
char     g_app_root[APP_PATH_CAP];
char     g_app_rom_dir[APP_PATH_CAP];
char     g_app_config[APP_PATH_CAP];
unsigned g_app_pad;
uint32_t g_app_keys;
uint64_t g_app_frame_t0;
unsigned g_app_vc_target;
int      g_app_drew;

/* ui_host_hooks.h: 1 while the application runs.  Every modal screen of the
 * UI loops on it. */
volatile int g_running = 1;

/* ---- state ----------------------------------------------------------------- */

/* Why the game loop ended. */
enum { QUIT_NONE = 0, QUIT_GAMELIST, QUIT_EXIT };
static int  g_quit;
static char g_quit_why[96];            /* app_quit_game's reason, for a notice */

static int  g_game_loaded;             /* fe_host holds a game                */
static int  g_audio_ok;
static int  g_worker;                  /* the I/O worker thread is running    */

static uint64_t g_next_ns;             /* PACE_TIMER: this frame's deadline   */
static unsigned g_pace_late, g_pace_forgiven;

/* The frame the core last presented (libretro RGB565; the core's own buffer,
 * valid until the game is unloaded or a session takes the cartridge). */
static struct { const uint16_t *pix; unsigned w, h; size_t pitch; } g_last;
/* The same frame as it is SHOWN: with the wide picture's margins when the
 * core hands them over (gpsp/wide.c).  g_last is then the console's own
 * 240 pixels inside it -- what a state's picture, the menu's backdrop, the
 * pair's two pictures and the upscaler bench are made from. */
static struct { const uint16_t *pix; unsigned w, h; size_t pitch; } g_show;
static int g_wide_mode;                /* what the core was last told       */
static int g_wide_fill = -1;
static char g_overlay_name[96];   /* the overlay in use (overlay_apply) */

/* The frame the player was looking at, as the UI wants it: PSP-order 565 at
 * the top-left of a 256x256 texture.  The menu's backdrop, the pause and
 * wake overlays, and the picture the return to the game list fades from. */
#define SNAP_TEX 256
static uint16_t g_snap[SNAP_TEX * SNAP_TEX];
static unsigned g_snap_w, g_snap_h;
static int      g_snap_have;
/* The Save states page's five thumbnails (ui_set_thumb_buffer). */
static uint16_t g_thumbs[PSP_STATE_SLOT_COUNT * 64 * 64];

static unsigned g_prev_pad;
/* Buttons that answered a screen -- the X that picked the game, the O that
 * closed the menu, the choice on the pause overlay -- are not the game's:
 * they are kept from it until they are let go. */
static unsigned g_pad_block;
static unsigned g_chord_frames;        /* START+SELECT held                   */
static uint64_t g_chord_t0;            /* ...since                            */
static int      g_menu_was_open;
/* Why main_vita.c itself refused a Host or a local start (the two link
 * layers exclude each other here, so neither has to know the other): shown
 * by the page that asked, through the view, until the next action. */
static const char *g_view_error;
/* Whose reason the view may carry: the part the last start went to.  A link
 * file may go on reporting why its last start failed for as long as it
 * likes; a reason older than the last action is not shown. */
enum { ERR_NONE, ERR_NET, ERR_LOCAL };
static int g_view_err_part;
/* The finger, while the menu is closed: a short touch that does not move is
 * a tap.  `wait` = ignore the panel until it is released (the touch that
 * closed a menu is not a tap on the game). */
static struct { int down, wait, moved, frames, x, y; } g_tap;
static int      g_rs_side;             /* the right stick is held sideways    */
static unsigned g_rs_left;             /* ...to the left, for this many refreshes */
static unsigned g_rs_right;            /* ...to the right                         */
static int      g_cheat_btn;           /* ...or down: the cheat button        */
static int      g_wake_menu;           /* show the pause / wake overlay       */
static int      g_shot_pending;        /* the screenshot chord was pressed    */
static int      g_autoload_slot;       /* a state picked on the list's shelf  */
static unsigned g_faults_seen;

/* --- fast forward (docs/FF-PRESETS.md; psp/main_psp.c is the reference) ----
 * 3x batches three emulated frames into a refresh and draws the last.
 * Unlimited and Unlimited Smooth run without waiting for the display and
 * DRAW at most 30 / 60 frames a second (the draw gate, psp/ff_gate.h): a
 * frame the gate turns away is emulated but never rendered. */
static struct
{
   int       on;          /* engaged                                         */
   int       toggled;     /* toggle mode's latch                             */
   int       mode;        /* PCFG_FF_* it was engaged with                   */
   int       mult;        /* 2x / 3x: frames per refresh, else 0             */
   int       uncapped;    /* unlimited / smooth: no pacing                   */
   int       locked_told; /* the "off during a link" toast was shown         */
   ff_gate_t gate;
   /* since it was engaged, for EVT ff_stats */
   unsigned  frames0, vc0, drawn0;
   unsigned  heard;       /* sample frames sent to the speaker while on     */
   /* 2x / 3x with sound: each group of `mult` samples is averaged into one,
    * so the game is heard at its own speed-up and the port's rate holds. */
   int32_t   acc[2];
   int       acc_n;
   pk_ffnorm norm;        /* ff_audio = 2: normal pitch (every mult'th chunk) */
   uint64_t  t0;
} g_ff;
static int g_blit_suppress;            /* 3x: an intermediate frame, not drawn */

/* FPS chip / telemetry counters, bumped in the video sink. */
static unsigned g_fps_emu, g_fps_drawn, g_drawn_total;
static uint64_t g_fps_t0;

/* A toast that replaces the one on screen (with the OSD, further down). */
static void toast_now(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- small helpers --------------------------------------------------------- */

static unsigned long long evt_clock(void)
{
   return (unsigned long long)plat_time_us();
}

/* snprintf that says when the result did not fit, so no path is ever used
 * truncated (a truncated save path is somebody else's save). */
static int path_fmt(char *out, size_t cap, const char *fmt, ...)
   __attribute__((format(printf, 3, 4)));
static int path_fmt(char *out, size_t cap, const char *fmt, ...)
{
   va_list ap;
   int n;
   va_start(ap, fmt);
   n = vsnprintf(out, cap, fmt, ap);
   va_end(ap);
   if (n < 0 || (size_t)n >= cap)
   {
      out[0] = '\0';
      return -1;
   }
   return 0;
}

/* Where gba_bios.bin is: the player's own file in the data root wins, then
 * one packed into the application (a private build may carry its owner's
 * dump: make vpk BIOS=...), else the data root again -- where the core
 * finds nothing and uses its built-in replacement.  Looked up at every
 * boot, so a file copied in between two games is seen. */
const char *app_bios_dir(void)
{
   static char dir[APP_PATH_CAP];
   static const char *found;
   char path[APP_PATH_CAP + 16];
   const char *app = plat_app_dir();
   const char *was = found;
   FILE *f;

   snprintf(dir, sizeof(dir), "%s", g_app_root);
   found = "none";
   if (path_fmt(path, sizeof(path), "%s/gba_bios.bin", g_app_root) == 0 &&
       (f = fopen(path, "rb")) != NULL)
   {
      fclose(f);
      found = "data";
   }
   else if (app && app[0] &&
            path_fmt(path, sizeof(path), "%s/gba_bios.bin", app) == 0 &&
            (f = fopen(path, "rb")) != NULL)
   {
      fclose(f);
      snprintf(dir, sizeof(dir), "%s", app);
      found = "app";
   }
   if (found != was)
      fe_evt("bios_file where=%s dir=%s", found, dir);
   return dir;
}

static int file_size(const char *path, long *size)
{
   struct stat st;
   if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
      return -1;
   if (size)
      *size = (long)st.st_size;
   return 0;
}

static int has_ext(const char *name, const char *ext)
{
   size_t n = strlen(name), e = strlen(ext);
   return n > e && strcasecmp(name + n - e, ext) == 0;
}

/* A game kept in an archive: .zip, or .7z (zip_rom.h, sz_rom.h) */
static int is_arc(const char *path)
{
   return has_ext(path, ".zip") || has_ext(path, ".7z");
}

/* The extension's length: ".zip" 4, ".7z" 3 */
static size_t arc_ext_len(const char *path)
{
   return has_ext(path, ".7z") ? 3 : 4;
}

/* A cartridge started without the game list is the console its extension
 * says; one picked in the list is the console the player was browsing. */
static fe_console_t console_for(const char *path)
{
   if (is_arc(path))
   {
      zip_rom_entry e;
      if (zip_rom_peek(path, &e) >= -2 && e.console >= 0)
         return (fe_console_t)e.console;
      return FE_CONSOLE_GBA;
   }
   if (has_ext(path, ".gbc") || has_ext(path, ".gb"))
   {
      /* the cartridge header's Color flag decides, not the name (gbkind.h) */
      char ovr[APP_PATH_CAP];
      if (path_fmt(ovr, sizeof(ovr), "%s/gb_override.txt", g_app_root) == 0)
         (void)gbk_overrides_load(ovr);
      return gbk_decide(path) == GBK_GBC ? FE_CONSOLE_GBC : FE_CONSOLE_GB;
   }
   if (has_ext(path, ".sfc") || has_ext(path, ".smc")) return FE_CONSOLE_SNES;
   if (has_ext(path, ".nes") || has_ext(path, ".fds") || has_ext(path, ".unf") ||
       has_ext(path, ".unif"))
      return FE_CONSOLE_NES;
   if (has_ext(path, ".ws") || has_ext(path, ".wsc") || has_ext(path, ".pc2"))
      return FE_CONSOLE_WSWAN;
   if (has_ext(path, ".md") || has_ext(path, ".gen") || has_ext(path, ".smd") ||
       has_ext(path, ".68k") || (has_ext(path, ".bin") && gamedb_md_accept(path)))
      return FE_CONSOLE_MD;
   if (has_ext(path, ".sms")) return FE_CONSOLE_SMS;
   if (has_ext(path, ".gg"))  return FE_CONSOLE_GG;
   if (has_ext(path, ".sg") || has_ext(path, ".sc")) return FE_CONSOLE_SG;
   if (has_ext(path, ".cue") || has_ext(path, ".chd") || has_ext(path, ".iso") || has_ext(path, ".m3u")) return FE_CONSOLE_SCD;   /* a disc, or the list of a game's discs: Sega CD */
   return FE_CONSOLE_GBA;
}

/* ---- SNES (VitAdhoc 1.3): a separate program ------------------------------
 *
 * SNES games are not run by anything in this binary.  Snes9x's licence is
 * non-commercial and not GPL-compatible, so it lives in its own executable
 * (snes/, packed into the VPK as app0:snes.bin).  This is the whole of the
 * coupling: start that program with the game's path.  It starts this one
 * again when the player quits it.  Nothing of snes/ is linked in here. */
static int snes_launch(const char *rom_path)
{
   fe_evt("snes_launch rom=%s", rom_path);
   return plat_exec_program("snes.bin", rom_path);   /* returns only on failure */
}

/* ---- Genesis, Master System, Game Gear, SG-1000 (VitAdhoc 2.0): md.bin ------
 * The same coupling as for the SNES: md.bin (md/, Genesis Plus GX: a non-commercial licence) is another program of the
 * package; the launch file (player_launch_write) says which of the four consoles and how, the game's path is its argument. */
static int sega_launch(fe_console_t con, const char *game)
{
   fe_evt("sega_launch console=%s rom=%s", ui_sega_id(con), game);
   return plat_exec_program("md.bin", game);   /* returns only on failure */
}

/* ".bin" is a Genesis game only when its bytes say so (gamedb_md_accept: SEGA at 0x100, or an SMD header), a ".md" only when it is not a tiny text file; the library's scan asks. */
int ui_host_md_bin_ok(const char *path)
{
   const char *dot = path ? strrchr(path, '.') : NULL;
   if (dot && !strcasecmp(dot, ".md"))
   {
      /* a .md is a Genesis game, unless it is a text file (README.md): smaller than any cartridge */
      struct stat st;
      return stat(path, &st) == 0 && st.st_size >= 0x4000;
   }
   return gamedb_md_accept(path);
}

/* Collections: a RetroArch playlist's checksum, as the game database's name. */
int ui_host_name_by_crc(unsigned crc, char *out, size_t cap)
{
   return gamedb_name_by_crc((uint32_t)crc, out, cap);
}

/* ---- SNES (1.4): the launch file and the session report ------------------
 * playerkit/FORMATS.md "Launch and session files" (the player: snes/vita/
 * player.cpp, playerkit pk_launch).  Before snes.bin starts, <root>/launch/
 * snes.ini says what to run and how (the save, Continue or a slot chosen on
 * the shelf, the CPU clock, the Enter button) with a fresh session_id; the
 * game's path stays the program's argument too, for an older player.  When
 * this program starts again, the player's launch/session.txt (same id) adds
 * the time played and shows its notice; with no report (the player was
 * closed) the time since the launch is the estimate. */
static char g_snes_session[40];
static const char *g_snes_end_l1, *g_snes_end_l2;   /* a Two players session that never started: its two lines, shown once the list is up */
static const link_snes_link *g_snes_lk;   /* the link snes_launch_write puts in the launch file, or NULL */
static const char *base_name(const char *path);
static void play_name_of(const char *rom_path, char *out, size_t cap);

static int snes_file_put(const char *path, const char *text)
{
   char tmp[APP_PATH_CAP + 8], back[4096];
   size_t n = strlen(text), got;
   FILE *f;
   int ok;
   if (path_fmt(tmp, sizeof(tmp), "%s.tmp", path) != 0 || n >= sizeof(back))
      return -1;
   if ((f = fopen(tmp, "wb")) == NULL)
      return -1;
   ok = fwrite(text, 1, n, f) == n;
   ok &= fclose(f) == 0;
   /* read back: what is on the card is what was meant */
   if (ok && (f = fopen(tmp, "rb")) != NULL)
   {
      got = fread(back, 1, sizeof(back), f);
      fclose(f);
      ok = got == n && memcmp(back, text, n) == 0;
   }
   else
      ok = 0;
   if (ok)
   {
      remove(path);                 /* the card refuses to rename over a file */
      ok = rename(tmp, path) == 0;
   }
   if (!ok)
      remove(tmp);
   return ok ? 0 : -1;
}

static void snes_session_clear(void)
{
   char p[APP_PATH_CAP], q[APP_PATH_CAP + 8];
   if (path_fmt(p, sizeof(p), "%s/launch/session.txt", g_app_root) != 0)
      return;
   remove(p);
   if (path_fmt(q, sizeof(q), "%s.old", p) == 0) remove(q);
   if (path_fmt(q, sizeof(q), "%s.tmp", p) == 0) remove(q);
}

static unsigned char *patch_read(const char *path, long *len, long cap);

/* The two launch-file keys the SNES player reads from the app (P1's side:
 * playerkit/src/pk_launch.cpp, snes/vita/player.cpp; format in
 * playerkit/FORMATS.md):
 *
 *   patch=<path>          an IPS, BPS or UPS file the player applies to the
 *                         ROM in memory; "" = none.  Looked up beside the
 *                         game as the GBA side does (patch_prepare): the
 *                         whole name first (Game.smc.ips, .bps, .ups), then
 *                         the stem (Game.ips) unless another cartridge has
 *                         that stem too.  A zip's patch is named after the
 *                         zip (Game.zip.ips) or its stem.
 *   patch_key=<text>      one line, "<kind> <rom size> <rom mtime> <patch
 *                         size> <patch crc32 hex>" (kind: rom_patch_kind,
 *                         the same note the GBA side keeps).  The player
 *                         stores it beside a resume point and refuses a
 *                         resume made with another patch.  "" when no patch.
 *   retroarch_save=<path> a RetroArch Game.srm of this game (its savefiles
 *                         folder or a core's folder in it, as save_sync
 *                         knows them; the folder of RetroArch's own
 *                         config is not read here), "" = none.  The player
 *                         imports it when it is newer than `save`.
 * All three are "" for any failure: never a half-filled pair. */
static const char *const k_snes_carts[] = { ".smc", ".sfc", ".swc", ".fig", ".zip", ".7z" };
static const char *const k_sega_carts[] = { ".md", ".gen", ".smd", ".bin", ".68k", ".sms", ".gg", ".sg", ".sc", ".zip", ".7z" };
static int snes_patch_find(const char *rom_path, char *out, size_t cap,
                           const char *const *carts, size_t ncarts)
{
   static const char *const ext[3] = { ".ips", ".bps", ".ups" };
   struct stat ps;
   int i;
   for (i = 0; i < 6; i++)
   {
      if ((i < 3 ? path_fmt(out, cap, "%s%s", rom_path, ext[i])
                 : psp_rom_path_suffix(out, cap, rom_path, ext[i - 3])) != 0 ||
          stat(out, &ps) != 0 || !S_ISREG(ps.st_mode))
         continue;
      if (i >= 3)
      {
         const char *own = strrchr(rom_path, '.');
         char other[APP_PATH_CAP];
         size_t k;
         int clash = 0;
         for (k = 0; k < ncarts; k++)
            if ((!own || strcasecmp(own, carts[k])) &&
                psp_rom_path_suffix(other, sizeof(other), rom_path,
                                    carts[k]) == 0 &&
                stat(other, &ps) == 0)
               clash = 1;
         if (clash)
            continue;
      }
      return 0;
   }
   return -1;
}

static void snes_patch_keys(const char *rom_path, char *patch, size_t pcap,
                            char *key, size_t kcap,
                            const char *const *carts, size_t ncarts)
{
   struct stat rs;
   unsigned char *data;
   long plen = 0;
   patch[0] = key[0] = 0;
   if (snes_patch_find(rom_path, patch, pcap, carts, ncarts) != 0)
   {
      patch[0] = 0;
      return;
   }
   data = patch_read(patch, &plen, 64L << 20);
   if (!data || stat(rom_path, &rs) != 0)
   {
      free(data);
      patch[0] = 0;
      return;
   }
   snprintf(key, kcap, "%d %ld %ld %ld %08x", rom_patch_kind(data, (size_t)plen),
            (long)rs.st_size, (long)rs.st_mtime, plen,
            (unsigned)fe_crc32(0, data, (size_t)plen));
   free(data);
}

static void snes_ra_save(const char *rom_path, const char *save, char *out,
                         size_t cap, const char *const *sub, size_t nsub)
{
   char stem[APP_PATH_CAP];
   const char *bn = base_name(rom_path), *dot = strrchr(bn, '.');
   size_t i;
   long sz = 0;
   out[0] = 0;
   snprintf(stem, sizeof(stem), "%.*s",
            (int)(dot && dot != bn ? (size_t)(dot - bn) : strlen(bn)), bn);
   if (!stem[0])
      return;
   for (i = 0; i < nsub; i++)
   {
      char p[APP_PATH_CAP];
      if (path_fmt(p, sizeof(p), "%s%s/%s.srm", save_sync_ra_dir(), sub[i],
                   stem) == 0 && strcmp(p, save) &&
          file_size(p, &sz) == 0 && sz > 0 && strlen(p) < cap)
      {
         snprintf(out, cap, "%s", p);
         return;
      }
   }
}

/* The launch files of the two players: snes.ini (snes.bin) and, for the Sega
 * consoles (2.0), md.ini / sms.ini / gg.ini / sg.ini (md.bin; ui_vita_md.h).
 * The one written for a start is the only one left on the card. */
static const char *const k_launch_ids[] = { "snes", "md", "sms", "gg", "sg", "scd" };

static int ab_circle(void);

/* `con` the console (FE_CONSOLE_SNES, or one of the four Sega ones), `game`
 * is what the player runs (the unpacked file of a zip), `save` its battery
 * file, `rom_path` the game as the list knows it; `slot` the shelf's choice
 * (PSP_STATE_RESUME: Continue).  0 = written. */
static int player_launch_write(fe_console_t con, const char *game, const char *save,
                               const char *rom_path, int slot)
{
   static unsigned seq;
   char dir[APP_PATH_CAP], path[APP_PATH_CAP], text[3600], name[200];
   char patch[APP_PATH_CAP], pkey[200], ra[APP_PATH_CAP], extra[APP_PATH_CAP + 32];
   const char *id = con == FE_CONSOLE_SNES ? "snes" : ui_sega_id(con);
   const int sega = ui_console_is_sega(con);
   size_t li;
   if (!id)
      return -1;
   extra[0] = 0;
   const char *b = base_name(rom_path);
   const char *dot = strrchr(b, '.');
   const uint32_t now = (uint32_t)plat_wallclock();
   int n;
   snprintf(name, sizeof(name), "%.*s",
            (int)(dot && dot != b ? (size_t)(dot - b) : strlen(b)), b);
   if (path_fmt(dir, sizeof(dir), "%s/launch", g_app_root) != 0 ||
       path_fmt(path, sizeof(path), "%s/%s.ini", dir, id) != 0)
      return -1;
   mkdir(dir, 0777);
   /* only this console's launch file: a player takes the one whose game= it was
    * started with, else the newest, and an older one must not answer for it */
   for (li = 0; li < sizeof(k_launch_ids) / sizeof(k_launch_ids[0]); li++)
      if (strcmp(k_launch_ids[li], id))
      {
         char other[APP_PATH_CAP];
         if (path_fmt(other, sizeof(other), "%s/%s.ini", dir, k_launch_ids[li]) == 0)
            remove(other);
      }
   if (sega)
   {
      /* the database's cheats for this game, for md.bin to merge (switched off) */
      char cht[APP_PATH_CAP];
      int cn;
      if (path_fmt(cht, sizeof(cht), "%s/%s_cheats.cht", dir, id) == 0)
      {
         cheats_load(g_app_root, rom_path, con);
         cn = cheats_export_database(cht);
         cheats_unload();
         if (cn > 0)
            snprintf(extra, sizeof(extra), "cheats_db=%s\n", cht);
         fe_evt("sega_cheats console=%s entries=%d", id, cn);
      }
   }
   if (sega)
   {
      static const char *const sub[] = { "", "/Genesis Plus GX", "/Genesis Plus GX Wide",
         "/PicoDrive", "/BlastEm", "/SMS Plus GX" };
      snes_patch_keys(rom_path, patch, sizeof(patch), pkey, sizeof(pkey),
                      k_sega_carts, sizeof(k_sega_carts) / sizeof(k_sega_carts[0]));
      snes_ra_save(rom_path, save, ra, sizeof(ra), sub, sizeof(sub) / sizeof(sub[0]));
   }
   else
   {
      static const char *const sub[] = { "", "/Snes9x", "/Snes9x 2010",
         "/Snes9x 2005", "/bsnes", "/bsnes-mercury Balanced" };
      snes_patch_keys(rom_path, patch, sizeof(patch), pkey, sizeof(pkey),
                      k_snes_carts, sizeof(k_snes_carts) / sizeof(k_snes_carts[0]));
      snes_ra_save(rom_path, save, ra, sizeof(ra), sub, sizeof(sub) / sizeof(sub[0]));
   }
   snes_session_clear();          /* an old report is never read for this one */
   snprintf(g_snes_session, sizeof(g_snes_session), "s-%u-%u", (unsigned)now,
            (unsigned)(++seq + (unsigned)(plat_time_us() & 0xFFFF)));
   n = snprintf(text, sizeof(text),
                "version=1\n"
                "session_id=%s\n"
                "console=%s\n"
                "game=%s\n"
                "game_name=%s\n"
                "save=%s\n"
                "root=%s\n"
                "cpu_mhz=%d\n"
                "enter_button=%s\n"
                "tap_menu=%d\n"
                "language=%s\n"
                "start=%s\n"
                "slot=%d\n"
                "patch=%s\n"
                "patch_key=%s\n"
                "retroarch_save=%s\n"
                "app_rom=%s\n"
                "app_started_at=%u\n"
                "%s",
                g_snes_session, id, game, name, save, g_app_root,
                g_sw.cpu_fast ? 500 : 444,
                ab_circle() ? "circle" : "cross",
                g_pcfg.tap_menu ? 1 : 0,
                i18n_code[i18n_current() >= 0 && i18n_current() < I18N_LANGS
                          ? i18n_current() : 1],
                slot == PSP_STATE_RESUME ? "continue"
                : slot >= 1 && slot <= PSP_STATE_SLOT_COUNT ? "slot" : "new",
                slot >= 1 && slot <= PSP_STATE_SLOT_COUNT ? slot : 0,
                patch, pkey, ra, rom_path, (unsigned)now, extra);
   if (n < 0 || (size_t)n >= sizeof(text))
      return -1;
   if (g_sw.shot_dir[0])
   {
      int m = snprintf(text + n, sizeof(text) - (size_t)n, "shot_dir=%s\n", g_sw.shot_dir);
      if (m < 0 || (size_t)m >= sizeof(text) - (size_t)n)
         return -1;
      n += m;
   }
   if (g_snes_lk)
   {
      /* Two players: snes.bin makes the link again on the same local port (playerkit/FORMATS.md "link.*") */
      const link_snes_link *k = g_snes_lk;
      int m = snprintf(text + n, sizeof(text) - (size_t)n,
                       "link.role=%s\nlink.mode=%s\nlink.local_port=%u\nlink.peer=%s\nlink.peer_lan=%s\n"
                       "link.punch_key=%s\nlink.relay_server=%s\nlink.relay_ports=%s\nlink.relay_user=%s\n"
                       "link.relay_pass=%s\nlink.relay_peer=%s\nlink.relay_addr=%s\nlink.delay=%u\n"
                       "link.compat=%s\nlink.nick=%s\nlink.wait_s=%u\n",
                       k->role, k->mode, k->local_port, k->peer, k->peer_lan, k->punch_key, k->relay_server,
                       k->relay_ports, k->relay_user, k->relay_pass, k->relay_peer, k->relay_addr, k->delay,
                       k->compat, k->nick, k->wait_s);
      if (m < 0 || (size_t)m >= sizeof(text) - (size_t)n)
         return -1;
   }
   if (boot_guard_is_safe_game(rom_path))
   {
      /* the crash-loop guard: this game closed the app twice; the player
       * starts it with the safe picture (its own launch overrides) */
      static const char safe[] = "ovr.wide_view=2\novr.steady_pacing=0\n"
                                 "ovr.smooth_handoff=0\novr.quality=0\n"
                                 "ovr.look_mode=2\n";
      /* md.bin (the keys its player reads): no steady pacing, no hand-over,
       * no pixel art scaler (scaler 1 = off), the light look */
      static const char safe_sega[] = "ovr.steady_pacing=0\novr.smooth_handoff=0\n"
                                      "ovr.scaler=1\novr.look_mode=2\n";
      const char *sf = sega ? safe_sega : safe;
      const size_t sl = sega ? sizeof(safe_sega) : sizeof(safe);
      size_t len = strlen(text);
      if (len + sl < sizeof(text))
         memcpy(text + len, sf, sl);
      fe_evt("boot_guard player_safe game=%s", rom_path);
   }
   n = snes_file_put(path, text);
   if (n == 0 && !boot_guard_is_safe_game(rom_path))
      boot_guard_player_begin(rom_path, BG_RISK_HANDOFF | BG_RISK_CORE4 |
                              (sega ? 0 : BG_RISK_WIDE) | BG_RISK_QUALITY | BG_RISK_STEADY);
   fe_evt("%s_launch_file ok=%d session=%s start=%s slot=%d patch=%d "
          "retroarch_save=%d", sega ? "sega" : "snes", n == 0,
          g_snes_session, slot == PSP_STATE_RESUME ? "continue"
          : slot >= 1 && slot <= PSP_STATE_SLOT_COUNT ? "slot" : "new", slot,
          patch[0] != 0, ra[0] != 0);
   return n;
}

/* ---- SNES: Two players (2.0, B3) -------------------------------------------------
 * The link is formed HERE (link_snes.h: the same rooms, code, punch and relay as for a NES game), then snes.bin plays it.
 * A page of its own runs the link layer a frame at a time; O cancels.  0 = ready (`out` is for the launch file),
 * -1 = cancelled or failed (the page said why). */
static void app_notice(const char *title, const char *l1, const char *l2, unsigned hold_ms);
static int snes_link_page(int is_host, const char *game, const char *title, link_snes_link *out)
{
   int rc = link_snes_begin(is_host, game, title);
   int shown_fail = 0;
   unsigned prev = pspcompat_pad(), t_fail = 0;

   if (rc == -2)
   {
      char nb[64];
      snprintf(nb, sizeof(nb), tr("app.nearby_isn_t_available_for_games"), link_snes_console_name(link_snes_console_of_file(game)));
      app_notice(nb, tr("notice.use_same_wi_fi_or_online"), NULL, 5000);
      return -1;
   }
   if (rc > 0)
   {
      const char *a, *b;
      ui_link_fail_text(rc, &a, &b);
      app_notice(a, b, NULL, 5000);
      link_snes_end();
      return -1;
   }
   while (g_running)
   {
      unsigned pad = pspcompat_pad();
      int st = link_snes_frame(pad);
      unsigned edge = pad & ~prev;

      prev = pad;
      link_snes_draw();
      vid_overlay_end();
      pspcompat_wait_vblank();
      vid_swap();
      if (st == LSN_READY)
      {
         int ok = link_snes_take(out) == 0;
         fe_evt("snes_link_ready ok=%d mode=%s", ok, ok ? out->mode : "-");
         return ok ? 0 : -1;
      }
      if (st == LSN_CANCELLED)
      {
         if (!link_snes_end_said())
            osd_toast(tr("toast.link_cancelled"));
         break;
      }
      if (st == LSN_FAILED)
      {
         if (!shown_fail++)
            t_fail = (unsigned)(plat_time_us() / 1000u);
         if ((edge & (PSP_CTRL_CIRCLE | PSP_CTRL_CROSS)) && (unsigned)(plat_time_us() / 1000u) - t_fail > 400)
            break;
      }
   }
   link_snes_end();
   return -1;
}

/* At start-up: a session of a player program (snes.bin, md.bin) that ended (or
 * was cut short) since the last run of this program.  `pid` is the console id
 * of its launch file (k_launch_ids).  */
static void player_session_collect(const char *pid)
{
   char lp[APP_PATH_CAP], sp[APP_PATH_CAP], id[80], rid[80], rom[APP_PATH_CAP],
        save[APP_PATH_CAP], v[400], name[APP_PATH_CAP];
   long secs;
   int have_report, save_changed = 0, save_error = 0;
   const int skind = !strcmp(pid, "snes") ? SS_KIND_SNES : !strcmp(pid, "md") ? SS_KIND_MD
                   : !strcmp(pid, "sms") ? SS_KIND_SMS : !strcmp(pid, "gg") ? SS_KIND_GG
                   : !strcmp(pid, "scd") ? SS_KIND_SCD : SS_KIND_SG;
   uint32_t now = (uint32_t)plat_wallclock(), started;
   if (path_fmt(lp, sizeof(lp), "%s/launch/%s.ini", g_app_root, pid) != 0 ||
       path_fmt(sp, sizeof(sp), "%s/launch/session.txt", g_app_root) != 0 ||
       !fe_ini_get(lp, "session_id", id, sizeof(id)) || !id[0] ||
       !fe_ini_get(lp, "app_rom", rom, sizeof(rom)) || !rom[0])
      return;
   if (!fe_ini_get(lp, "save", save, sizeof(save)))
      save[0] = '\0';
   started = (uint32_t)fe_ini_get_int(lp, "app_started_at", 0);
   have_report = fe_ini_get(sp, "session_id", rid, sizeof(rid)) &&
                 strcmp(rid, id) == 0;
   if (have_report)
   {
      secs = fe_ini_get_int(sp, "seconds_played", 0);
      save_changed = fe_ini_get_int(sp, "save_changed", 0) != 0;
      save_error = fe_ini_get_int(sp, "save_error", 0) != 0;
      if (!fe_ini_get(sp, "notice", v, sizeof(v)))
         v[0] = '\0';
   }
   else
   {
      /* the player was closed or failed: the time since the launch, at
       * most a day (a clock that jumped says nothing) */
      secs = started && now > started ? (long)(now - started) : 0;
      if (secs > 86400)
         secs = 0;
      v[0] = '\0';
   }
   if (secs < 0)
      secs = 0;
   /* the crash-loop guard: a report (any exit) settles the marker; with none
    * the player died, when the app is back soon after the launch */
   boot_guard_player_end(have_report,
                         started && now >= started ? (long)(now - started) : -1);
   play_name_of(rom, name, sizeof(name));
   if (secs)
   {
      play_log_add(name, now, (uint32_t)secs, 0);
      (void)play_log_save();
   }
   fe_evt("%s_session report=%d secs=%ld save_changed=%d save_error=%d "
          "notice=\"%s\" rom=%s", !strcmp(pid, "snes") ? "snes" : "sega",
          have_report, secs, save_changed, save_error, v, rom);
   if (save_changed && save[0])
   {
      /* the battery the player wrote: its record and RetroArch's copy now */
      char note[160];
      save_sync_game_start(save, note, sizeof(note));
      save_sync_heal_game(save, rom, skind, note, sizeof(note));
   }
   /* a Two players session: how it ended, in the words the other games use (link_snes_ended) */
   if (have_report)
   {
      char lres[16], lname[40], role[8], mode[8], toast[100];
      int ui;
      lres[0] = lname[0] = role[0] = mode[0] = '\0';
      if (fe_ini_get(sp, "link_result", lres, sizeof(lres)) && lres[0])
      {
         (void)fe_ini_get(sp, "link_error_name", lname, sizeof(lname));
         (void)fe_ini_get(lp, "link.role", role, sizeof(role));
         (void)fe_ini_get(lp, "link.mode", mode, sizeof(mode));
         ui = link_snes_ended(!strcmp(role, "host"), !strcmp(mode, "punch") || !strcmp(mode, "relay"), lres,
                              (int)fe_ini_get_int(sp, "link_error", 0), lname,
                              (int)fe_ini_get_int(sp, "link_peer_reason", -1), pid,
                              (int)fe_ini_get_int(sp, "link_frames", 0), toast, sizeof(toast));
         fe_evt("snes_link_end result=%s error=%s frames=%ld ui=%d", lres, lname, fe_ini_get_int(sp, "link_frames", 0), ui);
         if (ui)
         {
            const char *a, *b;
            ui_link_fail_text(ui, &a, &b);
            g_snes_end_l1 = a;
            g_snes_end_l2 = b;
         }
         else if (toast[0])
            snprintf(v, sizeof(v), "%s", toast);
      }
   }
   remove(lp);
   snes_session_clear();
   if (v[0])
      osd_toast("%s", v);          /* over the game list */
}

static void snes_session_collect(void)
{
   size_t i;
   for (i = 0; i < sizeof(k_launch_ids) / sizeof(k_launch_ids[0]); i++)
      player_session_collect(k_launch_ids[i]);
}

static const char *console_name(fe_console_t c)
{
   return c == FE_CONSOLE_GBC ? "GBC" : c == FE_CONSOLE_GB ? "GB"
        : c == FE_CONSOLE_SNES ? "SNES" : c == FE_CONSOLE_NES ? "NES"
        : c == FE_CONSOLE_WSWAN ? "WS" : c == FE_CONSOLE_MD ? "MD"
        : c == FE_CONSOLE_SMS ? "SMS" : c == FE_CONSOLE_GG ? "GG"
        : c == FE_CONSOLE_SG ? "SG" : c == FE_CONSOLE_SCD ? "SCD" : "GBA";
}

/* ---- WonderSwan (VitAdhoc 1.4): the per-game Rotation / Vertical play /
 * Palette (in-game menu) and Settings > Display > WonderSwan smoothing, given
 * to the core (wscore.h); also called when the menu changes one. */
void app_ws_options(void)
{
   wscore_set_rotation(g_pgame.ws_rotation == PCFG_WS_ROT_HORIZONTAL
                       ? WSCORE_ROT_HORIZONTAL
                       : g_pgame.ws_rotation == PCFG_WS_ROT_VERTICAL
                       ? WSCORE_ROT_VERTICAL : WSCORE_ROT_AUTO);
   wscore_set_vertical_play(g_pgame.ws_vplay ? WSCORE_TURNED : WSCORE_UPRIGHT);
   wscore_set_mono_palette(g_pgame.ws_palette);
   wscore_set_time_source(plat_wallclock);    /* local time: no zone in libc */
   wscore_set_blend(g_pcfg.ws_blend);
   /* one core call per refresh: the vsync pacer's refresh, the timer
    * pacer's GBA frame */
   if (g_sw.pace_mode == PACE_VSYNC)
      wscore_set_display_rate(60000, 1001);
   else
      wscore_set_display_rate(16777216, 280896);
   fe_evt("ws_options rotation=%d vertical_play=%d palette=%d blend=%d",
          g_pgame.ws_rotation, g_pgame.ws_vplay, g_pgame.ws_palette,
          g_pcfg.ws_blend);
}

/* The NES Wide view setting (Settings > Display, NES profile), to the core:
 * at the game's start and when the row changes. */
void app_nes_options(void)
{
   /* Port 2 (this game's own choice; read at the load): Auto / Zapper / Controller */
   nescore_set_port2(g_pgame.on ? g_pgame.nes_port2 : NESCORE_PORT2_AUTO);
   /* (Auto gives way to the look governor's last rung: look_glue.h) */
   nescore_set_wide(boot_guard_safe() ? NESCORE_WIDE_OFF
                    : g_pcfg.nes_wide == 1 ? NESCORE_WIDE_ON
                    : g_pcfg.nes_wide == 2 || look_rung(5) ? NESCORE_WIDE_OFF
                    : NESCORE_WIDE_AUTO);
   gbmux_set_pal_smooth(g_pcfg.nes_pal_smooth && !boot_guard_safe());
   /* Ambient glow off: the wide view's unknown sides are black bars, not a
    * blurred glow of the picture's own edges */
   nescore_set_soft_edge(g_pcfg.glow > 0 && !g_overlay_name[0]);
   fe_evt("nes_options wide=%d pal_smooth=%d soft_edge=%d", g_pcfg.nes_wide,
          g_pcfg.nes_pal_smooth, g_pcfg.glow > 0 && !g_overlay_name[0]);
}

/* The crash-loop guard (boot_guard.h): which risky features are on for a
 * game of `console` now. */
static unsigned guard_risky(int console)
{
   unsigned r = 0;
   if (g_sw.handoff >= 0 ? g_sw.handoff != 0 : g_pcfg.smooth_handoff)
      r |= BG_RISK_HANDOFF;
   if (strstr(core4_status(), "in use"))
      r |= BG_RISK_CORE4;
   if (console == FE_CONSOLE_NES ? g_pcfg.nes_wide != 2
                                 : g_pcfg.wide != 0)
      r |= BG_RISK_WIDE;
   if (g_pcfg.quality != PCFG_QUALITY_ORIGINAL)
      r |= BG_RISK_QUALITY;
   if (g_pcfg.steady_pacing)
      r |= BG_RISK_STEADY;
   return r;
}

/* The ambient look in force: nothing at Ambient glow 0 or under a screen
 * overlay, else the source (art, else the game's frame), or still art where
 * the look governor took the blurred game frame away (its first rung). */
static int app_glow_on(void)
{
   return g_pcfg.glow > 0 && !g_overlay_name[0];
}

static int app_ambient_mode(void)
{
   if (!app_glow_on())
      return PCFG_AMB_OFF;
   return look_rung(0) && g_pcfg.ambient == PCFG_AMB_ART_GAME ? PCFG_AMB_ART
                                                              : g_pcfg.ambient;
}

/* ---- Quick response (ahead_glue.h): run-ahead by one frame, Game Boy / Game Boy Color / NES / WonderSwan ----------------------------
 * The mode of this game: vita.ini quick_response (a launch's override; the twin's GBADHOC_AHEAD sets it), else the game's own choice
 * (games/<ROM>.ini), else Settings > Gameplay > Quick response, else the console's default.  The crash-loop guard turns it off. */
static int g_quick_ini = -1;
static int g_ahead_began;                /* ahead_begin has run for this game */
static int g_game_console;               /* (defined below) */

/* The default per console: Auto where a run-ahead frame (about twice a plain one, docs/PERFORMANCE.md) leaves room on the model,
 * Off where it does not.  The GBA's frame, state and translation cache do not leave it: Off, and not offered. */
int app_quick_default(int console)
{
   switch (console)
   {
      case FE_CONSOLE_GB:
      case FE_CONSOLE_GBC:
      case FE_CONSOLE_NES:
         return AHEAD_MODE_AUTO;
      default:
         return AHEAD_MODE_OFF;
   }
}

int app_quick_supported(int console)
{
   return console == FE_CONSOLE_GB || console == FE_CONSOLE_GBC ||
          console == FE_CONSOLE_NES || console == FE_CONSOLE_WSWAN;
}

int app_quick_effective(int console)
{
   if (!app_quick_supported(console) || boot_guard_safe())
      return AHEAD_MODE_OFF;
   if (g_quick_ini >= 0 && g_quick_ini <= 2)
      return g_quick_ini;
   if (g_pgame.on && g_pgame.quick >= 0)
      return g_pgame.quick;
   if (g_pcfg.quick_response >= 0)
      return g_pcfg.quick_response;
   return app_quick_default(console);
}

/* The game starts, or the row changed: the governor hears the mode.  A frame is 1e6 / the console's rate. */
void app_quick_options(void)
{
   const int console = (int)g_game_console;
   const int mode = app_quick_effective(console);
   if (console < 0)
      return;                  /* the game list: the setting is only kept */
   if (!g_ahead_began)
   {
      /* first guess for the cost of a run-ahead frame: two frames, a save and a load (measured: docs/PERFORMANCE.md) */
      ahead_begin(mode, (uint32_t)(g_frame_ns / 1000u), 230, 600);
      g_ahead_began = 1;
   }
   else
      ahead_set_mode(mode);
   fe_evt("quick_response mode=%s supported=%d", mode == AHEAD_MODE_OFF ? "off" : mode == AHEAD_MODE_AUTO ? "auto" : "on",
          app_quick_supported(console));
}

/* No pass of play may run ahead when ... (fe_host.c also refuses a machine that cannot).  Nor with the Zapper: the gun's
 * light is timed against the frame the core is drawing and is not part of a state, so a frame run ahead and taken back
 * would leave the game a light from a frame that never was. */
static int zapper_active(void);
static int app_ahead_blocked(int session, int local, int steady_on, int rewinding)
{
   return g_ff.on || session || local || g_sw.link_bench || link_owns_picture() || rewinding || steady_on || zapper_active() ||
          ui_active() || !fe_host_ahead_possible() || (ahead_mode() == AHEAD_MODE_AUTO && !ho_active());
}

/* Smooth hand-over switched in Settings: the game loop asks again next
 * pass (g_ho_want), the mailbox empties before it is turned off. */
static int g_ho_want;              /* (defined with the hand-over below) */
void app_handoff_options(void)
{
   boot_guard_release();              /* the row was changed: theirs again */
   g_ho_want = -1;
}

/* Steady pacing: the refresh it measures against, and on or off. */
static int g_steady_at_boot;           /* the call is the game's start, not the row */
void app_steady_options(void)
{
   uint32_t budget = g_sw.pace_mode == PACE_VSYNC && plat_refresh_mhz()
                   ? (uint32_t)(1000000000ull / plat_refresh_mhz())
                   : (uint32_t)(g_frame_ns / 1000u);
   if (!g_steady_at_boot)
      boot_guard_release();            /* the row was changed: theirs again */
   if (g_game_console == FE_CONSOLE_WSWAN)
      steady_config_wswan(budget);
   else
      steady_config(budget);
   steady_enable(g_pcfg.steady_pacing && !boot_guard_safe());
   fe_evt("steady_options on=%d budget_us=%u safe=%d",
          g_pcfg.steady_pacing && !boot_guard_safe(), (unsigned)budget,
          boot_guard_safe());
}

/* The first time each layout shows in a session (the game turned the
 * console, or the menu did): how to hold it and what the buttons are now.
 * The picture and the buttons changed together, in the same frame. */
static unsigned g_steady_half_passes;   /* passes drawn 1 of 2 (census) */

static void ws_layout_hint(void)
{
   static unsigned seen_changes = ~0u;
   static unsigned told;                 /* bit per WSCORE_SHOW_* */
   unsigned ch = wscore_layout_changes();
   int show = wscore_showing();
   if (ch == seen_changes)
      return;
   seen_changes = ch;
   fe_evt("ws_layout show=%d changes=%u", show, ch);
   if (ch == 0 || (told & (1u << show)))
      return;
   told |= 1u << show;
   if (show == WSCORE_SHOW_UPRIGHT)
      toast_now(tr("toast.vertical_the_d_pad_turns_with"));
   else if (show == WSCORE_SHOW_TURNED)
      toast_now(tr("toast.vertical_turn_the_vita_left_l"));
   else
      toast_now(tr("toast.horizontal_circle_a_cross_b"));
}

/* The WonderSwan's buttons this frame: the Vita's own (the layout follows
 * the picture's rotation, wswan/frontend/layout.h), not the control map. */
static unsigned ws_buttons(unsigned pad)
{
   unsigned b = 0;
   if (pad & PSP_CTRL_UP) b |= WSCORE_UP;
   if (pad & PSP_CTRL_DOWN) b |= WSCORE_DOWN;
   if (pad & PSP_CTRL_LEFT) b |= WSCORE_LEFT;
   if (pad & PSP_CTRL_RIGHT) b |= WSCORE_RIGHT;
   if (pad & PSP_CTRL_CROSS) b |= WSCORE_CROSS;
   if (pad & PSP_CTRL_CIRCLE) b |= WSCORE_CIRCLE;
   if (pad & PSP_CTRL_SQUARE) b |= WSCORE_SQUARE;
   if (pad & PSP_CTRL_TRIANGLE) b |= WSCORE_TRIANGLE;
   if (pad & PSP_CTRL_LTRIGGER) b |= WSCORE_L;
   if (pad & PSP_CTRL_RTRIGGER) b |= WSCORE_R;
   if (pad & PSP_CTRL_START) b |= WSCORE_START;
   return b;
}

static const char *base_name(const char *path)
{
   const char *s = strrchr(path, '/');
   const char *c = strrchr(path, ':');
   if (c && (!s || c > s))
      s = c;
   return s ? s + 1 : path;
}

/* A plat pad in the PSP's bit layout, the left stick folded into the d-pad:
 * what pspcompat_pad() makes of the first pad, for a second one. */
static unsigned pad_psp_bits(const plat_pad *p)
{
   unsigned b = p->buttons & 0xFFFFu;
   int dx = (int)p->lx - 128, dy = (int)p->ly - 128;
   if (dx < -PSPCOMPAT_STICK_DEADZONE) b |= PSP_CTRL_LEFT;
   if (dx >  PSPCOMPAT_STICK_DEADZONE) b |= PSP_CTRL_RIGHT;
   if (dy < -PSPCOMPAT_STICK_DEADZONE) b |= PSP_CTRL_UP;
   if (dy >  PSPCOMPAT_STICK_DEADZONE) b |= PSP_CTRL_DOWN;
   return b;
}

/* ---- THE NES ZAPPER on the front touch screen (zapper_map.h) -------------------
 *
 * A NES game that uses the Zapper (the core's game database lists them: Duck
 * Hunt, Hogan's Alley, Wild Gunman, Gumshoe and the rest; Settings > THIS GAME >
 * Port 2 can force it or switch it off) takes the front touch screen as its
 * gun: a finger on the picture aims, and for as long as it is down the
 * trigger is pulled.  The screen is then the gun's alone -- a tap does not
 * open the menu (Start + Select does) -- and nothing is drawn for it. */
static int zapper_active(void)
{
   return g_game_console == FE_CONSOLE_NES && nescore_zapper_active();
}

static int g_zap_told = -1, g_zap_trig;     /* what the log has been told (harness) */
/* A game looks for the gun's light in the frames AFTER the trigger (the core
 * shows it the pull for about five frames, then the game blanks the picture
 * and draws its targets white), and a tap of the screen is shorter than that:
 * the gun stays where the finger was for this many frames after it lifts. */
#define ZAP_AIM_FRAMES 20
static int g_zap_x = -1, g_zap_y = -1, g_zap_keep;

static void zapper_frame(void)
{
   pc_touch t;
   int nx = -1, ny = -1, trig = 0;
   pspcompat_touch(&t);
   if (g_tap.wait && !t.down)          /* (touch_tap does this too, but not with */
      g_tap.wait = 0;                  /* the menus' touch switched off)         */
   if (t.down && !g_tap.wait)          /* (not the finger that closed the menu) */
   {
      vid_rect_t r;
      int row0 = 0, rows = (int)g_show.h;
      vid_picture_rect(g_show.w, g_show.h, &r);
      vid_picture_rows(g_show.w, g_show.h, &row0, &rows);   /* (4x crop shows the middle rows) */
      vid_picture_unwarp(g_show.w, g_show.h, &t.nx, &t.ny);  /* (CRT curve) */
      trig = 1;
      (void)zapper_map(t.nx, t.ny, r.x, r.y, r.w, r.h, (int)g_show.w,
                       rows, (int)nescore_top() + row0, &nx, &ny);
      g_zap_x = nx;
      g_zap_y = ny;
      g_zap_keep = ZAP_AIM_FRAMES;
   }
   else if (g_zap_keep > 0 && !g_tap.wait)
   {
      nx = g_zap_x;
      ny = g_zap_y;
      if (--g_zap_keep == 0)
         fe_evt("zapper aim_off x=%d y=%d", nx, ny);
   }
   else
      g_zap_keep = 0;
   nescore_set_zapper(nx, ny, trig);
   if (trig != g_zap_trig)
   {
      g_zap_trig = trig;
      fe_evt("zapper trigger=%d x=%d y=%d", trig, nx, ny);
   }
}

/* ---- THE REAR TOUCH PANEL (ctl_map.h CTL_REAR_*) --------------------------
 *
 * Settings > Controls > Rear touch panel (this game's own choice first): the
 * panel's four corners are inputs that Button mapping gives to any action.
 * They are read here, beside the pad, and only join it as CTL_REAR_* bits
 * while the setting is on: with it off the panel is not read at all, so the
 * fingers that rest on the back cannot get into a binding being captured.
 * Nothing is bound to them by default. */
static int rear_wanted(void)
{
   if (g_pgame.on && g_pgame.rear >= 0)
      return g_pgame.rear;
   return g_pcfg.rear_touch;
}

static unsigned rear_pad(void)
{
   plat_touch_pt pt[4];
   int x[4], y[4], i, n;
   if (!rear_wanted())
      return 0;
   n = plat_rear_points(pt, 4);
   for (i = 0; i < n; i++)
   {
      x[i] = pt[i].x;
      y[i] = pt[i].y;
   }
   return ctl_rear_zones(x, y, n);
}

/* The pad as the app reads it: the buttons, and the rear corners. */
static unsigned pad_now(void)
{
   return pspcompat_pad() | rear_pad();
}

/* The WonderSwan takes the Vita's own buttons, not the control map: a corner
 * bound to a game button presses what that button's own key presses there.
 * WonderSwan A is Circle and B is Cross (unlike the Vita's default West A/B). */
static unsigned ws_rear_keys(unsigned pad)
{
   unsigned b = 0;
   int a;
   if (!(pad & CTL_REAR_ALL))
      return 0;
   for (a = CTL_GAME_A; a < CTL_GAME_COUNT; a++)
   {
      unsigned bind = g_pcfg.controls.bind[a];
      if ((bind & CTL_REAR_ALL) && (pad & bind) == bind)
      {
         if (a == CTL_GAME_A)
            b |= PSP_CTRL_CIRCLE;
         else if (a == CTL_GAME_B)
            b |= PSP_CTRL_CROSS;
         else
            b |= ctl_default(a);
      }
   }
   return b;
}

/* ---- SENSOR CARTRIDGES (frontend-common/fe_sensor.h) --------------------------
 *
 * Boktai's light sensor, WarioWare: Twisted!'s gyro, Yoshi Topsy-Turvy's and
 * Kirby Tilt 'n' Tumble's tilt sensors read the Vita: its motion sensor
 * (turning it, tilting it) or, when the player chooses or the console has
 * none (a PS TV), the right stick; the light is a setting.  The game's
 * Settings > THIS GAME rows (config_psp.h pcfg_game) say how.  One reading
 * a frame goes to the core (fe_host_sensor_set); while the right stick is
 * the sensor it is nothing else (rewind, fast forward, the cheat button and
 * the local link's view switch keep their buttons). */
static unsigned g_sensor_kinds;      /* fe_host_sensor_kinds() of the game */
static int      g_sensor_motion;     /* 1 sampling, -1 no sensor, 0 not asked */
static int      g_sensor_auto_level; /* this session's level: the first hold */
static float    g_sensor_lr, g_sensor_ld;
static uint32_t g_sensor_shown;      /* last reading in the log */
static unsigned g_sensor_logged_at;

#define SENSOR_TILTS (FE_SENSOR_TILT | FE_SENSOR_MBC7)
#define SENSOR_MOVES (FE_SENSOR_GYRO | SENSOR_TILTS)

static int sensor_owns_stick(void)
{
   return (g_sensor_kinds & SENSOR_MOVES) &&
          (g_pgame.sensor_mode == PCFG_SENSOR_STICK || g_sensor_motion < 0);
}

/* A stick axis, -1 .. 1, with a dead centre. */
static float sensor_stick(uint8_t v)
{
   float d = (float)v - 128.0f;
   const float dead = 24.0f;
   if (d > -dead && d < dead)
      return 0.0f;
   d = d > 0 ? (d - dead) / (127.0f - dead) : (d + dead) / (128.0f - dead);
   return d > 1.0f ? 1.0f : d < -1.0f ? -1.0f : d;
}

/* Boktai's sun: the setting's level, or the clock's (dark at night, full
 * at noon). */
static int sensor_sun_level(void)
{
   if (g_pgame.sunlight != PCFG_SUN_CLOCK)
      return g_pgame.sunlight;
   {
      long t = (long)(plat_wallclock() % 86400);
      float h = (float)t / 3600.0f, v;
      if (h < 6.0f || h >= 18.0f)
         return 0;
      v = 10.0f * (1.0f - (h - 12.0f) * (h - 12.0f) / 36.0f);
      return fe_sensor_clamp(fe_sensor_round(v), 0, 10);
   }
}

static void sensor_game_begin(void)
{
   g_sensor_kinds = fe_host_sensor_kinds();
   g_sensor_motion = 0;
   g_sensor_auto_level = 0;
   g_sensor_shown = 0;
   g_sensor_logged_at = 0;
   if (g_sensor_kinds & SENSOR_MOVES)
      g_sensor_motion = plat_motion_enable(1) == 0 ? 1 : -1;
   if (g_sensor_kinds)
      fe_evt("sensor_begin kinds=%u motion=%d mode=%d sens=%d rev=%d sun=%d "
             "level=%d", g_sensor_kinds, g_sensor_motion, g_pgame.sensor_mode,
             g_pgame.sensor_sens, g_pgame.sensor_rev, g_pgame.sunlight,
             g_pgame.level_set);
}

static void sensor_game_end(void)
{
   if (g_sensor_motion > 0)
      plat_motion_enable(0);
   g_sensor_motion = 0;
   g_sensor_kinds = 0;
}

/* Settings > THIS GAME > Level: the way the Vita is held now counts as
 * level from here on (and is kept for the game). */
int ui_host_sensor_level(void)
{
   plat_motion m;
   if (!(g_sensor_kinds & SENSOR_TILTS) || g_sensor_motion <= 0 ||
       plat_motion_read(&m) != 0)
      return -1;
   g_pgame.level_set = 1;
   g_pgame.level_right = fe_sensor_clamp(fe_sensor_round(m.right_g * 1000.0f),
                                         -2000, 2000);
   g_pgame.level_down = fe_sensor_clamp(fe_sensor_round(m.down_g * 1000.0f),
                                        -2000, 2000);
   fe_evt("sensor_level right=%d down=%d", g_pgame.level_right,
          g_pgame.level_down);
   return 0;
}

static void sensor_frame(const plat_pad *pp)
{
   uint32_t reading;
   if (!g_sensor_kinds)
      return;
   if (g_sensor_kinds & FE_SENSOR_SOLAR)
      reading = fe_sensor_solar(sensor_sun_level());
   else
   {
      float right = 0.0f, down = 0.0f, rate = 0.0f;
      float gain = g_pgame.sensor_sens == PCFG_SENS_LOW ? 0.6f :
                   g_pgame.sensor_sens == PCFG_SENS_HIGH ? 1.6f : 1.0f;
      plat_motion m;
      if (sensor_owns_stick())
      {
         /* Right = the right side down / a clockwise turn; up = the top
          * edge down (tipping the console away). */
         right = sensor_stick(pp->rx);
         down = sensor_stick(pp->ry);
         rate = -right * 5.0f;
      }
      else if (g_sensor_motion > 0 && plat_motion_read(&m) == 0)
      {
         if (!g_pgame.level_set && !g_sensor_auto_level)
         {
            /* No level kept for this game: the hold it started in. */
            g_sensor_auto_level = 1;
            g_sensor_lr = m.right_g;
            g_sensor_ld = m.down_g;
         }
         right = m.right_g - (g_pgame.level_set
                              ? (float)g_pgame.level_right / 1000.0f
                              : g_sensor_lr);
         down = m.down_g - (g_pgame.level_set
                            ? (float)g_pgame.level_down / 1000.0f
                            : g_sensor_ld);
         rate = m.rate_z;
      }
      right *= gain;
      down *= gain;
      rate *= gain;
      if (g_pgame.sensor_rev)
      {
         right = -right;
         down = -down;
         rate = -rate;
      }
      reading = (g_sensor_kinds & FE_SENSOR_GYRO) ? fe_sensor_gyro(rate) :
                (g_sensor_kinds & FE_SENSOR_TILT) ? fe_sensor_tilt(right, down) :
                fe_sensor_mbc7(right, down);
   }
   fe_host_sensor_set(reading);
   {
      unsigned f = fe_host_frame_count();
      if (reading != g_sensor_shown && f - g_sensor_logged_at >= 30)
      {
         g_sensor_shown = reading;
         g_sensor_logged_at = f;
         fe_evt("sensor_reading kinds=%u value=%08x stick=%d", g_sensor_kinds,
                (unsigned)reading, sensor_owns_stick());
      }
   }
}

/* ---- GAME BOY CAMERA and GAME BOY PRINTER ------------------------------------
 *
 * The Camera cartridge looks at a 128x112 grey picture (gbcore.h
 * gbcore_set_camera_image), published each time there is a new one: the front
 * or back camera (plat_camera_*), or camera.png from the data folder (also
 * what a console with no camera, or the twin, falls back to); with neither,
 * the core shows its own test picture.  Settings > THIS GAME > Camera
 * chooses; the game's file keeps it.
 *
 * The Printer's finished strips (fe_host_gb_print_take) are written to
 * prints/<game>-<date>-<n>.png in the game's colours, and a toast says so. */
static int      g_cam_game;          /* the running game is a Game Boy Camera */
static int      g_cam_mode = -1;     /* PCFG_CAM_* the picture comes from now  */
static int      g_cam_dev;           /* the Vita's camera is running           */
static int      g_cam_have;          /* g_cam_pic holds a picture              */
static uint8_t  g_cam_pic[FE_GBCAM_W * FE_GBCAM_H];

static int gbcam_load_file(void)
{
   char path[APP_PATH_CAP];
   FILE *f;
   long n = 0;
   unsigned char *buf, *px;
   int w = 0, h = 0, c = 0, i;
   static unsigned char *grey;
   if (path_fmt(path, sizeof(path), "%s/camera.png", g_app_root) != 0 ||
       file_size(path, &n) != 0 || n <= 0 || n > 8 * 1024 * 1024)
      return -1;
   buf = (unsigned char *)malloc((size_t)n);
   if (!buf)
      return -1;
   f = fopen(path, "rb");
   if (!f || fread(buf, 1, (size_t)n, f) != (size_t)n)
   {
      if (f)
         fclose(f);
      free(buf);
      return -1;
   }
   fclose(f);
   px = stbi_load_from_memory(buf, (int)n, &w, &h, &c, 4);
   free(buf);
   if (!px || w < 1 || h < 1 || w > 4096 || h > 4096)
   {
      if (px)
         stbi_image_free(px);
      return -1;
   }
   grey = (unsigned char *)realloc(grey, (size_t)w * (size_t)h);
   if (!grey)
   {
      stbi_image_free(px);
      return -1;
   }
   for (i = 0; i < w * h; i++)
      grey[i] = (unsigned char)((px[i * 4] * 77 + px[i * 4 + 1] * 150 +
                                 px[i * 4 + 2] * 29) >> 8);
   stbi_image_free(px);
   fe_gbcam_fit(grey, w, h, w, 0, g_cam_pic);
   free(grey);
   grey = NULL;
   return 0;
}

/* The Vita's camera runs only while the game is taking pictures: it opens on
 * the first capture the game starts, and is let go after CAM_IDLE_FRAMES
 * without another (a camera game sitting in its menus draws nothing from
 * the battery).  A capture that finds it closed uses the last picture. */
#define CAM_IDLE_FRAMES  120         /* about 2 s */
#define CAM_RETRY_FRAMES 120         /* cooldown after a transient camera error */
static int      g_cam_lazy;          /* the source is the Vita's camera, open or not */
static int      g_cam_want;          /* a capture was started since it closed */
static unsigned g_cam_req;           /* fe_host_gbcam_requests() last seen */
static unsigned g_cam_last;          /* frame of the last capture start */
static unsigned g_cam_retry_until;   /* cooldown deadline after transient read error */
static int      g_cam_retry_wait;    /* 1 while backing off before retrying open */

static void gbcam_game_end(void)
{
   if (g_cam_dev)
      plat_camera_close();
   g_cam_dev = 0;
   g_cam_lazy = 0;
   g_cam_want = 0;
   g_cam_game = 0;
   g_cam_have = 0;
   g_cam_mode = -1;
   g_cam_retry_until = 0;
   g_cam_retry_wait = 0;
}

/* The console slept: the camera does not come back by itself.  Let go of it
 * and let the next capture start the chosen source again (gbcam_frame). */
static void gbcam_resume(void)
{
   if (!g_cam_game)
      return;
   if (g_cam_dev)
      plat_camera_close();
   g_cam_dev = 0;
   g_cam_mode = -1;
   g_cam_retry_until = 0;
   g_cam_retry_wait = 0;
   fe_evt("camera_resume");
}

static void gbcam_game_begin(void)
{
   gbcam_game_end();
   g_cam_game = fe_host_gbcam_present() ? 1 : 0;
   g_cam_req = fe_host_gbcam_requests();
   if (g_cam_game)
      fe_evt("camera_game mode=%d", g_pgame.camera);
}

static void gbcam_frame(void)
{
   int fresh = 0;
   const unsigned now = fe_host_frame_count();
   const unsigned req = g_cam_game ? fe_host_gbcam_requests() : 0;
   if (!g_cam_game)
      return;
   if (req != g_cam_req)
   {
      g_cam_req = req;
      g_cam_last = now;
      g_cam_want = 1;
   }
   if (g_pgame.camera != g_cam_mode)
   {
      /* a new source: stop the old one; a camera starts at the next capture,
       * a file or nothing is read now */
      const int mode = g_pgame.camera;
      if (g_cam_dev)
         plat_camera_close();
      g_cam_dev = 0;
      g_cam_mode = mode;
      g_cam_have = 0;
      g_cam_retry_until = 0;
      g_cam_retry_wait = 0;
      g_cam_lazy = mode != PCFG_CAM_FILE;
      if (!g_cam_lazy)
      {
         g_cam_have = gbcam_load_file() == 0;
         fresh = 1;
         if (!g_cam_have)
            toast_now(tr("toast.camera_png_not_found_using_a_test"));
      }
      fe_evt("camera_source mode=%d device=%d file=%d", mode, g_cam_lazy, g_cam_have);
   }
   if (g_cam_retry_wait && (int)(now - g_cam_retry_until) >= 0)
      g_cam_retry_wait = 0;
   if (g_cam_lazy && !g_cam_dev && g_cam_want && !g_cam_retry_wait)
   {
      g_cam_dev = plat_camera_open(g_cam_mode == PCFG_CAM_BACK) == 0;
      if (!g_cam_dev)
      {
         /* none here, or it would not start: camera.png or a test picture */
         g_cam_lazy = 0;
         toast_now(tr("toast.no_camera_using_camera_png_or_a"));
         g_cam_have = gbcam_load_file() == 0;
         fresh = 1;
         fe_evt("camera_source mode=%d device=0 file=%d", g_cam_mode, g_cam_have);
      }
      else
         g_cam_last = now;
   }
   if (g_cam_dev)
   {
      const int rc = plat_camera_read(g_cam_pic, g_cam_mode == PCFG_CAM_FRONT);
      if (rc == 0)
      {
         g_cam_have = 1;
         fresh = 1;
      }
      else if (rc < 0)
      {
         plat_camera_close();
         g_cam_dev = 0;
         /* Transient camera error: back off for 2 s instead of disabling the
          * camera for the whole session. */
         g_cam_retry_until = now + CAM_RETRY_FRAMES;
         g_cam_retry_wait = 1;
         toast_now(tr("toast.the_camera_stopped"));
         fe_evt("camera_stopped");
      }
      if (g_cam_dev && now - g_cam_last >= CAM_IDLE_FRAMES)
      {
         plat_camera_close();
         g_cam_dev = 0;
         g_cam_want = 0;
         fe_evt("camera_idle");
      }
   }
   if (fresh && g_cam_have)
      fe_host_gbcam_frame(g_cam_pic);
}

/* A finished strip is copied and written to its PNG by the worker the clip
 * export uses (plat_job_*), so the game does not stop for it; the frame loop
 * collects the result and shows the toast.  While the clip export holds the
 * worker the strip waits (copied) and is started when it is free. */
static struct
{
   uint8_t *shades;                /* the strip, w*h bytes (0 paper .. 3) */
   int      w, h;
   uint32_t colour[4];
   char     stem[80];
   int      year, mon, day;
   int      state;                 /* 0 none, 1 waiting, 2 running, 3 finished */
   int      ok;
   char     path[APP_PATH_CAP];
} g_pr;

static void gbprint_job(void *arg)
{
   char dir[APP_PATH_CAP], path[APP_PATH_CAP];
   uint8_t *rgb;
   unsigned n;
   int ok = 0;
   (void)arg;
   g_pr.path[0] = '\0';
   rgb = (uint8_t *)malloc((size_t)g_pr.w * (size_t)g_pr.h * 3);
   if (rgb)
   {
      for (n = 0; n < (unsigned)(g_pr.w * g_pr.h); n++)
      {
         const uint32_t c = g_pr.colour[g_pr.shades[n] & 3];
         rgb[n * 3 + 0] = (uint8_t)(c >> 16);
         rgb[n * 3 + 1] = (uint8_t)(c >> 8);
         rgb[n * 3 + 2] = (uint8_t)c;
      }
      if (path_fmt(dir, sizeof(dir), "%s/prints", g_app_root) == 0)
         mkdir(dir, 0777);
      for (n = 1; n < 1000 && dir[0]; n++)
      {
         if (path_fmt(path, sizeof(path), "%s/%s-%04d%02d%02d-%u.png", dir,
                      g_pr.stem, g_pr.year, g_pr.mon, g_pr.day, n) != 0)
            break;
         if (file_size(path, NULL) != 0)
         {
            ok = stbi_write_png(path, g_pr.w, g_pr.h, 3, rgb, g_pr.w * 3);
            if (ok)
               snprintf(g_pr.path, sizeof(g_pr.path), "%s", path);
            break;
         }
      }
      free(rgb);
   }
   g_pr.ok = ok;
   __atomic_store_n(&g_pr.state, 3, __ATOMIC_RELEASE);
}

static void gbprint_done(void)
{
   fe_evt("gb_print_saved ok=%d file=%s w=%d h=%d", g_pr.ok,
          g_pr.ok ? g_pr.path : "", g_pr.w, g_pr.h);
   toast_now(g_pr.ok ? tr("toast.printed_saved_to_prints") : tr("toast.print_could_not_be_saved"));
   free(g_pr.shades);
   g_pr.shades = NULL;
   g_pr.state = 0;
}

static void gbprint_frame(void)
{
   int w = 0, h = 0;
   const uint8_t *strip;
   fe_host_gb_printer_set(g_pcfg.gb_printer);
   if (__atomic_load_n(&g_pr.state, __ATOMIC_ACQUIRE) == 3)
   {
      (void)plat_job_join(1000000);       /* it has finished: collect it */
      gbprint_done();
   }
   if (g_pr.state == 0)
   {
      strip = fe_host_gb_print_take(&w, &h);
      if (strip && w > 0 && h > 0)
      {
         time_t now = plat_wallclock();
         struct tm tm;
         char *dot;
         g_pr.shades = (uint8_t *)malloc((size_t)w * (size_t)h);
         if (!g_pr.shades)
         {
            fe_evt("gb_print_saved ok=0 file= w=%d h=%d", w, h);
            toast_now(tr("toast.print_could_not_be_saved"));
            return;
         }
         memcpy(g_pr.shades, strip, (size_t)w * (size_t)h);
         g_pr.w = w;
         g_pr.h = h;
         fe_host_gb_print_colours(g_pr.colour);
         snprintf(g_pr.stem, sizeof(g_pr.stem), "%s", base_name(g_game.rom_path));
         dot = strrchr(g_pr.stem, '.');
         if (dot && dot != g_pr.stem)
            *dot = '\0';
         memset(&tm, 0, sizeof(tm));
         gmtime_r(&now, &tm);         /* plat_wallclock is local time already */
         g_pr.year = tm.tm_year + 1900;
         g_pr.mon = tm.tm_mon + 1;
         g_pr.day = tm.tm_mday;
         g_pr.state = 1;
      }
   }
   if (g_pr.state == 1)
   {
      g_pr.state = 2;
      if (plat_job_start(gbprint_job, NULL) != 0)
      {
         g_pr.state = 1;
         if (!clip_export_busy())
         {
            /* no worker to be had: write it here */
            g_pr.state = 2;
            gbprint_job(NULL);
         }
      }
   }
}

/* The end of the program: let a print in flight finish. */
static void gbprint_stop(void)
{
   if (g_pr.state == 2 || g_pr.state == 3)
   {
      (void)plat_job_join(3000000);
      if (__atomic_load_n(&g_pr.state, __ATOMIC_ACQUIRE) == 3)
         gbprint_done();
   }
   free(g_pr.shades);
   g_pr.shades = NULL;
   g_pr.state = 0;
}

/* ---- PLAY TIME (play_log.h) ---------------------------------------------------
 *
 * A session is counted when a game has started; the time played is the
 * game loop's wall time outside the menus, a step of more than a quarter of
 * a second (a suspended console, a long card write) not counted.  Written
 * when the session begins, every five minutes of play and when it ends. */
static struct
{
   char     name[APP_PATH_CAP];
   int      on;
   uint64_t t_last, acc_us;
} g_play;

/* The game list's name for a game: under roms/, the path below it; in an
 * extra folder, the whole path (rom_entry.name, favourites.txt). */
static void play_name_of(const char *rom_path, char *out, size_t cap)
{
   size_t n = strlen(g_app_rom_dir);
   if (!strncmp(rom_path, g_app_rom_dir, n) && rom_path[n] == '/')
      snprintf(out, cap, "%s", rom_path + n + 1);
   else
      snprintf(out, cap, "%s", rom_path);
}

static void play_flush(void)
{
   uint32_t secs = (uint32_t)(g_play.acc_us / 1000000u);
   if (!g_play.on)
      return;
   g_play.acc_us -= (uint64_t)secs * 1000000u;
   if (secs)
      play_log_add(g_play.name, (uint32_t)plat_wallclock(), secs, 0);
   (void)play_log_save();
}

static void play_begin(const char *rom_path)
{
   play_name_of(rom_path, g_play.name, sizeof(g_play.name));
   g_play.on = 1;
   g_play.t_last = plat_time_us();
   g_play.acc_us = 0;
   play_log_add(g_play.name, (uint32_t)plat_wallclock(), 0, 1);
   (void)play_log_save();
}

/* Returns the play this iteration added (us). */
static uint64_t play_tick(void)
{
   uint64_t now = plat_time_us(), dt;
   if (!g_play.on)
      return 0;
   dt = now - g_play.t_last;
   g_play.t_last = now;
   if (dt >= 250000u || ui_active())
      return 0;
   g_play.acc_us += dt;
   if (g_play.acc_us >= 300000000u)
      play_flush();
   return dt;
}

static void play_end(void)
{
   const play_rec *r;
   if (!g_play.on)
      return;
   play_flush();
   r = play_log_get(g_play.name);
   fe_evt("play_end secs=%u count=%u", r ? (unsigned)r->secs : 0,
          r ? (unsigned)r->count : 0);
   g_play.on = 0;
}

/* ---- WHERE YOU LEFT OFF (state_slots.h psp_state_resume_path) -----------------
 *
 * A state of the running game kept fresh beside its slots, which the game
 * list's Continue loads: taken when the game is left, after every two
 * minutes of play, and half a second after an in-game save has changed the
 * battery -- so Continue never lands before a save the player made.  The
 * Vita gives an app no notice before LiveArea closes it; this is why the
 * point is kept up to date as the game is played.
 *
 * Taken on the frame thread into memory (fe_host_state_mem_save: no card
 * I/O, a millisecond), written by the I/O worker (resume_worker) the way a
 * state slot is: temp file, the old one aside, the new one in.  Never in a
 * link session (the partner's machine is part of the moment), during a
 * rewind, or with the menu up. */
/* Which patch the running game has (patched/<file>.key's line; "" none):
 * kept beside its Continue point, so a point made with one patch is not
 * loaded into the game with another, or with none. */
static char g_patch_key[200];
#define RES_CAP (448u * 1024u)
#define RES_EVERY_US (120u * 1000000u)
static uint8_t g_res_mem[RES_CAP];
static struct
{
   char     path[APP_PATH_CAP];
   int      on;
   volatile int slot;            /* 0 empty, 1 ready, 2 being written */
   volatile size_t len;
   uint64_t play_us;             /* play since the last capture */
   uint32_t bat_gen;
   unsigned bat_wait;            /* frames until a battery change is taken */
   unsigned taken, written, failed;
   /* What the writer did, for the log: the log has one producer, the
    * frame thread (resume_log), and the writer may be the I/O worker. */
   volatile unsigned wseq;
   volatile int wrc;
   volatile size_t wlen;
   unsigned logged;
} g_res;

static int res_write(const uint8_t *data, size_t len)
{
   char tmp[APP_PATH_CAP + 8], old[APP_PATH_CAP + 8];
   FILE *f;
   int ok, had;
   if (path_fmt(tmp, sizeof(tmp), "%s.tmp", g_res.path) != 0 ||
       path_fmt(old, sizeof(old), "%s.old", g_res.path) != 0)
      return -1;
   f = fopen(tmp, "wb");
   if (!f)
      return -1;
   ok = fwrite(data, 1, len, f) == len;
   ok &= fclose(f) == 0;
   if (!ok)
   {
      remove(tmp);
      return -1;
   }
   /* rename() over an existing file is refused on the Vita's card */
   f = fopen(g_res.path, "rb");
   had = f != NULL;
   if (f)
      fclose(f);
   remove(old);
   if (had && rename(g_res.path, old) != 0)
   {
      remove(tmp);
      return -1;
   }
   if (rename(tmp, g_res.path) != 0)
   {
      if (had)
         rename(old, g_res.path);
      remove(tmp);
      return -1;
   }
   remove(old);
   /* ...and which patch the game had (g_patch_key): resume_patch_ok */
   if (path_fmt(tmp, sizeof(tmp), "%s.pt", g_res.path) == 0 &&
       (f = fopen(tmp, "wb")) != NULL)
   {
      fputs(g_patch_key[0] ? g_patch_key : "-\n", f);
      fclose(f);
   }
   return 0;
}

/* The I/O worker's part (io_step); also run in place when there is none. */
static void resume_worker(void)
{
   int rc;
   if (!__sync_bool_compare_and_swap(&g_res.slot, 1, 2))
      return;
   rc = res_write(g_res_mem, g_res.len);
   if (rc == 0) g_res.written++; else g_res.failed++;
   g_res.wrc = rc;
   g_res.wlen = g_res.len;
   __sync_synchronize();
   g_res.wseq++;
   __sync_synchronize();
   g_res.slot = 0;
}

/* The frame thread's: say what the writer did since the last call. */
static void resume_log(void)
{
   unsigned seq = g_res.wseq;
   __sync_synchronize();
   if (seq == g_res.logged)
      return;
   g_res.logged = seq;
   fe_evt("resume_write size=%u rc=%d", (unsigned)g_res.wlen, g_res.wrc);
}

static void resume_game_begin(void)
{
   char old[APP_PATH_CAP + 8];
   FILE *f = NULL;
   memset(&g_res, 0, sizeof(g_res));
   if (psp_state_resume_path(g_res.path, sizeof(g_res.path),
                             g_game.state_path) != 0)
      return;
   /* a write a power cut cut short: the point set aside is the point */
   if (path_fmt(old, sizeof(old), "%s.old", g_res.path) == 0 &&
       !(f = fopen(g_res.path, "rb")))
      rename(old, g_res.path);
   else if (f)
      fclose(f);
   g_res.on = fe_host_state_mem_size() > 0 &&
              fe_host_state_mem_size() <= RES_CAP;
   g_res.bat_gen = fe_host_battery_gen();
   fe_evt("resume_begin on=%d size=%u", g_res.on,
          (unsigned)fe_host_state_mem_size());
}

/* Take the moment now.  `wait`: write it before returning (leaving). */
static int resume_take(const char *why, int wait)
{
   long n;
   if (!g_res.on || link_locks_states() || link_local_active() ||
       rewind_active())
      return -1;
   if (g_res.slot != 0)
   {
      if (!wait)
         return -1;               /* the last one is still being written */
      while (g_res.slot != 0)
      {
         if (g_res.slot == 1)
         {
            resume_worker();      /* nobody took it: write it here */
            resume_log();
         }
         else
            plat_thread_yield();
      }
   }
   n = fe_host_state_mem_save(g_res_mem, RES_CAP);
   if (n <= 0)
   {
      fe_evt("resume_take why=%s FAILED", why);
      return -1;
   }
   g_res.len = (size_t)n;
   g_res.play_us = 0;
   g_res.taken++;
   fe_evt("resume_take why=%s size=%ld frame=%u", why, n,
          fe_host_frame_count());
   __sync_synchronize();
   g_res.slot = 1;
   if (wait || !g_worker)
   {
      resume_worker();
      resume_log();
   }
   else
      plat_worker_wake();
   return 0;
}

/* Once per game-loop iteration, with the play time it added. */
static void resume_tick(uint64_t played_us)
{
   uint32_t gen;
   resume_log();
   if (!g_res.on || ui_active())
      return;
   g_res.play_us += played_us;
   gen = fe_host_battery_gen();
   if (gen != g_res.bat_gen)
   {
      /* the game is saving: take the point once it has finished */
      g_res.bat_gen = gen;
      g_res.bat_wait = 30;
   }
   else if (g_res.bat_wait && --g_res.bat_wait == 0)
   {
      if (resume_take("save", 0) != 0)
         g_res.bat_wait = 30;     /* not now: soon */
      return;
   }
   if (g_res.play_us >= RES_EVERY_US)
      (void)resume_take("time", 0);
}

static void resume_game_end(void)
{
   if (!g_res.on)
      return;
   (void)resume_take("leave", 1);
   fe_evt("resume_end taken=%u written=%u failed=%u", g_res.taken,
          g_res.written, g_res.failed);
   g_res.on = 0;
}

/* ---- PATCHES (rom_patch.h) ------------------------------------------------------
 *
 * Game.ips / Game.bps / Game.ups beside Game.gba: the patched cartridge is
 * made once, into <data>/patched/<file name>, and used from there while the
 * game's file and the patch are the same (patched/<file name>.key holds their
 * sizes, times and the patch's CRC).  Everything that reads the cartridge
 * reads that file -- both cores, the link's check that both consoles run the
 * same game, a cartridge sent to a partner -- while the saves, the states
 * and the game's name in the list stay the original file's.  A patch that
 * cannot be applied is said so, and the game starts without it. */
static char g_patch_note[160];


static unsigned char *patch_read(const char *path, long *len, long cap)
{
   FILE *f = fopen(path, "rb");
   unsigned char *b = NULL;
   long n = 0;
   if (f && fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && n <= cap &&
       fseek(f, 0, SEEK_SET) == 0 && (b = (unsigned char *)malloc((size_t)n)) &&
       fread(b, 1, (size_t)n, f) != (size_t)n)
   {
      free(b);
      b = NULL;
   }
   if (f)
      fclose(f);
   *len = b ? n : 0;
   return b;
}

/* 1 = `out` is the patched cartridge (*out_size its size); 0 = no patch;
 * -1 = a patch that could not be used (g_patch_note says why). */
static int patch_prepare(const char *rom_path, char *out, size_t cap,
                         long *out_size)
{
   static const char *const ext[3] = { ".ips", ".bps", ".ups" };
   char ppath[APP_PATH_CAP], key[APP_PATH_CAP + 8], want[200], have[200];
   struct stat rs, ps;
   unsigned char *patch = NULL, *rom = NULL, *dst = NULL;
   long plen = 0, rlen = 0;
   size_t tlen = 0, dlen = 0;
   const char *why = NULL;
   int i, kind = 0, rc = -1, cached = 0;
   FILE *f;

   g_patch_note[0] = 0;
   g_patch_key[0] = 0;
   /* Game.gba.ips names this cartridge alone; Game.ips any cartridge called
    * Game -- so that one is taken only when no other cartridge (Game.gb
    * beside Game.gba) has the name too. */
   for (i = 0; i < 6; i++)
      if ((i < 3 ? path_fmt(ppath, sizeof(ppath), "%s%s", rom_path, ext[i])
                 : psp_rom_path_suffix(ppath, sizeof(ppath), rom_path,
                                       ext[i - 3])) == 0 &&
          stat(ppath, &ps) == 0 && S_ISREG(ps.st_mode))
         break;
   if (i == 6)
      return 0;
   if (i >= 3)
   {
      static const char *const roms[3] = { ".gba", ".gb", ".gbc" };
      const char *own = strrchr(rom_path, '.');
      char other[APP_PATH_CAP];
      int k;
      for (k = 0; k < 3; k++)
         if ((!own || strcasecmp(own, roms[k])) &&
             psp_rom_path_suffix(other, sizeof(other), rom_path, roms[k]) == 0 &&
             stat(other, &rs) == 0)
         {
            why = "two games have this name: name the patch after the "
                  "whole file (Game.gba.ips)";
            goto done;
         }
   }
   if (stat(rom_path, &rs) != 0 ||
       path_fmt(out, cap, "%s/patched/%s", g_app_root, base_name(rom_path)) != 0 ||
       path_fmt(key, sizeof(key), "%s.key", out) != 0)
   {
      why = tr("app.a_path_too_long");
      goto done;
   }
   patch = patch_read(ppath, &plen, 64L << 20);
   if (!patch)
   {
      why = tr("app.could_not_be_read");
      goto done;
   }
   kind = rom_patch_kind(patch, (size_t)plen);
   snprintf(want, sizeof(want), "%d %ld %ld %ld %08x\n", kind, (long)rs.st_size,
            (long)rs.st_mtime, plen, (unsigned)fe_crc32(0, patch, (size_t)plen));
   have[0] = 0;
   if ((f = fopen(key, "rb")) != NULL)
   {
      size_t n = fread(have, 1, sizeof(have) - 1, f);
      have[n] = 0;
      fclose(f);
   }
   if (!strcmp(want, have) && file_size(out, out_size) == 0 && *out_size > 0)
   {
      rc = 1;                     /* made before, from these very files */
      cached = 1;
      goto done;
   }
   rom = patch_read(rom_path, &rlen, 64L << 20);
   if (!rom)
   {
      why = tr("app.the_game_could_not_be_read");
      goto done;
   }
   tlen = rom_patch_size(patch, (size_t)plen, (size_t)rlen, &why);
   if (!tlen)
      goto done;
   if (tlen > (64u << 20))
   {
      why = tr("app.too_large");
      goto done;
   }
   dst = (unsigned char *)malloc(tlen);
   if (!dst)
   {
      why = tr("app.not_enough_memory");
      goto done;
   }
   if (rom_patch_apply(patch, (size_t)plen, rom, (size_t)rlen, dst, tlen,
                       &dlen, &why) != 0)
      goto done;
   {
      char tmp[APP_PATH_CAP + 8], old[APP_PATH_CAP + 8], dir[APP_PATH_CAP];
      int ok, had;
      struct stat st;
      path_fmt(dir, sizeof(dir), "%s/patched", g_app_root);
      mkdir(dir, 0777);
      if (path_fmt(tmp, sizeof(tmp), "%s.tmp", out) != 0 ||
          path_fmt(old, sizeof(old), "%s.old", out) != 0)
         goto done;
      remove(key);                /* no key until the file is whole */
      f = fopen(tmp, "wb");
      ok = f && fwrite(dst, 1, dlen, f) == dlen;
      if (f)
         ok &= fclose(f) == 0;
      had = 0;
      if (ok)
      {
         had = stat(out, &st) == 0;
         if (had)
         {
            remove(old);
            if (rename(out, old) != 0)
               ok = 0;
         }
         if (ok)
         {
            if (rename(tmp, out) == 0)
            {
               if (had)
                  remove(old);
            }
            else
            {
               ok = 0;
               if (had)
                  rename(old, out);
            }
         }
      }
      if (!ok)
      {
         remove(tmp);
         {
            static char wbuf[128];     /* what is true of the card, not a guess */
            why = ds_failed_line(tr("app.the_patched_game"), out, wbuf, sizeof(wbuf));
         }
         goto done;
      }
      if ((f = fopen(key, "wb")) != NULL)
      {
         fputs(want, f);
         fclose(f);
      }
   }
   *out_size = (long)dlen;
   rc = 1;
done:
   if (rc == 1)
      snprintf(g_patch_key, sizeof(g_patch_key), "%s", want);
   free(patch);
   free(rom);
   free(dst);
   if (rc == 1)
      snprintf(g_patch_note, sizeof(g_patch_note), tr("app.patched_with"),
               base_name(ppath));
   else
      snprintf(g_patch_note, sizeof(g_patch_note), "%s: %s", base_name(ppath),
               why ? why : tr("app.not_a_patch"));
   fe_evt("rom_patch file=%s kind=%d rc=%d size=%ld cached=%d why=\"%s\"",
          ppath, kind, rc, rc == 1 ? *out_size : 0L, cached,
          rc == 1 ? "" : (why ? why : "not a patch"));
   return rc;
}

/* ---- the data root ---------------------------------------------------------- */

static int roots_init(void)
{
   static const char *const sub[] = { "cheats", "screenshots", "scenes",
                                      "clips", "games", "import",
                                      "overlays" };
   char path[APP_PATH_CAP];
   size_t i;

   if (path_fmt(g_app_root, sizeof(g_app_root), "%s", plat_data_root()) != 0)
      return -1;
   /* The UI derives every path from pspcompat's root, which is shorter
    * than ours: a root that does not fit there is not usable. */
   pspcompat_set_root(g_app_root);
   if (strcmp(pspcompat_root(), g_app_root) != 0)
      return -1;
   if (path_fmt(g_app_rom_dir, sizeof(g_app_rom_dir), "%s/roms",
                g_app_root) != 0 ||
       path_fmt(g_app_config, sizeof(g_app_config), "%s/config.ini",
                g_app_root) != 0)
      return -1;
   pspcompat_make_dirs();          /* roms boxart hero saves log */
   sidecar_make_dirs(g_app_root);  /* states/<console>, cache/ */
   for (i = 0; i < sizeof(sub) / sizeof(sub[0]); i++)
      if (path_fmt(path, sizeof(path), "%s/%s", g_app_root, sub[i]) == 0)
         mkdir(path, 0777);        /* already there is the normal case */
   return 0;
}

/* vita.ini as read at boot (main), for the readers that run after it. */

static void read_switches(void)
{
   char ini[APP_PATH_CAP];
   path_fmt(ini, sizeof(ini), "%s/vita.ini", g_app_root);
   g_sw.pace_mode       = (int)fe_ini_get_int(ini, "pace_mode", g_sw.pace_mode);
   /* engineering switches for A/B on the console (docs/TECHNICAL.md
    * "Version 1.4: SMC Without Whole-Cache Flushes"): no Settings row */
   g_sw.smc_partial     = fe_ini_get_int(ini, "smc_partial", 1) ? 1 : 0;
   g_sw.dispatch_cache  = fe_ini_get_int(ini, "dispatch_cache", 1) ? 1 : 0;
   g_jit_lazy           = fe_ini_get_int(ini, "jit_lazy_exits", g_jit_lazy) ? 1 : 0;
   g_jit_lazy_budget    = (int)fe_ini_get_int(ini, "jit_lazy_budget", g_jit_lazy_budget);
   if (g_jit_lazy_budget < 0 || g_jit_lazy_budget > 4096)
      g_jit_lazy_budget = 0;
   /* smooth hand-over (handoff_glue.h): this launch's override of the
    * setting, and where its drawing thread runs */
   g_sw.handoff         = (int)fe_ini_get_int(ini, "smooth_handoff", -1);
   g_quick_ini          = (int)fe_ini_get_int(ini, "quick_response", -1);   /* this launch's override: 0 Off, 1 Auto, 2 On */
#ifdef PSPCOMPAT_PLAT
   {
      /* the twin (hostcore): GBADHOC_AHEAD=0|1|2 forces the mode, for the proofs of docs/TESTING.md */
      const char *e = getenv("GBADHOC_AHEAD");
      if (e && *e)
         g_quick_ini = atoi(e);
   }
#endif
   g_look_gov           = fe_ini_get_int(ini, "look_gov", 1) ? 1 : 0;
   g_ho_check           = fe_ini_get_int(ini, "handoff_check", 1) ? 1 : 0;
   {
      char c4[16];
      g_core4_off = fe_ini_get(ini, "core4", c4, sizeof(c4)) &&
                    (!strncasecmp(c4, "off", 3) || c4[0] == '0');
   }
   g_sw.draw_core       = (int)fe_ini_get_int(ini, "draw_core", -1);
   g_sw.draw_prio       = (int)fe_ini_get_int(ini, "draw_prio", -1);
   /* Image quality Auto's xBRZ over the sharp filter (video_vita.c) */
   vid_set_auto_xbrz((int)fe_ini_get_int(ini, "auto_xbrz", 1));
   g_sw.drc             = (int)fe_ini_get_int(ini, "drc", g_sw.drc);
   g_sw.autoexit_frames = (unsigned)fe_ini_get_int(ini, "autoexit_frames", 0);
   {
      char v[16];
      g_sw.snes_two = fe_ini_get(ini, "snes_two", v, sizeof(v))
                         ? (!strcmp(v, "host") ? 1 : !strcmp(v, "join") ? 2 : 0) : 0;
   }
   g_sw.link_bench      = (int)fe_ini_get_int(ini, "link_bench", 0);
   mgift_vita_set_port((unsigned)fe_ini_get_int(ini, "mgift_port",
                                                MGNET_LISTEN_PORT));
   g_sw.gba_link_fast   = (int)fe_ini_get_int(ini, "gba_link_fast",
                                              g_sw.gba_link_fast);
   g_sw.gba_link_headless_audio = (int)fe_ini_get_int(ini,
      "gba_link_headless_audio", g_sw.gba_link_headless_audio);
   g_sw.io_thread       = (int)fe_ini_get_int(ini, "io_thread", g_sw.io_thread);
   g_sw.touch_menu      = (int)fe_ini_get_int(ini, "touch_menu", g_sw.touch_menu);
   g_sw.up_bench        = (int)fe_ini_get_int(ini, "up_bench", 0);
   g_sw.xbrz_dist       = (int)fe_ini_get_int(ini, "xbrz_dist", g_sw.xbrz_dist);
   g_sw.vm_probe        = (int)fe_ini_get_int(ini, "vm_probe", 0);
   g_sw.pad_trace       = (int)fe_ini_get_int(ini, "pad_trace", 0);
   g_sw.keys_script     = (int)fe_ini_get_int(ini, "keys_script", 0);
   g_sw.clips           = (int)fe_ini_get_int(ini, "clips", 1);
   g_sw.up_slide        = (int)fe_ini_get_int(ini, "up_slide", g_sw.up_slide);
   g_sw.main_cpu        = (int)fe_ini_get_int(ini, "main_cpu", g_sw.main_cpu);
   g_sw.tex_mem         = (int)fe_ini_get_int(ini, "tex_mem", g_sw.tex_mem);
   g_sw.fade_drop       = (int)fe_ini_get_int(ini, "fade_drop", 2);
   g_sw.render_thread   = (int)fe_ini_get_int(ini, "render_thread", 1);
   if (g_sw.render_thread < 0 || g_sw.render_thread > 2)
      g_sw.render_thread = 1;
   g_sw.gpu_time        = (int)fe_ini_get_int(ini, "gpu_time", 0) ? 1 : 0;
   g_sw.core_phase      = (int)fe_ini_get_int(ini, "core_phase", 0);
   if (g_sw.core_phase < 0 || g_sw.core_phase > 3)
      g_sw.core_phase = 0;
   g_sw.art             = (int)fe_ini_get_int(ini, "art", g_sw.art);
   g_sw.drain           = (int)fe_ini_get_int(ini, "drain", g_sw.drain);
   if (!fe_ini_get(ini, "art_url", g_sw.art_url, sizeof(g_sw.art_url)))
      g_sw.art_url[0] = '\0';
   g_sw.art_titles      = (int)fe_ini_get_int(ini, "art_titles", 1) ? 1 : 0;
   if (!fe_ini_get(ini, "update_url", g_sw.update_url, sizeof(g_sw.update_url)))
      g_sw.update_url[0] = '\0';
   g_sw.update_timeout  = (int)fe_ini_get_int(ini, "update_timeout", 0);
   g_sw.overlays = (int)fe_ini_get_int(ini, "overlays", 1) ? 1 : 0;
   g_sync_ra = (int)fe_ini_get_int(ini, "sync_ra_saves", 1) ? 1 : 0;
   save_sync_init(g_app_root);
   save_sync_set_translator(tr);
   save_sync_set_enabled(g_sync_ra);
   /* 1.x's one strength for the LCD grid and scanline filters: only what a
    * file that still says "filter = LCD grid / scanlines" becomes (config_psp.h) */
   g_pcfg_legacy_grid = (int)fe_ini_get_int(ini, "grid_strength", 5);
   if (g_pcfg_legacy_grid < 1 || g_pcfg_legacy_grid > 10)
      g_pcfg_legacy_grid = 5;
   g_sw.cpu_fast = (int)fe_ini_get_int(ini, "cpu_mhz", 500) == 444 ? 0 : 1;
   if (!fe_ini_get(ini, "screenshots", g_sw.shot_dir, sizeof(g_sw.shot_dir)))
      g_sw.shot_dir[0] = '\0';
   {
      /* a folder of the player's choosing; trailing slashes and blanks go */
      size_t n = strlen(g_sw.shot_dir);
      while (n && (g_sw.shot_dir[n - 1] == '/' || g_sw.shot_dir[n - 1] == ' '))
         g_sw.shot_dir[--n] = '\0';
      if (n && !strchr(g_sw.shot_dir, ':') && g_sw.shot_dir[0] != '/')
         g_sw.shot_dir[0] = '\0';      /* needs its device: ux0:... */
   }
   if (!fe_ini_get(ini, "ra_host", g_sw.ra_host, sizeof(g_sw.ra_host)))
      g_sw.ra_host[0] = '\0';
   /* pictures = <folder>: where Cover picture > Choose a picture looks for
    * the console's own photos and screenshots (default ux0:picture; the
    * twin's tests point it at a fake one) */
   if (!fe_ini_get(ini, "pictures", g_pictures_dir, sizeof(g_pictures_dir)))
      snprintf(g_pictures_dir, sizeof(g_pictures_dir), "ux0:picture");
   {
      size_t n = strlen(g_pictures_dir);
      while (n > 1 && g_pictures_dir[n - 1] == '/')
         g_pictures_dir[--n] = '\0';
   }
   g_sw.wide            = (int)fe_ini_get_int(ini, "wide", -1);
   g_sw.wide_fill       = (int)fe_ini_get_int(ini, "wide_fill", -1);
   if (g_sw.pace_mode != PACE_TIMER)
      g_sw.pace_mode = PACE_VSYNC;
}

/* ---- ROM folders beside roms/ ------------------------------------------------
 *
 * The game list shows roms/ and, after it, the games of these folders (the
 * same depth, the same file types; psp/ui_psp.c rom_scan).  Where they come
 * from:
 *
 *   vita.ini  extra_roms = ux0:ROMS/GBA ; ux0:Games/GB     up to twelve, ';'
 *             between, blanks around each dropped.  When the key is there it
 *             is the whole list; `extra_roms = 0` (or nothing after the '=')
 *             means no extra folder at all.
 *   no key    the well-known places below, the ones that exist: a card that
 *             has none of them is read exactly as before.
 *
 * Never the roms/ folder itself and never one folder twice (compared without
 * regard to case and to the kind of slash: the card's file system does not
 * tell ROMS from roms).  A folder has to carry its device ("ux0:...";
 * psp/rom_paths.h): that is what makes a game's name a whole path.
 * Built once at start; ui_host_extra_roots / _root hand it to the list and
 * to the link layer (link_vita.c looks for a partner's cartridge in them). */
static const char *const k_builtin_roots[] = {
   "ux0:ROMS/GBA", "ux0:ROMS/GB", "ux0:ROMS/GBC",
   "ux0:roms/GBA", "ux0:roms/GB", "ux0:roms/GBC",
   "ux0:data/RetroFlow/ROMS/Nintendo - Game Boy Advance",
   "ux0:data/RetroFlow/ROMS/Nintendo - Game Boy",
   "ux0:data/RetroFlow/ROMS/Nintendo - Game Boy Color",
   /* SNES games (started by snes.bin, the separate program in snes/) */
   "ux0:ROMS/SNES", "ux0:roms/SNES",
   "ux0:data/RetroFlow/ROMS/Nintendo - Super Nintendo Entertainment System",
   /* NES and Famicom Disk System games (in-process core); RetroFlow has a
    * folder for the NES only */
   "ux0:ROMS/NES", "ux0:roms/NES",
   "ux0:data/RetroFlow/ROMS/Nintendo - Nintendo Entertainment System",
   /* WonderSwan and WonderSwan Color (in-process core): one tab, both */
   "ux0:ROMS/WS", "ux0:ROMS/WSC", "ux0:roms/WS", "ux0:roms/WSC",
   "ux0:data/RetroFlow/ROMS/Bandai - WonderSwan",
   "ux0:data/RetroFlow/ROMS/Bandai - WonderSwan Color",
   /* Genesis / Mega Drive, Master System, Game Gear, SG-1000 (md.bin).  Their
    * folders under ux0:ROMS and ux0:roms (MD, Genesis, Mega Drive, SMS, GG,
    * SG-1000, "Sega - Game Gear", ... gamedb_sega.h) need no line here: every
    * folder directly under those two is read (extra_roots_add_subfolders);
    * only RetroFlow's, which sit elsewhere, are named. */
   "ux0:data/RetroFlow/ROMS/Sega - Mega Drive - Genesis",
   "ux0:data/RetroFlow/ROMS/Sega - Master System - Mark III",
   "ux0:data/RetroFlow/ROMS/Sega - Game Gear",
   "ux0:data/RetroFlow/ROMS/Sega - SG-1000",
   "ux0:data/RetroFlow/ROMS/Sega - Mega-CD - Sega CD"
};
#define EXTRA_ROOT_MAX_LEN 200        /* leaves 119 bytes of a 319-byte name */

static char g_extra_roots[UI_EXTRA_ROOTS_MAX][APP_PATH_CAP];
static int  g_extra_n;
static int  g_extra_skipped;

int ui_host_extra_roots(void)
{
   return g_extra_n;
}

const char *ui_host_extra_root(int i)
{
   return i >= 0 && i < g_extra_n ? g_extra_roots[i] : "";
}

static int root_norm(char *out, size_t cap, const char *in);
static fe_ini_doc *g_vita_ini;
static void extra_root_add(const char *spec, int log_skips);

/* Settings > Game folders (ui_psp.c): a folder typed on the keyboard is
 * added, or removed when it is already listed; the list is then the whole
 * of vita.ini's extra_roms.  1 = added, 2 = removed, -1 = not a folder on
 * the card, -2 = the list is full, -3 = it could not be written down. */
int ui_host_extra_root_toggle(const char *folder)
{
   char norm[APP_PATH_CAP], ini[APP_PATH_CAP];
   char all[UI_EXTRA_ROOTS_MAX * (APP_PATH_CAP + 1)];
   static char saved[UI_EXTRA_ROOTS_MAX][APP_PATH_CAP];
   size_t used = 0;
   int i, rc = 0, n0 = g_extra_n;

   if (!folder || !root_norm(norm, sizeof(norm), folder))
      return -1;
   memcpy(saved, g_extra_roots, sizeof(saved));
   for (i = 0; i < g_extra_n; i++)
      if (!strcasecmp(norm, g_extra_roots[i]))
      {
         memmove(g_extra_roots[i], g_extra_roots[i + 1],
                 (size_t)(g_extra_n - i - 1) * sizeof(g_extra_roots[0]));
         g_extra_n--;
         rc = 2;
         break;
      }
   if (!rc)
   {
      if (g_extra_n >= UI_EXTRA_ROOTS_MAX)
         return -2;
      extra_root_add(norm, 1);
      if (g_extra_n == n0)
         return -1;
      rc = 1;
   }
   all[0] = '\0';
   for (i = 0; i < g_extra_n; i++)
      used += (size_t)snprintf(all + used, sizeof(all) - used, "%s%s",
                               i ? ";" : "", g_extra_roots[i]);
   if (!g_extra_n)
      snprintf(all, sizeof(all), "0");
   /* one line of an ini file is read back whole up to about 500 bytes */
   if (used > 480)
      rc = -2;
   else if (path_fmt(ini, sizeof(ini), "%s/vita.ini", g_app_root) != 0)
      rc = -3;
   else if (g_vita_ini)
   {
      if (fe_ini_doc_set(g_vita_ini, "extra_roms", all) != 0 ||
          fe_ini_doc_save(g_vita_ini, ini) != 0)
         rc = -3;
   }
   else if (fe_ini_set(ini, "extra_roms", all) != 0)
      rc = -3;
   if (rc < 0)
   {
      /* not written down: the list stays as it was */
      memcpy(g_extra_roots, saved, sizeof(saved));
      g_extra_n = n0;
   }
   fe_evt("rom_roots_edit folder=\"%s\" rc=%d extra=%d list=\"%s\"", norm, rc,
          g_extra_n, all);
   return rc;
}

/* One spelling of a folder: blanks around it dropped, a backslash as '/', no
 * doubled or trailing '/'.  0 = nothing left, or it does not fit. */
static int root_norm(char *out, size_t cap, const char *in)
{
   size_t n = 0;
   while (*in && isspace((unsigned char)*in))
      in++;
   for (; *in; in++)
   {
      char c = *in == '\\' ? '/' : *in;
      if (c == '/' && n && out[n - 1] == '/')
         continue;
      if (n + 1 >= cap)
         return 0;
      out[n++] = c;
   }
   while (n && (out[n - 1] == '/' || isspace((unsigned char)out[n - 1])))
      n--;
   out[n] = '\0';
   return n > 0;
}

static void extra_root_add(const char *spec, int log_skips)
{
   char norm[APP_PATH_CAP], prim[APP_PATH_CAP];
   const char *why = NULL;
   struct stat st;
   int i;

   if (!spec[0] || !root_norm(norm, sizeof(norm), spec))
      return;                       /* an empty item ("a;;b", a trailing ';') */
   root_norm(prim, sizeof(prim), g_app_rom_dir);
   if (strlen(norm) > EXTRA_ROOT_MAX_LEN)
      why = "too_long";
   else if (!psp_rom_name_is_absolute(norm))
      why = "no_device";
   else if (!strcasecmp(norm, prim))
      why = "same_as_roms";
   for (i = 0; !why && i < g_extra_n; i++)
      if (!strcasecmp(norm, g_extra_roots[i]))
         why = "duplicate";
   if (!why && (stat(norm, &st) != 0 || !S_ISDIR(st.st_mode)))
      why = "missing";
   if (!why && g_extra_n >= UI_EXTRA_ROOTS_MAX)
      why = "too_many";
   if (why)
   {
      /* a well-known folder that is not on this card is no news; one the
       * player named is */
      if (log_skips)
      {
         g_extra_skipped++;
         fe_evt("rom_roots_skip path=\"%s\" reason=%s", norm, why);
      }
      return;
   }
   snprintf(g_extra_roots[g_extra_n++], sizeof(g_extra_roots[0]), "%s", norm);
}

/* Every folder directly under ux0:ROMS and ux0:roms is a game folder (a card
 * may hold "SNES ROM Collection", "Super Nintendo", ...); the extension picks
 * the console.  Dot-prefixed names (.Trashes, __MACOSX is skipped by the
 * scan itself) are not folders to read. */
static void extra_roots_add_subfolders(const char *parent)
{
   DIR *d = opendir(parent);
   struct dirent *ent;
   if (!d)
      return;
   while ((ent = readdir(d)) != NULL)
   {
      char sub[APP_PATH_CAP];
      struct stat st;
      if (ent->d_name[0] == '.' || !strcmp(ent->d_name, "__MACOSX"))
         continue;
      if (snprintf(sub, sizeof(sub), "%s/%s", parent, ent->d_name) >= (int)sizeof(sub))
         continue;
      if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode))
         extra_root_add(sub, 0);
   }
   closedir(d);
}

static void rom_roots_init(void)
{
   char ini[APP_PATH_CAP], list[APP_PATH_CAP], all[UI_EXTRA_ROOTS_MAX *
                                                   (EXTRA_ROOT_MAX_LEN + 1)];
   const char *source = "builtin";
   char *tok, *next;
   size_t i, used = 0;

   g_extra_n = g_extra_skipped = 0;
   path_fmt(ini, sizeof(ini), "%s/vita.ini", g_app_root);
   /* The key belongs in vita.ini, but players look for it in config.ini
    * (GitHub issue #5): either is read, vita.ini first. */
   if (fe_ini_get(ini, "extra_roms", list, sizeof(list)) ||
       (fe_ini_get(g_app_config, "extra_roms", list, sizeof(list)) &&
        (source = "config", 1)))
   {
      /* the key is the whole list; 0 or nothing is no list */
      char *v = list;
      size_t n;
      while (*v && isspace((unsigned char)*v))
         v++;
      n = strlen(v);
      while (n && isspace((unsigned char)v[n - 1]))
         v[--n] = '\0';
      if (!n || !strcmp(v, "0"))
         source = "off";
      else
      {
         if (strcmp(source, "config"))
            source = "ini";
         for (tok = v; tok; tok = next)
         {
            next = strchr(tok, ';');
            if (next)
               *next++ = '\0';
            extra_root_add(tok, 1);
         }
      }
   }
   else
      for (i = 0; i < sizeof(k_builtin_roots) / sizeof(k_builtin_roots[0]); i++)
         extra_root_add(k_builtin_roots[i], 0);
   if (!strcmp(source, "builtin"))
   {
      extra_roots_add_subfolders("ux0:ROMS");
      extra_roots_add_subfolders("ux0:roms");
   }
   /* One folder per console, the way other emulators ask for it: added to
    * whichever list the lines above made (any folder holds any console's
    * games; the extension decides) -- unless vita.ini's extra_roms says what
    * the list is (Settings > Game folders writes it, with these in it). */
   if (strcmp(source, "ini") && strcmp(source, "off"))
   {
      static const char *const keys[] = { "gba_roms", "gb_roms", "gbc_roms", "snes_roms", "nes_roms", "ws_roms",
                                        "md_roms", "sms_roms", "gg_roms", "sg_roms" };
      for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
         if (fe_ini_get(ini, keys[i], list, sizeof(list)) ||
             fe_ini_get(g_app_config, keys[i], list, sizeof(list)))
            extra_root_add(list, 1);
   }

   all[0] = '\0';
   for (i = 0; i < (size_t)g_extra_n; i++)
      used += (size_t)snprintf(all + used, sizeof(all) - used, "%s%s",
                               i ? ";" : "", g_extra_roots[i]);
   fe_evt("rom_roots primary=\"%s\" extra=%d source=%s skipped=%d list=\"%s\"",
          g_app_rom_dir, g_extra_n, source, g_extra_skipped, all);
}

/* A LAUNCHER'S GAME (GitHub issue #3): a front end such as RetroFlow starts
 * VitAdhoc with psgm:play?titleid=GBAD00001&param=<game>.  The text after
 * "param=" is the game's path exactly as written, never URL-decoded (a name
 * with '%', '&' or '+' in it stays itself); a name without a device is one
 * under roms/.  The console comes from the extension.  Read once, at start.
 * 1 = a game was asked for but cannot be played (g_launch_note says why). */
static char g_launch_note[200];
static int  g_launch_tried;
/* Online play (2.0): "Join online" from the game list or the library match
 * chose a game to open and then a room to join.  g_next_rom is the game
 * (consumed by the loop's next turn), g_join_pending asks link_action(0)
 * once that game has run a few frames. */
static char g_next_rom[APP_PATH_CAP];
static int  g_join_pending;
static unsigned g_join_frames;       /* frames run since the game booted */

/* A HOME SCREEN ICON'S GAME (GitHub issue #14, bubble_app.h): its launcher
 * starts VitAdhoc with "param=bubble:VADHnnnnn".  A game that is not where it
 * was is looked for in the game folders; one that is nowhere gets a page that
 * says so and offers to take the icon away. */
static int g_from_bubble;             /* this game: Continue where it was left, as X on the home screen does */

/* The page.  1 = remove the icon. */
static int bubble_lost_page(const char *title, const char *path)
{
   unsigned first = pspcompat_pad();
   char l[2][160];
   int rows[2] = { VS_I_BTN_X, VS_I_BTN_O }, i;

   fe_evt("bubble_lost title=\"%s\" path=\"%s\"", title, path);
   snprintf(l[0], sizeof(l[0]), "%s", title);
   snprintf(l[1], sizeof(l[1]), "%s", path);
   vs_text_fit(VS_LABEL, l[0], 860);
   vs_text_fit(VS_CAPTION, l[1], 860);
   while (g_running)
   {
      const char *const word[2] = { tr("bubble.remove_the_icon"), tr("bubble.keep_it") };
      const unsigned pad = pspcompat_pad(), hit = pad & ~first;
      float x = VS_W * 0.5f - (vs_text_w(VS_LABEL, word[0]) + vs_text_w(VS_LABEL, word[1]) + 2 * 38 + 60) / 2;

      vid_overlay_begin(1);
      vs_rect(0, 0, VS_W, VS_H, VS_HEX(0x060914, 255));
      vs_shadow(330, 90, 300, 220, 110, 160, VS_HEX(0xFF6B6B, 34));
      vs_wordmark(36, 26, 34, VS_HEX(0xFFFFFF, 220));
      vs_circle(VS_W * 0.5f, 140, 44, VS_HEX(0xFFFFFF, 30));
      vs_icon(VS_I_CART, VS_W * 0.5f, 140, 46, VS_HEX(0xFF8A8A, 255));
      vs_text_c(VS_TITLE, VS_W * 0.5f, 202, tr("bubble.this_game_was_not_found"), VS_HEX(0xF5F7FC, 255));
      vs_text_c(VS_LABEL, VS_W * 0.5f, 264, l[0], VS_HEX(0xFFC38A, 255));
      vs_text_c(VS_CAPTION, VS_W * 0.5f, 300, l[1], VS_HEX(0xA7B0C6, 255));
      vs_text_c(VS_BODY, VS_W * 0.5f, 354, tr("bubble.put_the_file_back"), VS_HEX(0xA7B0C6, 255));
      for (i = 0; i < 2; i++)
      {
         vs_icon(rows[i], x + 13, 447, 26, VS_HEX(0xF5F7FC, 255));
         x = vs_text(VS_LABEL, x + 38, 432, word[i], VS_HEX(0xF5F7FC, 255)) + 60;
      }
      vid_overlay_end();
      pspcompat_wait_vblank();
      vid_swap();
      first &= pad;                 /* a button held from before is no answer */
      if (hit & PSP_CTRL_CROSS)
         return 1;
      if (hit & PSP_CTRL_CIRCLE)
         return 0;
   }
   return 0;
}

/* 0 = play `out`; 2 = nothing to play, the game list. */
static int rom_from_bubble(const char *raw, char *out, size_t cap)
{
   const char *dirs[1 + UI_EXTRA_ROOTS_MAX];
   bub_row r;
   int i, n = 0;
   const int known = bubble_resolve(raw, &r) == 0;

   if (known && path_fmt(out, cap, "%s", r.path) == 0)
   {
      if (file_size(out, NULL) == 0)
      {
         g_from_bubble = 1;
         return 0;
      }
      dirs[n++] = g_app_rom_dir;
      for (i = 0; i < g_extra_n && n < (int)(sizeof(dirs) / sizeof(dirs[0])); i++)
         dirs[n++] = g_extra_roots[i];
      if (bubble_look_for(r.path, dirs, n, out, cap))
      {
         i = bubble_moved(r.id, out);
         fe_evt("bubble_moved id=%s rc=%d path=\"%s\"", r.id, i, out);
         g_from_bubble = 1;
         return 0;
      }
   }
   if (!r.id[0])
      return 2;                     /* not an icon of ours at all */
   if (bubble_lost_page(known ? r.title : r.id, known ? r.path : "") &&
       bubble_remove(r.id, NULL, tr("bubble.one_moment")) == BUBBLE_READY)
   {
      ui_host_bubble_go();
      bubble_cancel();
      app_notice(tr("notice.the_icon_could_not_be_removed"),
                 tr("notice.the_installer_was_not_allowed"), NULL, 12000);
   }
   return 2;
}

/* What bubble.bin did, said over the game list (or as a page when it did not
 * work). */
static void bubble_back(void)
{
   bubble_end e;
   char log[256], l1[160];
   if (plat_dry_run())
   {
      unsigned code;
      const char *s = bubble_check_state(&code);
      fe_evt("bubble_check state=%s code=%08x offered=%d", s, code, bubble_offered());
   }
   bubble_collect(&e, log, sizeof(log));
   if (e.what == BUBBLE_NONE)
      return;
   fe_evt("bubble_back %s", log);
   if (strlen(e.title) > 40)        /* one line of toast */
      snprintf(e.title + pk_u8_floor(e.title, 37), 4, "...");
   if (e.what == BUBBLE_ADDED || e.what == BUBBLE_REMOVED)
   {
      osd_toast(e.what == BUBBLE_ADDED ? tr("toast.is_on_the_home_screen")
                                       : tr("toast.is_off_the_home_screen"), e.title);
      return;
   }
   if (!strcmp(e.step, "nostart"))
      snprintf(l1, sizeof(l1), "%s", tr("notice.the_installer_was_not_allowed"));
   else if (!strcmp(e.step, "unsafe"))      /* it ran, without its permissions */
      snprintf(l1, sizeof(l1), "%s", tr("notice.turn_on_enable_unsafe_homebrew"));
   else if (!strcmp(e.step, "full"))
      snprintf(l1, sizeof(l1), "%s", tr("notice.the_home_screen_is_full"));
   else if (!strcmp(e.step, "started") || !strcmp(e.step, "taken") || !strcmp(e.step, "card"))
      snprintf(l1, sizeof(l1), "%s", tr("notice.it_was_not_finished_please_try"));
   else
      snprintf(l1, sizeof(l1), tr("notice.the_system_said_no"), e.step, e.code);
   app_notice(e.what == BUBBLE_ADD_FAILED ? tr("notice.the_icon_could_not_be_added")
                                          : tr("notice.the_icon_could_not_be_removed"),
              l1, NULL, 12000);
}

/* Before the log, the threads and the picture: can this console start
 * bubble.bin at all?  Asked once, then remembered (bubble_app.h).  This
 * program is started again by it; nothing is lost, nothing was begun. */
static void bubble_dry_run(void)
{
   char raw[APP_PATH_CAP];
   int rc, i;
   bubble_init(g_app_root, plat_app_dir(), plat_apps_dir(), plat_title_id());
   if (!plat_dry_run() ||
       !bubble_check(GBADHOC_VERSION, !plat_relaunched() && plat_launch_param(raw, sizeof(raw)) == -1))
      return;
   rc = plat_exec_program("bubble.bin", "--check");
   for (i = 0; rc >= 0 && i < 200; i++)     /* taken: the end comes a moment later */
      plat_sleep_us(50000);
   bubble_check_failed(rc);
}

static int rom_from_launch(char *out, size_t cap)
{
   char raw[APP_PATH_CAP];
   long size = 0;

   g_launch_note[0] = 0;
   if (plat_relaunched())
      return -1;                 /* back from snes.bin, md.bin, bubble.bin: that game has been */
   switch (plat_launch_param(raw, sizeof(raw)))
   {
   case 0:
      break;
   case -2:
      fe_evt("launch_param refused reason=too_long");
      snprintf(g_launch_note, sizeof(g_launch_note), tr("app.the_path_is_too_long"));
      return 1;
   default:
      return -1;
   }
   fe_evt("launch_param raw=\"%s\"", raw);
   if (!strncmp(raw, BUB_PARAM, sizeof(BUB_PARAM) - 1))
      return rom_from_bubble(raw, out, cap);
   if ((strchr(raw, ':') || raw[0] == '/')
          ? path_fmt(out, cap, "%s", raw) != 0
          : path_fmt(out, cap, "%s/%s", g_app_rom_dir, raw) != 0)
   {
      snprintf(g_launch_note, sizeof(g_launch_note), tr("app.the_path_is_too_long"));
      return 1;
   }
   if (!has_ext(out, ".gba") && !has_ext(out, ".gb") && !has_ext(out, ".gbc") &&
       !has_ext(out, ".sfc") && !has_ext(out, ".smc") && !has_ext(out, ".nes") &&
       !has_ext(out, ".fds") && !has_ext(out, ".unf") && !has_ext(out, ".unif") &&
       !has_ext(out, ".ws") && !has_ext(out, ".wsc") && !has_ext(out, ".pc2") &&
       !has_ext(out, ".md") && !has_ext(out, ".gen") && !has_ext(out, ".smd") &&
       !has_ext(out, ".bin") && !has_ext(out, ".68k") && !has_ext(out, ".sms") &&
       !has_ext(out, ".gg") && !has_ext(out, ".sg") && !has_ext(out, ".sc") &&
       !has_ext(out, ".cue") && !has_ext(out, ".chd") && !has_ext(out, ".iso") &&
       !has_ext(out, ".m3u") && !has_ext(out, ".zip") && !has_ext(out, ".7z"))
   {
      fe_evt("launch_param refused reason=not_a_game path=\"%s\"", out);
      snprintf(g_launch_note, sizeof(g_launch_note),
               "%.100s is not a supported game file.", base_name(out));
      return 1;
   }
   if (file_size(out, &size) != 0 || size <= 0)
   {
      fe_evt("launch_param refused reason=missing path=\"%s\"", out);
      snprintf(g_launch_note, sizeof(g_launch_note), tr("app.was_not_found"),
               out);
      return 1;
   }
   return 0;
}

/* autoboot.txt: the first game of this run, started without the list. */
static int g_autoboot_slot;   /* autoboot.txt's "slot=N" line, 0 none */
static int rom_from_autoboot(char *out, size_t cap)
{
   char path[APP_PATH_CAP], line[APP_PATH_CAP];
   size_t n;
   FILE *f;

   path_fmt(path, sizeof(path), "%s/autoboot.txt", g_app_root);
   f = fopen(path, "r");
   if (!f)
      return -1;
   if (!fgets(line, sizeof(line), f))
      line[0] = '\0';
   /* an optional second line "slot=N" (1..9) opens that save state as soon
    * as the game runs, as a state picked on the shelf does: unattended
    * measurements start at a chosen moment of a game (tools/vita-matrix) */
   {
      char l2[32];
      g_autoboot_slot = 0;
      if (fgets(l2, sizeof(l2), f) && !strncmp(l2, "slot=", 5))
      {
         int s = atoi(l2 + 5);
         if (s >= 1 && s <= PSP_STATE_SLOT_COUNT)
            g_autoboot_slot = s;
      }
   }
   fclose(f);
   n = strlen(line);
   while (n && isspace((unsigned char)line[n - 1]))
      line[--n] = '\0';
   if (!n)
      return -1;
   /* A device prefix ("ux0:...") or a leading slash is a full path; anything
    * else is a name under roms/. */
   if (strchr(line, ':') || line[0] == '/')
      path_fmt(out, cap, "%s", line);
   else
      path_fmt(out, cap, "%s/%s", g_app_rom_dir, line);
   if (file_size(out, NULL) != 0)
   {
      fe_evt("autoboot missing path=%s", out);
      return -1;
   }
   return 0;
}

/* ---- a notice ----------------------------------------------------------------
 * A full-screen message that is not the end of the app (a game that would
 * not start, a link that had to close the game): shown until a button or
 * `hold_ms`, then the caller goes back to the game list.  ui_psp.c's own
 * ui_notice says "return to the LiveArea", which is not where these go. */
static void app_notice(const char *title, const char *l1, const char *l2,
                       unsigned hold_ms)
{
   uint64_t t0 = plat_time_us();
   unsigned first = pspcompat_pad();

   fe_evt("notice title=\"%s\" l1=\"%s\"", title, l1 ? l1 : "");
   while (g_running)
   {
      uint64_t dt = plat_time_us() - t0;
      unsigned pad = pspcompat_pad();
      const char *hint = tr("app.press_any_button_for_the_game");

      vid_overlay_begin(1);
      /* VitAdhoc's look (vita/ui_vita_style.h): the navy page, a glow, the
       * wordmark small, the words centred */
      vs_rect(0, 0, VS_W, VS_H, VS_HEX(0x060914, 255));
      vs_shadow(330, 110, 300, 220, 110, 160, VS_HEX(0xFF6B6B, 34));
      vs_wordmark(36, 26, 34, VS_HEX(0xFFFFFF, 220));
      vs_circle(VS_W * 0.5f, 170, 44, VS_HEX(0xFFFFFF, 30));
      vs_icon(VS_I_CART, VS_W * 0.5f, 170, 46, VS_HEX(0xFF8A8A, 255));
      vs_text_c(VS_TITLE, VS_W * 0.5f, 236, title, VS_HEX(0xF5F7FC, 255));
      if (l1) vs_text_c(VS_LABEL, VS_W * 0.5f, 298, l1, VS_HEX(0xFFC38A, 255));
      if (l2) vs_text_c(VS_BODY, VS_W * 0.5f, 336, l2, VS_HEX(0xA7B0C6, 255));
      vs_text_c(VS_CAPTION, VS_W * 0.5f, VS_H - 60, hint,
                VS_HEX(0x6E7891, 255));
      vid_overlay_end();
      pspcompat_wait_vblank();     /* -> modal_tick */
      vid_swap();
      /* A button that was already down when the screen came up is not an
       * answer to it. */
      first &= pad;
      if ((pad & ~first) && dt > 300000u)
         break;
      if (dt >= (uint64_t)hold_ms * 1000u)
         break;
   }
}

/* ---- fe_host's platform sinks ----------------------------------------------- */

/* THE SUPER GAME BOY'S BORDER (fe_host_sgb_border; Settings > SGB border):
 * the game's picture is drawn inside it, as one 256x224 picture -- the
 * border drawn into g_sgb_frame when it changes, the game's 160x144 at
 * (48, 40) every frame -- so every size, filter and upscaler treats it as
 * one.  Kept in borders/<file>.sgb for the next start (sgb_border_*). */
static uint16_t g_sgb_frame[256 * 224];
static unsigned g_sgb_gen_drawn;
static int      g_sgb_shown;         /* the last picture drawn had it */

static int sgb_compose(const uint16_t *game, size_t pitch)
{
   const uint16_t *b = NULL;
   unsigned gen, y;
   if (g_game.console != FE_CONSOLE_GB || !g_pcfg.sgb_border || !game)
      return 0;
   gen = fe_host_sgb_border(&b);
   if (!gen || !b)
      return 0;
   if (gen != g_sgb_gen_drawn)
   {
      memcpy(g_sgb_frame, b, sizeof(g_sgb_frame));
      if (!g_sgb_gen_drawn)
         fe_evt("sgb_border shown gen=%u", gen);
      g_sgb_gen_drawn = gen;
   }
   for (y = 0; y < 144; y++)
      memcpy(g_sgb_frame + (40 + y) * 256 + 48,
             (const uint8_t *)game + (size_t)y * pitch, 160 * 2);
   return 1;
}

static int sgb_path(char *out, size_t cap)
{
   return path_fmt(out, cap, "%s/borders/%s.sgb", g_app_root,
                   base_name(g_game.rom_path));
}

/* At the start: the border this game sent last time, at once. */
static void sgb_border_begin(void)
{
   char path[APP_PATH_CAP];
   static uint8_t blob[16 * 1024];
   FILE *f;
   size_t n = 0;
   g_sgb_gen_drawn = 0;
   g_sgb_shown = 0;
   if (g_game.console != FE_CONSOLE_GB || sgb_path(path, sizeof(path)) != 0 ||
       !(f = fopen(path, "rb")))
      return;
   n = fread(blob, 1, sizeof(blob), f);
   fclose(f);
   fe_evt("sgb_border_load bytes=%u rc=%d", (unsigned)n,
          fe_host_sgb_border_load(blob, n));
}

/* At the end: what it sent, if anything, for next time. */
static void sgb_border_end(void)
{
   char path[APP_PATH_CAP], dir[APP_PATH_CAP];
   static uint8_t blob[16 * 1024], old[16 * 1024];
   size_t n, m = 0;
   FILE *f;
   if (g_game.console != FE_CONSOLE_GB ||
       !(n = fe_host_sgb_border_save(blob, sizeof(blob))) ||
       sgb_path(path, sizeof(path)) != 0)
      return;
   if ((f = fopen(path, "rb")) != NULL)
   {
      m = fread(old, 1, sizeof(old), f);
      fclose(f);
   }
   if (m == n && !memcmp(old, blob, n))
      return;
   if (path_fmt(dir, sizeof(dir), "%s/borders", g_app_root) == 0)
      mkdir(dir, 0777);
   if ((f = fopen(path, "wb")) != NULL)
   {
      int ok = fwrite(blob, 1, n, f) == n;
      ok &= fclose(f) == 0;
      if (!ok)
         remove(path);
      fe_evt("sgb_border_save bytes=%u ok=%d", (unsigned)n, ok);
   }
}

/* ---- smooth hand-over (handoff_glue.h) ------------------------------------ */
static int g_ho_want = -1;        /* what ho_set_enabled was last told      */

/* ---- the truth metric: refreshes that showed no new picture ----------------
 * Every present notes the display's refresh counter; a gap of more than one
 * refresh to the present before it is a refresh that had nothing new to
 * show (a miss).  Independent of the emulated frame rate: on hardware it is
 * the one number that says "locked 60".  Counted where the picture is
 * presented (the drawing thread's ho_draw, or the emulating thread's
 * frame_present), so it works with hand-over on and off.  A gap of 30
 * refreshes or more is a pause (menu, suspend), not a miss, and Steady
 * pacing's half-rate passes are 30 fps on purpose and are not counted. */
static unsigned g_vc_prev;
static unsigned g_vc_miss, g_vc_pres;      /* atomics, this window */
static unsigned g_vc_miss_total, g_vc_pres_total;

static void present_note(void)
{
   const unsigned vc = plat_vcount();
   const unsigned prev = g_vc_prev;
   const unsigned d = vc - prev;
   g_vc_prev = vc;
   if (!prev || d < 1u || d >= 30u)
      return;
   __atomic_fetch_add(&g_vc_pres, 1u, __ATOMIC_RELAXED);
   if (d > 1u && !steady_half())
      __atomic_fetch_add(&g_vc_miss, d - 1u, __ATOMIC_RELAXED);
}

/* ---- hand-over's boot self-check ------------------------------------------------
 * In the first seconds of a game with Smooth hand-over on, the drawing
 * thread is the new thing between this build and 1.3.  Two things give it
 * up for the rest of the session (one log line, the reason):
 *  - GXM/vita2d errors on its draw path: three skipped presents (a scene
 *    that would not begin or end: vb_ownership_get skipped_frames) in the
 *    first HO_CHECK_WINDOWS windows;
 *  - refreshes that showed nothing new while the emulator itself was not
 *    late: 30 or more misses in a window, with at most 3 late frames, three
 *    windows in a row -- the old path would have shown them.
 * Deterministic, no timing of its own: it reads the window's counters.
 * vita.ini handoff_check = 0 switches it off (A/B). */
#define HO_CHECK_WINDOWS 10
static unsigned g_sec_t0, g_sec_late0;   /* the once-a-second tick */
static int g_ho_boot_left;        /* windows still under test            */
static int g_ho_strikes;
static unsigned g_ho_gxm_errs;    /* skipped presents since the start    */
static int g_ho_fell_back;        /* given up for this game              */
static vb_ownership_diag g_gxm0, g_gxm_last;
static unsigned g_gxm_recovered;  /* a skipped present, then a good one  */

static void ho_selfcheck_begin(void)
{
   vb_ownership_get(&g_gxm0);
   g_gxm_last = g_gxm0;
   g_ho_boot_left = g_ho_check ? HO_CHECK_WINDOWS : 0;
   g_sec_t0 = 0;
   g_ho_strikes = 0;
   g_ho_gxm_errs = 0;
   g_ho_fell_back = 0;
   g_gxm_recovered = 0;
   g_vc_prev = 0;
}

static void ho_window_check(unsigned vm, unsigned vp, unsigned late_delta);
static unsigned g_vc_last_vm, g_vc_last_vp;   /* the last second's, for the handoff: line */

/* Once a second (game loop, beside the handoff: line): the vcount-miss
 * count, the GXM census and the boot self-check. */
static void ho_second_tick(void)
{
   const uint32_t now = (uint32_t)plat_time_us();
   unsigned vm, vp, late_delta;
   if (!g_sec_t0)
   {
      g_sec_t0 = now ? now : 1;
      g_sec_late0 = g_pace_late;
      return;
   }
   if (now - g_sec_t0 < 1000000u)
      return;
   g_sec_t0 = now;
   late_delta = g_pace_late - g_sec_late0;
   g_sec_late0 = g_pace_late;
   vm = __atomic_exchange_n(&g_vc_miss, 0u, __ATOMIC_RELAXED);
   vp = __atomic_exchange_n(&g_vc_pres, 0u, __ATOMIC_RELAXED);
   g_vc_last_vm = vm;
   g_vc_last_vp = vp;
   ho_window_check(vm, vp, late_delta);
}

/* The GXM census and the check, for the second just ended. */
static void ho_window_check(unsigned vm, unsigned vp, unsigned late_delta)
{
   vb_ownership_diag d;
   unsigned skipped, started;
   const char *why = NULL;
   vb_ownership_get(&d);
   skipped = d.skipped_frames - g_gxm_last.skipped_frames;
   started = d.started_frames - g_gxm_last.started_frames;
#ifndef __vita__
   {
      /* the twin's stand-in for a GXM that fails (app_tests.py t_stall) */
      static int fake = -1;
      if (fake < 0)
      {
         const char *e = getenv("GBADHOC_FAKE_GXM_ERR");
         fake = e ? atoi(e) : 0;
      }
      if (fake && ho_active())
         skipped += (unsigned)fake;
   }
#endif
   if (skipped && started)
      g_gxm_recovered += skipped;      /* the next frame went through */
   g_ho_gxm_errs += skipped;
   g_vc_miss_total += vm;
   g_vc_pres_total += vp;
   /* census: error returns and recoveries on the draw path, this window and
    * in all; fatal = vita2d gave up recovering */
   fe_evt("vita_gxm skipped=%u recovered=%u total_skipped=%u total_recovered=%u "
          "fatal=%u tex_blocked=%u vc_miss=%u vc_presents=%u vc_miss_total=%u/%u",
          skipped,
          skipped && started ? skipped : 0u, d.skipped_frames - g_gxm0.skipped_frames,
          g_gxm_recovered, d.fatal, d.texture_blocked - g_gxm0.texture_blocked,
          vm, vp, g_vc_miss_total, g_vc_pres_total);
   g_gxm_last = d;
   if (g_ho_boot_left <= 0 || g_ho_fell_back || !ho_active())
      return;
   g_ho_boot_left--;
   g_ho_strikes = vm >= 30u && late_delta <= 3u ? g_ho_strikes + 1 : 0;
   if (d.fatal || skipped >= 10u)
      why = "gxm_errors";
   else if (g_ho_strikes >= 3)
      why = "vcount_misses";
   if (why)
   {
      g_ho_fell_back = 1;
      ho_set_enabled(0);
      g_ho_want = 0;
      fe_evt("handoff_fallback reason=%s gxm_errors=%u vc_miss=%u/%u "
             "strikes=%d: back on the 1.3 path for this game", why,
             g_ho_gxm_errs, vm, vp, g_ho_strikes);
   }
}

static uint64_t g_ho_t0;          /* the drawn frame's start (its emu cost) */

#ifndef __vita__
/* GBADHOC_PIC_TRACE=file (the twin): one line per picture drawn, its frame
 * number and a CRC of its pixels, from whichever thread draws it -- the
 * proof that the hand-over shows exactly the pictures the old path did
 * (app_tests.py t_handoff). */
static void pic_trace(uint32_t seq, const uint16_t *pix, unsigned w,
                      unsigned h, size_t pitch)
{
   static FILE *f;
   static int tried;
   uint32_t c = 0xFFFFFFFFu;
   unsigned x, y;
   if (!tried)
   {
      const char *e = getenv("GBADHOC_PIC_TRACE");
      tried = 1;
      f = e && *e ? fopen(e, "w") : NULL;
   }
   if (!f || !pix)
      return;
   for (y = 0; y < h; y++)
   {
      const uint8_t *r = (const uint8_t *)pix + (size_t)y * pitch;
      for (x = 0; x < w * 2u; x++)
      {
         unsigned k;
         c ^= r[x];
         for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
      }
   }
   fprintf(f, "%u %08x %ux%u\n", (unsigned)seq, (unsigned)~c, w, h);
   fflush(f);
}
#define PIC_TRACE(q, p, w, h, b) pic_trace(q, p, w, h, b)
#else
#define PIC_TRACE(q, p, w, h, b) ((void)0)
#endif

static void sink_video(const uint16_t *pix, unsigned w, unsigned h,
                       size_t pitch_bytes)
{
   /* the picture drawn on another core, when it was (render_thread.h) */
   pix = rt_frame_end(pix);
   /* A link session's stall re-presents the last picture without emulating
    * anything: it is not a frame of the game. */
   if (!fe_host_gblink_stalled())
      g_fps_emu++;
   if (pix)
   {
      /* A GBA or NES wide picture is center-cropped to the console's own
       * columns for g_last (clips, thumbnails, wake shots); g_show keeps
       * the margins the screen has room for so both NTSC (224p -> 394x224)
       * and PAL (240p -> 422x240) fill the full 544px height at Fit. */
      unsigned m = (g_game_console == FE_CONSOLE_NES && w > 256) ? (w - 256) / 2
                 : (g_game_console == FE_CONSOLE_GBA && h == 160 && w > 240)
                   ? (w - 240) / 2 : 0;
      unsigned fit = m ? (unsigned)vid_margin_fit(w - 2 * m, h, (int)m) : 0;
      g_last.pix = pix + m;
      g_last.w = w - 2 * m;
      g_last.h = h;
      g_last.pitch = pitch_bytes;
      g_show.pix = pix + (m - fit);
      g_show.w = g_last.w + 2 * fit;
      g_show.h = h;
      g_show.pitch = pitch_bytes;
   }
   if (g_blit_suppress)
      return;                 /* an intermediate frame of 3x fast forward */
   if (g_ff.uncapped && !pix)
      return;                 /* turned away by the draw gate: nothing new */
   if (!g_last.pix)
      return;

   if (link_local_active())
   {
      /* Both machines on this console: local_vita.c draws the whole frame,
       * the two pictures side by side (vid_draw_frame_pair), from the
       * player's machine's frame and the partner's it kept (app_vita.h,
       * part B: "who draws"). */
      link_local_present(g_last.pix, g_last.w, g_last.h, g_last.pitch);
      g_app_drew = 1;
   }
   else if (!link_owns_picture())
   {
      /* pix == NULL is a repeated frame: the display is double-buffered, so
       * the previous picture is drawn again. */
      const uint32_t seq = fe_host_frame_count();
      g_sgb_shown = sgb_compose(g_show.pix, g_show.pitch);
      /* Smooth hand-over: the picture is copied for the drawing thread,
       * which draws and presents it (frame_present commits it) */
      if (ho_active() &&
          (g_sgb_shown ? ho_stage(g_sgb_frame, 256, 224, 256 * 2, seq, 1)
                       : ho_stage(g_show.pix, g_show.w, g_show.h,
                                  g_show.pitch, seq, 0)))
         ;
      else
      {
         if (g_sgb_shown)
         {
            PIC_TRACE(seq, g_sgb_frame, 256, 224, 256 * 2);
            vid_draw_frame(g_sgb_frame, 256, 224, 256 * 2);
         }
         else
         {
            PIC_TRACE(seq, g_show.pix, g_show.w, g_show.h, g_show.pitch);
            vid_draw_frame(g_show.pix, g_show.w, g_show.h, g_show.pitch);
         }
         g_app_drew = 1;
      }
   }
   if (pix)
   {
      g_fps_drawn++;
      g_drawn_total++;
   }
}

/* The sound of 2x / 3x fast forward when it is kept (Settings > Fast-forward,
 * "with sound"; config.ini ff_audio): `mult` emulated samples become one, so
 * the speaker gets one refresh of sound per refresh, higher and faster. */
static int ff_heard(void)
{
   return g_ff.on && g_ff.mult && g_pcfg.ff_audio && !link_local_active();
}

static void ff_audio_push(const int16_t *lr, size_t frames)
{
   int16_t out[256 * 2];
   size_t i, k = 0;
   const int n = g_ff.mult;
   if (g_pcfg.ff_audio == 2)
   {
      /* Normal pitch: one emulated frame's sound in `mult` is played, the
       * seams faded (pk_ffnorm.h); the speaker still gets one refresh of
       * sound per refresh. */
      static int16_t keep[4096 * 2];
      size_t n_keep = frames < 4096 ? frames : 4096, got;
      memcpy(keep, lr, n_keep * 2 * sizeof(int16_t));
      got = pk_ffnorm_chunk(&g_ff.norm, keep, n_keep);
      if (got)
      {
         audio_push(keep, got);
         g_ff.heard += (unsigned)got;
      }
      return;
   }
   for (i = 0; i < frames; i++)
   {
      g_ff.acc[0] += lr[i * 2 + 0];
      g_ff.acc[1] += lr[i * 2 + 1];
      if (++g_ff.acc_n < n)
         continue;
      out[k * 2 + 0] = (int16_t)(g_ff.acc[0] / n);
      out[k * 2 + 1] = (int16_t)(g_ff.acc[1] / n);
      g_ff.acc[0] = g_ff.acc[1] = 0;
      g_ff.acc_n = 0;
      if (++k == 256)
      {
         audio_push(out, k);
         g_ff.heard += (unsigned)k;
         k = 0;
      }
   }
   if (k)
   {
      audio_push(out, k);
      g_ff.heard += (unsigned)k;
   }
}

static void sink_audio(const int16_t *stereo_lr, size_t frames)
{
   if (rewind_active())
      return;                 /* a game running backwards is silent */
   if (g_ff.on)
   {
      /* Fast forward is silent unless 2x / 3x keeps the sound: then the
       * ring drains and the port plays the fade-out. */
      if (ff_heard())
         ff_audio_push(stereo_lr, frames);
      return;
   }
   /* Two machines on this console: only one of them is heard. */
   if (link_local_active() && link_local_audio(stereo_lr, frames))
      return;
   audio_push(stereo_lr, frames);
}

/* ---- box art, fetched by itself (artfetch.h) ------------------------------ */

#ifdef __vita__
static int g_art_online_busy;
/* The network may be used for it: Wi-Fi up, the radio not in ad hoc mode, and
 * not contending with an active Online Play / link session on np_https. */
static int art_online(void)
{
   net_vita_wifi w;
   if (__atomic_load_n(&g_art_online_busy, __ATOMIC_ACQUIRE))
      return 0;
   return net_vita_wifi_status(&w) && net_vita_use() != NET_VITA_ADHOC;
}

/* RetroAchievements go quiet while a link session is up: the web requests
 * share the radio and the main thread's time with the link, and the
 * achievements' own "will be sent when back online" path holds them until
 * the session ends (docs/TECHNICAL.md, "Pausing the fetchers while linked"). */
static int ra_online(void)
{
   return art_online() && !link_is_active();
}
#endif

#ifdef __vita__
static uintptr_t vita_art_https_start(const char *url, size_t max_bytes)
{
   NpHttpsRequest rq;
   NpHttpsError err = NP_HTTPS_OK;
   if (!url || !max_bytes || !np_https_available() || np_https_clock_ok() == 0 ||
       __atomic_load_n(&g_art_online_busy, __ATOMIC_ACQUIRE))
      return 0;
   memset(&rq, 0, sizeof(rq));
   rq.url = url;
   rq.method = "GET";
   rq.connect_timeout_ms = 10000;
   rq.io_timeout_ms = 10000;
   rq.total_timeout_ms = 20000;
   rq.max_response = max_bytes > NP_HTTPS_MAX_RESPONSE_LIMIT
                         ? NP_HTTPS_MAX_RESPONSE_LIMIT
                         : (uint32_t)max_bytes;
   rq.keep_alive = 1;
   return (uintptr_t)np_https_start(&rq, &err);
}

static int vita_art_https_poll(uintptr_t h, int *http_status,
                               const unsigned char **out_body, size_t *out_len)
{
   NpHttpsResult res;
   int st;
   if (!h)
      return -1;
   st = np_https_poll((NpHttpsHandle)h, &res);
   if (st <= 0)
      return st;
   if (http_status)
      *http_status = (res.error == NP_HTTPS_OK ||
                      res.error == NP_HTTPS_E_HTTP_STATUS)
                         ? res.http_status : 0;
   if (res.error == NP_HTTPS_OK && res.http_status == 200 &&
       res.body && res.body_len > 0)
   {
      if (out_body) *out_body = res.body;
      if (out_len)  *out_len  = res.body_len;
   }
   else
   {
      if (out_body) *out_body = NULL;
      if (out_len)  *out_len  = 0;
   }
   return 1;
}

static void vita_art_https_cancel(uintptr_t h)
{
   if (h) np_https_cancel((NpHttpsHandle)h);
}

static void vita_art_https_release(uintptr_t h)
{
   if (h) np_https_release((NpHttpsHandle)h);
}

static const artfetch_https_ops g_vita_art_https = {
   vita_art_https_start,
   vita_art_https_poll,
   vita_art_https_cancel,
   vita_art_https_release
};
#endif

static void art_start(void)
{
   int rc = -1;
#ifdef __vita__
   const int want = g_sw.art != 0;
   artfetch_set_https(g_sw.art_url[0] ? NULL : &g_vita_art_https);
#else
   const int want = g_sw.art != 0 && g_sw.art_url[0];   /* the twin: tests */
   artfetch_set_https(NULL);
#endif
   artfetch_titles(g_sw.art_titles);
   if (want)
      rc = artfetch_start(g_app_root, g_sw.art_url[0] ? g_sw.art_url : NULL,
#ifdef __vita__
                          art_online
#else
                          NULL
#endif
                          );
   fe_evt("art_fetch start=%d rc=%d url=%s", want, rc,
          g_sw.art_url[0] ? g_sw.art_url : "libretro");
}

/* ---- the update check (update_check.h) -------------------------------------
 * Settings > About > Check for updates: Daily or Off.  The check runs while
 * the home screen idles (ui_host_home_idle) and the network may be used --
 * the same rule as the box art's.  The twin asks only the local server of
 * vita.ini update_url, never GitHub. */
#ifdef __vita__
static int update_online(void)
{
   return ra_online();
}
#else
/* The twin is always online, unless the test says Wi-Fi is off
 * (GBADHOC_UPDATE_OFFLINE): every time the check asks is logged, so the test
 * can count that it does not ask every frame. */
static int update_online(void)
{
   if (!getenv("GBADHOC_UPDATE_OFFLINE"))
      return 1;
   fe_evt("update_online asked online=0");
   return 0;
}
#endif

static void update_begin(void)
{
#ifdef __vita__
   const char *url = NULL;                 /* GitHub's, always */
#else
   const char *url = g_sw.update_url[0] ? g_sw.update_url : NULL;
#endif
   upd_start(g_app_root, url, ONLINE_APP_VERSION,
             update_online,
             (unsigned)(g_sw.update_timeout > 0 ? g_sw.update_timeout : 0),
#ifdef __vita__
             g_pcfg.update_check
#else
             g_pcfg.update_check && url   /* the twin: only with a test server */
#endif
             );
   fe_evt("update_check begin daily=%d url=%s", g_pcfg.update_check,
          url ? url : "github");
}

/* What an answer says, as a toast.  `home`: the home screen is up, where the
 * newer version is announced (once a run). */
static void update_say(int home)
{
   int kind, hand;
   char text[160];
   while (upd_take_result(&kind, &hand))
   {
      if (!hand)
         continue;               /* a background try is silent, but for news */
      if (kind == UPD_NEWER && upd_take_notice(text, sizeof(text), 1))
         ;                       /* the notice below */
      else if (kind == UPD_CURRENT)
         snprintf(text, sizeof(text), tr("app.vitadhoc_is_up_to_date"));
      else if (kind == UPD_NEWER)
         snprintf(text, sizeof(text), tr("app.a_newer_vitadhoc_is_out"));
      else
         snprintf(text, sizeof(text), tr("app.could_not_check_for_updates"));
      fe_evt("update_toast by_hand=1 text=\"%s\"", text);
      osd_toast("%s", text);
   }
   if (home && upd_take_notice(text, sizeof(text), 0))
   {
      fe_evt("update_toast by_hand=0 text=\"%s\"", text);
      osd_toast("%s", text);
   }
}

void app_update_options(void)
{
   upd_set_daily(g_pcfg.update_check);
   fe_evt("update_check daily=%d", g_pcfg.update_check);
}

void ui_host_update_now(void)
{
   if (upd_busy())
      osd_toast(tr("toast.already_checking_for_updates"));
   else if (upd_check_now((time_t)plat_wallclock()) != 0)
      osd_toast(upd_busy() ? tr("toast.already_checking_for_updates")
                           : tr("toast.no_network_to_check_with"));
   else
      osd_toast(tr("toast.checking_for_updates"));
}

/* The home screen, once a frame (ui_vita_home.h): the day's check starts here
 * once it has been idle a while. */
void ui_host_home_idle(int idle)
{
#ifdef __vita__
   __atomic_store_n(&g_art_online_busy,
                    (online_active() || link_is_active()) ? 1 : 0,
                    __ATOMIC_RELEASE);
#endif
   upd_poll(idle, (time_t)plat_wallclock());
   update_say(1);
}

/* ---- "Save clip" (clip_export.h) ---------------------------------------------
 * The last ten seconds of the game, from the previews' own recording, as an
 * animated PNG in clips/<game>-<date>.png: copied in a moment here, encoded
 * on a thread of its own, announced by a toast when the file is there. */
static int clip_save_now(void)
{
   char stem[96], path[APP_PATH_CAP], dir[APP_PATH_CAP];
   time_t now = plat_wallclock();
   struct tm tm;
   unsigned n;
   char *dot;
   int rc = CLIPX_FAIL;

   if (!g_game_loaded)
      return CLIPX_NONE;
   snprintf(stem, sizeof(stem), "%s", base_name(g_game.rom_path));
   dot = strrchr(stem, '.');
   if (dot && dot != stem)
      *dot = '\0';
   memset(&tm, 0, sizeof(tm));
   gmtime_r(&now, &tm);            /* plat_wallclock is local time already */
   if (path_fmt(dir, sizeof(dir), "%s/clips", g_app_root) != 0)
      return CLIPX_FAIL;
   mkdir(dir, 0777);
   for (n = 1; n < 100; n++)
   {
      char tail[16] = "";
      if (n > 1)
         snprintf(tail, sizeof(tail), "-%u", n);
      if (path_fmt(path, sizeof(path), "%s/%s-%04d%02d%02d-%02d%02d%02d%s.png",
                   dir, stem, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                   tm.tm_hour, tm.tm_min, tm.tm_sec, tail) != 0)
         return CLIPX_FAIL;
      if (file_size(path, NULL) != 0)
      {
         /* the core's frame time, as clip_save_game says it */
         rc = clip_export_start(path, 16743, ui_active());
         break;
      }
   }
   fe_evt("clip_export start rc=%d file=%s", rc, path);
   return rc;
}

int ui_host_clip_save(void)
{
   return clip_save_now();
}

/* The end of an export, from the game loop and from every menu's tick. */
static void clip_export_service(void)
{
   char path[APP_PATH_CAP];
   unsigned frames = 0, bytes = 0;
   int ok = 0;
   if (!clip_export_take(&ok, path, sizeof(path), &frames, &bytes))
      return;
   fe_evt("clip_export done ok=%d frames=%u bytes=%u file=%s", ok, frames,
          bytes, path);
   if (ok)
      osd_toast(tr("toast.clip_saved"));
   else
      osd_toast(tr("toast.the_clip_could_not_be_saved"));
}

/* keys_script (g_sw): the buttons of keys.txt, frame by frame. */
static gbalink_script g_keys;
static int g_keys_on;
static unsigned g_keys_seen;          /* frames looked at so far */

static void keys_script_start(void)
{
   char path[APP_PATH_CAP];
   if (!g_sw.keys_script || g_keys_on)
      return;
   g_sw.keys_script = 0;                 /* the first game only */
   memset(&g_keys, 0, sizeof(g_keys));
   path_fmt(path, sizeof(path), "%s/keys.txt", g_app_root);
   if (gbalink_script_load(&g_keys, path, 60u * 60u * 10u) != 0)
   {
      fe_evt("keys_script FAILED path=%s", path);
      return;
   }
   g_keys_on = 1;
   g_keys_seen = 0;
   fe_evt("keys_script on path=%s frames=%u", path, g_keys.n);
}

static void keys_script_end(void)
{
   if (!g_keys_on)
      return;
   g_keys_on = 0;
   gbalink_script_free(&g_keys);
}

/* The script's buttons (GBA KEYINPUT order) as the joypad mask the core
 * is given (RETRO_DEVICE_ID_JOYPAD_* bits). */
static uint32_t keys_script_mask(unsigned frame)
{
   static const unsigned char to_retro[10] = {
      8 /*A*/, 0 /*B*/, 2 /*SELECT*/, 3 /*START*/, 7 /*RIGHT*/, 6 /*LEFT*/,
      4 /*UP*/, 5 /*DOWN*/, 11 /*R*/, 10 /*L*/ };
   uint32_t k, m = 0;
   unsigned i;
   if (!g_keys_on)
      return 0;
   k = gbalink_script_keys(&g_keys, frame);
   for (i = 0; i < 10; i++)
      if (k & (1u << i))
         m |= 1u << to_retro[i];
   return m;
}

/* Once a frame from the game loop: the script's screenshots and marks. */
static void keys_script_frame(unsigned frame)
{
   if (!g_keys_on)
      return;
   for (; g_keys_seen < frame && g_keys_seen < g_keys.n; g_keys_seen++)
   {
      if (g_keys.dump && g_keys.dump[g_keys_seen])
         g_shot_pending = 1;
      if (g_keys.mark && g_keys.mark[g_keys_seen])
         fe_evt("keys_script mark frame=%u %s", g_keys_seen,
                g_keys.mark[g_keys_seen]);
   }
}

static uint32_t g_game_keys;           /* what sink_input last gave the core */
static int g_game_console = -1;        /* FE_CONSOLE_* of the running game  */

/* TURBO BUTTONS (psp/ctl_map.h, GBAdhoc 4.0; Settings > Controls > Turbo
 * buttons).  The pulse is counted in emulated frames, so it is ORed in here,
 * where each frame's buttons are asked for -- a catch-up frame gets the
 * press its frame number says, as a frame drawn would.  Stepped once per
 * pad sample in game_loop; stopped whenever play stops (the menu, a loaded
 * state, rewinding, leaving the game, sleep) and off during a link. */
static ctl_turbo g_turbo;

static uint32_t sink_input(void)
{
   uint32_t frame = fe_host_frame_count();
   g_game_keys = g_app_keys | keys_script_mask(frame);
   if (g_turbo.live)
      g_game_keys |= ctl_turbo_mask(&g_pcfg.controls, &g_turbo, frame);
   return g_game_keys;
}

static void sink_yield(void)
{
   plat_sleep_us(1000);
}

static void loading_progress(unsigned loaded, unsigned total)
{
   ui_loading_update(total ? tr("app.reading_rom") : tr("app.checking_cartridge"), loaded,
                     total);
}

static void loading_stage(const char *stage)
{
   ui_loading_update(stage, 0, 0);
}

/* ---- the I/O worker -------------------------------------------------------
 * The event log and the GBA battery save are written by a low-priority
 * thread, as on the PSP (ADR-0024/0025): a write to the memory card takes
 * anything from under a millisecond to tens of them, and a frame has 16.7.
 * fe_evt and fe_host each allow exactly one consumer, so the order in
 * io_start/io_stop matters; fe_host.h has the contract.  The worker lives
 * for one game: started after the boot, stopped before the unload, so the
 * save is single-threaded at both ends.  With no thread (plat_worker_start
 * failed, the switch, or the twin's default) both stay synchronous and
 * fe_host checks the save every 300 frames itself. */

static void io_step(void)
{
   fe_evt_service();
   fe_host_sram_service_io();
   link_local_io();             /* the local link's partner has a save too */
   rewind_worker();             /* the newest state's XOR and squeeze */
   clip_worker();               /* the preview's newest frame, squeezed */
   resume_worker();             /* where the game was left (resume_take) */
}

static void io_yield(void)
{
   plat_sleep_us(1000);
}

static const fe_host_io g_io = { plat_worker_wake, io_yield };

/* Browser logging owns the same worker only while no game is booted. */
static int g_menu_writer, g_menu_logging;
static void menu_log_step(void) { fe_evt_service(); }
static void menu_log_wake(void)
{
   if (fe_evt_pending() >= 4096) plat_worker_wake();
}
/* No worker thread (io_thread = 0, a worker that would not start, the twin's
 * default): the menu's ring used to fill after ~25 s in a long screen (the
 * share room, a transfer) and every later line was dropped, "exit ok"
 * included.  This thread is then the ring's only consumer, so it drains it
 * itself -- one write when 12 KB of its 16 KB are queued, never per frame. */
static void menu_log_wake_sync(void)
{
   if (fe_evt_pending() >= 12288) fe_evt_service();
}
static void menu_log_start(void)
{
#ifdef GPSP_NO_TELEMETRY
   return;
#endif
   if (g_menu_logging) return;
   g_menu_logging = 1;
   fe_evt_set_buffered(); /* failed start must not become per-frame card I/O */
   g_menu_writer = g_sw.io_thread &&
      plat_worker_start(menu_log_step, 250000) == 0;
   fe_evt_set_async(g_menu_writer ? menu_log_wake : menu_log_wake_sync);
   fe_evt("menu_writer on=%d buffer_only=%d", g_menu_writer, !g_menu_writer);
}
static int menu_log_stop(void)
{
   if (!g_menu_logging) return 1;
   if (g_menu_writer && !plat_worker_stop_checked()) return 0;
   fe_evt_finish_buffered(); /* the sole consumer has demonstrably ended */
   g_menu_writer = g_menu_logging = 0;
   return 1;
}

/* bubble.bin takes over; it starts this program again when it is done. */
void ui_host_bubble_go(void)
{
   int rc, i;
   upd_stop();
   boot_guard_app_ready();          /* leaving on purpose is not a crash */
   artfetch_pause(1);
   (void)pcfg_save();
   fe_evt("bubble_go");
   rc = menu_log_stop() ? plat_exec_program("bubble.bin", "--bubble") : -1;
   /* taken: this program is being replaced, which may come a moment after the
    * call.  Going on would clear away the package bubble.bin is about to read. */
   for (i = 0; rc >= 0 && i < 200; i++)
      plat_sleep_us(50000);
   menu_log_start();
   artfetch_pause(0);
   fe_evt("bubble_go failed rc=%08x", (unsigned)rc);
}

static void game_log_wake(void)
{
   if (fe_evt_pending() >= 4096) plat_worker_wake();
}

static void io_start(void)
{
   /* 250 ms: how stale the log on the card may be.  The save's own cadence
    * (a scan every 5 s) is fe_host's. */
   g_worker = g_sw.io_thread && plat_worker_start(io_step, 250000) == 0;
   if (g_worker)
   {
      /* The log: the worker writes it every 250 ms anyway; a wake for each
       * line made it write a few bytes (12-15 ms of card time) up to once
       * a frame (lessons-audit 2).  Woken early only with 4 KiB waiting. */
      fe_evt_set_async(game_log_wake);
      /* The battery file: the GBA's blocks are scanned and written there;
       * a GB, GBC, NES or WonderSwan cartridge's RAM is snapshotted on this
       * thread (gb_save_flush_periodic, a memcpy) and only the write --
       * temporary file, renames, each a walk of a big ROM folder -- goes
       * to the worker (lessons-audit 1e: it was a visible hitch). */
      fe_host_set_io(&g_io);
   }
   rewind_set_async(g_worker ? plat_worker_wake : NULL);
   clip_set_async(g_worker ? plat_worker_wake : NULL);
   fe_evt("io_worker on=%d sram_async=%d", g_worker, g_worker);
}

static void io_stop(void)
{
   if (!g_worker)
      return;
   plat_worker_stop();          /* the worker's last pass, then it is gone */
   rewind_set_async(NULL);
   clip_set_async(NULL);
   fe_host_set_io(NULL);
   fe_evt_set_async(NULL);      /* drains the log's ring on this thread    */
   fe_host_sram_sync();         /* whatever the writer had not finished    */
   g_worker = 0;
}

/* ---- pacing --------------------------------------------------------------- */

static void app_look_window_reset(void);

void app_pace_reset(void)
{
   ho_time_baseline();          /* stopped time is not lost time */
   app_look_window_reset();     /* ...nor a second of play for the look */
   g_app_vc_target = plat_vcount();
   g_next_ns = plat_time_us() * 1000ull;
   g_catchup = 0;
}

unsigned app_vcount(void)
{
   return plat_vcount();
}

/* Wait out the rest of this frame's slot.  Called after the frame's work;
 * the network is looked at again while waiting (link_idle_pump). */
static void pace_frame(void)
{
   if (g_sw.pace_mode == PACE_VSYNC)
   {
      /* Present on the refresh AFTER the one the last frame used.  Counting
       * against the display's absolute counter instead of calling "wait for
       * a vblank" once means a frame that overran consumes the refresh it
       * overran into; a plain wait would add a second one on top and drop
       * to 30 fps the moment a frame cost 17 ms (ADR-0047 on the PSP). */
      unsigned vc;
      int behind;
      g_app_vc_target++;
      vc = plat_vcount();
      behind = (int)(vc - g_app_vc_target);
      if (behind > (g_catchup_ok ? CATCHUP_HORIZON : PACE_RESYNC_VB))
      {
         g_app_vc_target = vc;
         g_pace_forgiven++;
      }
      else if (behind >= 1)
      {
         /* a whole refresh or more lost: owed (catching up, above) */
         g_pace_late++;
         if (g_catchup_ok)
            g_catchup = (unsigned)behind;
         else if (g_sw.drain)
            /* Keep full speed off (or a link session, fast forward): the
             * time is lost, the game slows down with the console.  The
             * same pacing as staying a refresh behind (the wait below would
             * do it), but `late` counts the moment, not every frame after. */
            g_app_vc_target = vc;
      }
      while ((int)(plat_vcount() - g_app_vc_target) < 0)
      {
         link_idle_pump();
         plat_wait_vblank();
      }
      /* A FRAME STARTS ONCE THE LAST PICTURE IS SHOWN.  The display queue
       * holds two pictures; a present that finds the one before still
       * queued waits in the queue for a refresh, and from then on every
       * picture reaches the glass a refresh later than it could (measured:
       * the present waiting ~9 ms each frame, `late` counting every
       * frame).  So the frame waits here instead, before it reads the pad;
       * the refresh this costs the game is a frame owed, and caught up.
       * Not when frames are owed already: those run without a picture, so
       * the queue has their time to empty, and waiting here would only
       * stretch the gap in the sound (the game's samples come with its
       * frames; measured on the twin: three 25 ms frames in a row were a
       * gap with the wait, none without it). */
      /* (Smooth hand-over: the mailbox's gate is the back-pressure; the
       * drawing thread waits for the display, this one does not.) */
      if (!g_catchup && !ho_threaded())
      {
         static unsigned stuck;
         const int st = vid_present_state();
         const int mask = g_sw.drain == 2 ? 1 : g_sw.drain == 1 ? 2 : 0;
         int n = 0;
         g_q_taken += st & 1;
         g_q_glass += (st >> 1) & 1;
         while (mask && (vid_present_state() & mask) && n < 2)
         {
            link_idle_pump();
            plat_wait_vblank();
            n++;
         }
         g_q_waits += (unsigned)n;
         /* A display that never says "shown" (a system overlay owning the
          * screen, a firmware that answers otherwise) would halve the frame
          * rate: two refreshes waited for nothing, many frames running, and
          * the wait is given up for the session. */
         stuck = n >= 2 ? stuck + 1 : 0;
         if (stuck >= 30)
         {
            fe_evt("drain off reason=never_shown state=%d", st);
            g_sw.drain = 0;
            stuck = 0;
         }
      }
   }
   else
   {
      uint64_t now_ns = plat_time_us() * 1000ull;
      g_next_ns += g_frame_ns;
      if (now_ns > g_next_ns + (g_catchup_ok ? CATCHUP_HORIZON : PACE_RESYNC_VB)
                               * g_frame_ns)
      {
         g_next_ns = now_ns;
         g_pace_forgiven++;
      }
      else if (now_ns >= g_next_ns)
      {
         g_pace_late++;
         if (g_catchup_ok && now_ns - g_next_ns >= g_frame_ns)
            g_catchup = (unsigned)((now_ns - g_next_ns) / g_frame_ns);
      }
      else
      {
         link_idle_pump();
         plat_sleep_us((uint32_t)((g_next_ns - now_ns) / 1000ull));
      }
      /* link_vita.c's stall budget reads the refresh this frame is for. */
      g_app_vc_target = plat_vcount();
   }
}

/* How fast the pacer runs the game relative to the active console, in
 * millionths: the resampler's starting point (audio_vita.h). */
static unsigned pace_speed_x1e6(void)
{
   if (g_sw.pace_mode == PACE_VSYNC)
   {
      double fps_x1000 = GBA_FPS_X1000;
      if (g_game_console == FE_CONSOLE_NES)
      {
         double nf = gbmux_nes_fps();
         if (nf > 1.0 && nf <= 55.0)
            return 1000000u;     /* PAL NES: gbcore_mux paces 50.007 Hz to display */
         if (nf > 55.0)
            fps_x1000 = nf * 1000.0;
      }
      else if (g_game_console == FE_CONSOLE_WSWAN)
      {
         /* wscore paces 75.47 Hz to 60000/1001 Hz across each refresh call. */
         fps_x1000 = 60000.0 * 1000.0 / 1001.0;
      }
      return (unsigned)((double)plat_refresh_mhz() * 1000000.0 / fps_x1000 + 0.5);
   }
   return 1000000u;
}

void app_audio_flush(void)
{
   audio_flush();
}

/* ---- the frame the player was looking at ------------------------------------ */

const uint16_t *app_last_frame(unsigned *w, unsigned *h, size_t *pitch_bytes)
{
   if (w) *w = g_last.w;
   if (h) *h = g_last.h;
   if (pitch_bytes) *pitch_bytes = g_last.pitch;
   return g_last.pix;
}

const uint16_t *app_shown_frame(unsigned *w, unsigned *h, size_t *pitch_bytes)
{
   if (w) *w = g_show.w;
   if (h) *h = g_show.h;
   if (pitch_bytes) *pitch_bytes = g_show.pitch;
   return g_show.pix;
}

void app_frame_forget(void)
{
   memset(&g_last, 0, sizeof(g_last));
   memset(&g_show, 0, sizeof(g_show));
}

/* The wide picture is the single game's: with two machines on this console
 * each has its half of the screen.  Called wherever one of the three things
 * it depends on changes (the Settings row, the console in context, the
 * pair starting or stopping); vita.ini's `wide` overrides the row. */
void app_wide_apply(void)
{
   int mode = pcfg_display_console() == FE_CONSOLE_GBA ? g_pcfg.wide : WIDE_OFF;
   int fill = g_pcfg.wide_fill;
   if (g_sw.wide >= 0)
      mode = g_sw.wide & 7;
   if (link_local_active())
      mode = WIDE_OFF;
   if (look_rung(5) && g_sw.wide < 0)
      mode = WIDE_OFF;             /* the look governor's last rung */
   if (g_sw.wide_fill >= 0)
      fill = g_sw.wide_fill;
   if (mode != g_wide_mode || fill != g_wide_fill)
   {
      g_wide_mode = mode;
      g_wide_fill = fill;
      wide_set_fill(fill);
      wide_set(mode);
      fe_evt("wide mode=%d fill=%d margin=%d profile=%d name=\"%s\"", mode,
             fill, wide_margin_px(), wide_profile_id(), wide_profile_name());
   }
}

int app_snapshot_take(void)
{
   unsigned w = g_last.w, h = g_last.h, y;
   const uint16_t *src = g_last.pix;
   unsigned max_w = g_game_console == FE_CONSOLE_GBA ? 240u : PSP_STATE_SHOT_MAX_W;
   unsigned max_h = g_game_console == FE_CONSOLE_GBA ? 160u : PSP_STATE_SHOT_MAX_H;

   if (!src || !w || !h)
      return g_snap_have;         /* keep what there is */
   if (w > max_w)
   {
      src += (w - max_w) / 2;
      w = max_w;
   }
   if (h > max_h)
   {
      src += ((h - max_h) / 2) * (g_last.pitch / sizeof(uint16_t));
      h = max_h;
   }
   memset(g_snap, 0, sizeof(g_snap));
   vid_frame_to_psp565(g_snap, SNAP_TEX, src, w, h, g_last.pitch);
   /* The edge texels once more, right and below, as the PSP's snapshot has
    * them: a filtered tap past the picture's edge reads the edge, not
    * black. */
   if (w < SNAP_TEX)
   {
      for (y = 0; y < h; y++)
         g_snap[y * SNAP_TEX + w] = g_snap[y * SNAP_TEX + w - 1];
   }
   if (h < SNAP_TEX)
      memcpy(g_snap + h * SNAP_TEX, g_snap + (h - 1) * SNAP_TEX,
             (w < SNAP_TEX ? w + 1 : w) * sizeof(uint16_t));
   /* The renderer keeps a GPU texture per pointer: these bytes changed. */
   vid_tex_invalidate(g_snap, sizeof(g_snap));
   g_snap_w = w;
   g_snap_h = h;
   g_snap_have = 1;
   return 1;
}

/* The home screen's picture of a game (vita/ui_vita_home.h): the last
 * frame the player saw, written when the game is left as
 * scenes/<game>.shot -- the .shot format of a save state's preview, so one
 * reader serves both.  A failed write leaves nothing (no torn picture). */
static void scene_save(void)
{
   menu_files_art_changed();   /* scenes/: the list's names are stale */
   char stem[96], path[APP_PATH_CAP];
   unsigned char hdr[PSP_STATE_THUMB_HEADER_SIZE];
   char *dot;
   unsigned y;
   FILE *f;
   int ok;

   if (!g_snap_have || !g_snap_w || !g_snap_h ||
       g_snap_w > PSP_STATE_SHOT_MAX_W || g_snap_h > PSP_STATE_SHOT_MAX_H)
      return;
   snprintf(stem, sizeof(stem), "%s", base_name(g_game.rom_path));
   dot = strrchr(stem, '.');
   if (dot && dot != stem)
      *dot = '\0';
   if (path_fmt(path, sizeof(path), "%s/scenes/%s.shot", g_app_root,
                stem) != 0)
      return;
   psp_state_shot_header(hdr, g_snap_w, g_snap_h);
   f = fopen(path, "wb");
   if (!f)
      return;
   ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
   /* g_snap's stride is the .shot's (SNAP_TEX = PSP_STATE_SHOT_STRIDE) */
   for (y = 0; ok && y < g_snap_h; y++)
      ok = fwrite(g_snap + (size_t)y * SNAP_TEX, 2, PSP_STATE_SHOT_STRIDE, f)
           == PSP_STATE_SHOT_STRIDE;
   if (fclose(f) != 0)
      ok = 0;
   if (!ok)
      remove(path);
   fe_evt("scene_save ok=%d w=%u h=%u", ok, g_snap_w, g_snap_h);
}

typedef char snap_is_shot_stride[SNAP_TEX == PSP_STATE_SHOT_STRIDE ? 1 : -1];

/* The home screen's preview of a game (clip_vita.h): the last ten seconds
 * played, written when the game is left as clips/<game>.clip.  A game
 * played for less than three seconds keeps the clip it had. */
static void clip_save_game(void)
{
   char stem[96], path[APP_PATH_CAP];
   clip_stats st;
   char *dot;
   uint64_t t0;
   int rc;

   snprintf(stem, sizeof(stem), "%s", base_name(g_game.rom_path));
   dot = strrchr(stem, '.');
   if (dot && dot != stem)
      *dot = '\0';
   if (path_fmt(path, sizeof(path), "%s/clips/%s.clip", g_app_root,
                stem) != 0)
      return;
   t0 = plat_time_us();
   /* a core frame: 280896 cycles of 16.78 MHz (GBA), 70224 of 4.19 MHz
    * (GB, GBC) -- the same 59.73 Hz */
   rc = clip_save(path, 16743);
   clip_get_stats(&st);
   fe_evt("clip_save rc=%d saved=%u calm_cut=%u frames=%u keys=%u ticks=%u "
          "bytes=%u kept=%u skipped=%u enc_us_avg=%u enc_us_max=%u "
          "write_ms=%u", rc, st.saved, st.calm_cut, st.frames, st.keys,
          st.ticks, (unsigned)st.bytes, st.kept, st.skipped,
          st.kept ? (unsigned)(st.enc_us_sum / st.kept) : 0, st.enc_us_max,
          (unsigned)((plat_time_us() - t0) / 1000));
}

void app_backdrop_from_snapshot(void)
{
   ui_set_backdrop(g_snap_have ? g_snap : NULL, (int)g_snap_w, (int)g_snap_h);
}

/* THE IN-GAME MENU OPENS OVER THE GAME (docs/UI-OVERLAY.md): the core is
 * paused from this frame on, so the snapshot is the picture the player was
 * looking at, and the menu draws it, scrimmed, behind every page. */
static void app_look_save(const char *why);

static void menu_open(const char *via)
{
   app_look_save("menu");       /* what the look governor learned so far */
   app_snapshot_take();
   app_backdrop_from_snapshot();
   ui_open();
   g_chord_frames = 0;
   fe_evt("menu_open via=%s frame=%u", via, fe_host_frame_count());
}

/* ---- save states -------------------------------------------------------------
 * Five slots beside the ROM, named and formatted exactly as the PSP writes
 * them (psp/state_slots.h; psp/main_psp.c state_thumb_write /
 * state_shot_write), so a state made on either console previews on the
 * other.  One difference in how the bytes are made: the PSP's core emits
 * its frames in the PSP's channel order already, the Vita's in libretro's,
 * so the frame is converted first (vid_frame_to_psp565). */

static uint16_t g_conv[PSP_STATE_SHOT_MAX_W * PSP_STATE_SHOT_MAX_H];

/* The frame the previews are made from, in PSP order, tightly packed at its
 * own size (240x160 GBA, 160x144 GB/GBC).  0 = there is one. */
static int preview_frame(unsigned *w, unsigned *h)
{
   if (!g_last.pix || !g_last.w || !g_last.h ||
       g_last.w > PSP_STATE_SHOT_MAX_W || g_last.h > PSP_STATE_SHOT_MAX_H ||
       g_last.pitch < g_last.w * sizeof(uint16_t))
      return -1;
   vid_frame_to_psp565(g_conv, (int)g_last.w, g_last.pix, g_last.w, g_last.h,
                       g_last.pitch);
   *w = g_last.w;
   *h = g_last.h;
   return 0;
}

/* `<state>.thumb`: 16-byte header ("STH1", w, h, stride as u16), then a
 * 64x42 picture.  3:2 like a GBA screen; a narrower frame keeps its shape
 * and is pillarboxed (a GB screen becomes 47x42, centred on black). */
static int state_thumb_write(const char *state_file, unsigned sw, unsigned sh)
{
   uint16_t thumb[PSP_STATE_THUMB_WIDTH * PSP_STATE_THUMB_HEIGHT];
   unsigned char hdr[PSP_STATE_THUMB_HEADER_SIZE] = { 0 };
   char path[PSP_STATE_THUMB_PATH_CAP];
   unsigned x, y, x0, dw;
   FILE *f;
   int ok;

   if (psp_state_thumb_path(path, sizeof(path), state_file) != 0)
      return -1;
   dw = PSP_STATE_THUMB_WIDTH;
   if (sw * PSP_STATE_THUMB_HEIGHT < dw * sh)
      dw = (sw * PSP_STATE_THUMB_HEIGHT + sh / 2) / sh;
   x0 = (PSP_STATE_THUMB_WIDTH - dw) / 2;
   memset(thumb, 0, sizeof(thumb));
   for (y = 0; y < PSP_STATE_THUMB_HEIGHT; y++)
   {
      const uint16_t *src = g_conv + (size_t)(y * sh / PSP_STATE_THUMB_HEIGHT) * sw;
      for (x = 0; x < dw; x++)
         thumb[y * PSP_STATE_THUMB_WIDTH + x0 + x] = src[x * sw / dw];
   }
   memcpy(hdr, PSP_STATE_THUMB_MAGIC, 4);
   hdr[4] = PSP_STATE_THUMB_WIDTH;
   hdr[6] = PSP_STATE_THUMB_HEIGHT;
   hdr[8] = PSP_STATE_THUMB_WIDTH;
   f = fopen(path, "wb");
   if (!f)
      return -1;
   ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
        fwrite(thumb, 1, sizeof(thumb), f) == sizeof(thumb);
   if (fclose(f) != 0)
      ok = 0;
   if (!ok)
      remove(path);
   return ok ? 0 : -1;
}

/* `<state>.shot`: the same header with the frame's own size, then its rows
 * at the page texture's stride of 256 texels (zero beyond the picture). */
static int state_shot_write(const char *state_file, unsigned sw, unsigned sh)
{
   uint16_t row[PSP_STATE_SHOT_STRIDE];
   unsigned char hdr[PSP_STATE_THUMB_HEADER_SIZE];
   char path[PSP_STATE_SHOT_PATH_CAP];
   unsigned y;
   FILE *f;
   int ok;

   if (psp_state_shot_path(path, sizeof(path), state_file) != 0)
      return -1;
   psp_state_shot_header(hdr, sw, sh);
   f = fopen(path, "wb");
   if (!f)
      return -1;
   ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
   memset(row, 0, sizeof(row));
   for (y = 0; ok && y < sh; y++)
   {
      memcpy(row, g_conv + (size_t)y * sw, sw * sizeof(uint16_t));
      ok = fwrite(row, 1, sizeof(row), f) == sizeof(row);
   }
   if (fclose(f) != 0)
      ok = 0;
   if (!ok)
      remove(path);                /* a torn picture is never left */
   return ok ? 0 : -1;
}

/* Slot 1..5.  0 = the state is on the card.  The previews are companions: a
 * failed one is removed (never a stale picture beside a new state) and does
 * not fail the save. */
static int state_save_slot(unsigned slot)
{
   char path[PSP_FILE_PATH_CAP];
   unsigned w = 0, h = 0;
   int thumb_rc = -1, shot_rc = -1;
   uint64_t t0 = plat_time_us();

   if (psp_state_path_for_slot(path, sizeof(path), g_game.state_path,
                               slot) != 0)
      return -1;
   if (fe_host_state_locked(path))
   {
      fe_evt("state_save slot=%u refused=locked", slot);
      return -3;                   /* the slot's lock (Save states: L) */
   }
   if (fe_host_state_save(path) != 0)
      return -1;
   /* the slot's picture before this save goes with its .bak (Undo save) */
   fe_host_state_keep_companions(path);
   if (preview_frame(&w, &h) == 0)
   {
      thumb_rc = state_thumb_write(path, w, h);
      shot_rc = state_shot_write(path, w, h);
   }
   if (thumb_rc != 0)
   {
      char p[PSP_STATE_THUMB_PATH_CAP];
      if (psp_state_thumb_path(p, sizeof(p), path) == 0)
         remove(p);
   }
   if (shot_rc != 0)
   {
      char p[PSP_STATE_SHOT_PATH_CAP];
      if (psp_state_shot_path(p, sizeof(p), path) == 0)
         remove(p);
   }
   /* The local link's partner and the cable go beside it. */
   if (link_local_active())
      link_local_state_saved(path);
   fe_evt("state_save slot=%u thumb=%d shot=%d us=%u", slot, thumb_rc,
          shot_rc, (unsigned)(plat_time_us() - t0));
   return 0;
}

static int state_load_path(const char *path, const char *via);
static void state_loaded(const char *path);

/* UNDO LOAD: the moment before a state load is kept in a hidden file
 * (Game.st0.undo, one per game), taken just before the load and put back by
 * the Save states page's Undo.  Loads made as a game starts (Continue, the
 * shelf) keep none: the "moment before" is a fresh boot. */
static int state_undo_path(char *out, size_t cap)
{
   char p[PSP_FILE_PATH_CAP];
   if (psp_state_path_for_slot(p, sizeof(p), g_game.state_path, 1) != 0)
      return -1;
   return snprintf(out, cap, "%s.undo", p) < (int)cap ? 0 : -1;
}

/* Taken to Game.st0.undo.new; the load that follows makes it the undo point
 * (state_undo_commit) -- a load that fails leaves the old one alone. */
static int state_undo_capture(const char *via)
{
   char u[PSP_FILE_PATH_CAP + 8], n[PSP_FILE_PATH_CAP + 12];
   int rc;
   if (state_undo_path(u, sizeof(u)) != 0)
      return -1;
   snprintf(n, sizeof(n), "%s.new", u);
   rc = fe_host_state_save(n);
   fe_evt("state_undo_capture via=%s rc=%d", via, rc);
   return rc;
}

static void state_undo_commit(int captured, int loaded)
{
   char u[PSP_FILE_PATH_CAP + 8], n[PSP_FILE_PATH_CAP + 12];
   if (!captured || state_undo_path(u, sizeof(u)) != 0)
      return;
   snprintf(n, sizeof(n), "%s.new", u);
   if (!loaded)
      remove(n);
   else
   {
      remove(u);
      if (rename(n, u) != 0)
         remove(n);
   }
}

static int state_load_slot(unsigned slot, const char *via)
{
   char path[PSP_FILE_PATH_CAP];
   int rc, captured;

   if (psp_state_path_for_slot(path, sizeof(path), g_game.state_path,
                               slot) != 0)
      return -1;
   captured = strcmp(via, "shelf") != 0 && state_undo_capture(via) == 0;
   {
      char alt[PSP_FILE_PATH_CAP];
      rc = fe_host_state_load(sidecar_read_path(path, g_game.legacy_state_path,
                                                g_game.state_path, alt,
                                                sizeof(alt)));
   }
   fe_evt("state_load slot=%u via=%s rc=%d", slot, via, rc);
   state_undo_commit(captured, rc == 0);
   if (rc == 0)
      state_loaded(path);
   return rc;
}

/* A state file other than a slot (Continue). */
static int state_load_path(const char *path, const char *via)
{
   int rc = fe_host_state_load(path);
   fe_evt("state_load path=%s via=%s rc=%d", path, via, rc);
   if (rc == 0)
      state_loaded(path);
   return rc;
}

/* Back to the moment before the last state load.  What is there now is kept
 * in its place, so a second Undo goes forward again. */
static int state_undo_load(void)
{
   char u[PSP_FILE_PATH_CAP + 8], t[PSP_FILE_PATH_CAP + 12];
   FILE *f;
   int rc;
   if (state_undo_path(u, sizeof(u)) != 0 || (f = fopen(u, "rb")) == NULL)
      return -1;
   fclose(f);
   snprintf(t, sizeof(t), "%s.now", u);
   if (fe_host_state_save(t) != 0)       /* now, aside */
      t[0] = '\0';
   rc = fe_host_state_load(u);
   fe_evt("state_undo_load rc=%d", rc);
   if (rc == 0)
   {
      state_loaded(u);
      if (t[0])
      {
         remove(u);
         rename(t, u);
      }
   }
   else if (t[0])
      remove(t);
   return rc;
}

/* What follows any loaded state. */
static void state_loaded(const char *path)
{
   {
      ctl_turbo_stop(&g_turbo); /* a loaded state starts with no auto-fire  */
      cheats_apply();           /* the state brought its own RAM back       */
      rewind_clear();           /* "a moment ago" was another timeline      */
      ra_state_loaded();        /* achievements' progress starts over       */
      clip_cut();               /* ...and the preview's next frame is whole */
      if (link_local_active())
         link_local_state_loaded(path);
      audio_flush();            /* what is queued belongs to the old timeline */
      ho_discard();             /* ...and so are the pictures in flight     */
      app_pace_reset();         /* a load is not a late frame               */
   }
}

/* ---- screenshots ---------------------------------------------------------------
 * The game's own frame at its own size, as a PNG in screenshots/: exact
 * pixels, no bars and no OSD -- with the wide view's margins when they are
 * on screen.  (The PSP writes the same frame as a BMP into its log folder;
 * a file a player goes looking for deserves a better name and place.) */
#define SHOT_MAX_W 448
static void screenshot_write(void)
{
   static unsigned char rgb[SHOT_MAX_W * PSP_STATE_SHOT_MAX_H * 3];
   char stem[80], path[APP_PATH_CAP];
   unsigned w = g_show.w, h = g_show.h, x, y, n;
   time_t now = plat_wallclock();
   struct tm tm;
   char *dot;

   if (!g_show.pix || !w || !h || w > SHOT_MAX_W ||
       h > PSP_STATE_SHOT_MAX_H)
   {
      toast_now(tr("toast.no_picture_to_save_yet"));
      return;
   }
   for (y = 0; y < h; y++)
   {
      const uint16_t *s = (const uint16_t *)
         ((const unsigned char *)g_show.pix + (size_t)y * g_show.pitch);
      unsigned char *d = rgb + (size_t)y * w * 3;
      for (x = 0; x < w; x++, d += 3)
      {
         unsigned v = s[x], r = v >> 11, g = (v >> 5) & 0x3F, b = v & 0x1F;
         d[0] = (unsigned char)((r << 3) | (r >> 2));
         d[1] = (unsigned char)((g << 2) | (g >> 4));
         d[2] = (unsigned char)((b << 3) | (b >> 2));
      }
   }
   snprintf(stem, sizeof(stem), "%s", base_name(g_game.rom_path));
   dot = strrchr(stem, '.');
   if (dot && dot != stem)
      *dot = '\0';
   memset(&tm, 0, sizeof(tm));
   gmtime_r(&now, &tm);            /* plat_wallclock is local time already */
   if (g_sw.shot_dir[0])
   {
      /* vita.ini screenshots = <folder>: made if it is not there yet (one
       * level); a folder that cannot be used falls back to screenshots/ */
      struct stat st;
      if (stat(g_sw.shot_dir, &st) != 0)
         mkdir(g_sw.shot_dir, 0777);
      if (stat(g_sw.shot_dir, &st) != 0 || !S_ISDIR(st.st_mode))
      {
         fe_evt("screenshot_dir unusable path=%s", g_sw.shot_dir);
         g_sw.shot_dir[0] = '\0';
      }
   }
   for (n = 1; n < 100; n++)
   {
      char tail[16] = "";
      char dir[APP_PATH_CAP + 16];
      if (n > 1)
         snprintf(tail, sizeof(tail), "-%u", n);
      if (g_sw.shot_dir[0])
         snprintf(dir, sizeof(dir), "%s", g_sw.shot_dir);
      else
         snprintf(dir, sizeof(dir), "%s/screenshots", g_app_root);
      if (path_fmt(path, sizeof(path),
                   "%s/%s-%04d%02d%02d-%02d%02d%02d%s.png",
                   dir, stem, tm.tm_year + 1900, tm.tm_mon + 1,
                   tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, tail) != 0)
         break;
      if (file_size(path, NULL) != 0)
      {
         if (stbi_write_png(path, (int)w, (int)h, 3, rgb, (int)w * 3))
         {
            fe_evt("screenshot file=%s w=%u h=%u", path, w, h);
            toast_now(tr("toast.screenshot_saved"));
            return;
         }
         break;
      }
   }
   fe_evt("screenshot failed path=%s", path);
   toast_now(tr("toast.screenshot_could_not_be_saved"));
}

/* ---- power: suspend and resume ------------------------------------------------
 * The Vita suspends a process whole and resumes it with its memory and file
 * handles intact.  What has to happen around it: the battery save goes to
 * the card before the console may be left for days, the picture the player
 * was looking at is kept for the overlay he resumes into, and afterwards
 * nothing may treat the time asleep as a late frame or play sound queued
 * before it. */
static void power_service(void)
{
   {
      static int db_said;
      int records;
      if (!db_said && (records = gamedb_records()) >= 0)
      {
         db_said = 1;
         fe_evt("gamedb records=%d", records);
      }
   }
   unsigned e = plat_power_events();
   if (e & PLAT_POWER_SUSPEND)
   {
      fe_evt("power suspend game=%d frame=%u info=%08x", g_game_loaded,
             g_game_loaded ? fe_host_frame_count() : 0u, plat_power_info());
      link_power(0);
      link_local_power(0);
      if (g_game_loaded)
      {
         if (!ui_active())
            app_snapshot_take();
         /* force = written and drained before this returns */
         fe_host_sram_flush(1);
         cheats_flush();
      }
   }
   if (e & (PLAT_POWER_SUSPEND | PLAT_POWER_RESUME))
      ctl_turbo_stop(&g_turbo);   /* the console slept: auto-fire is over */
   if (e & PLAT_POWER_RESUME)
   {
      fe_evt("power resume game=%d", g_game_loaded);
      (void)cpuclk_reapply();   /* the clocks may come back at their defaults */
      link_power(1);
      link_local_power(1);
      if (g_game_loaded)
      {
         gbcam_resume();
         audio_flush();
         app_pace_reset();
         /* Back into the frozen frame with a plate over it, not straight
          * into a game nobody is holding yet.  The in-game menu already is
          * that. */
         if (!ui_active())
            g_wake_menu = 1;
      }
   }
}

/* Once per refresh inside the UI's modal screens (the game list, the pause
 * overlay, the loading screen, a notice): pspcompat.c calls this after each
 * wait for the vertical blank, so what the game loop does once a frame for
 * the machine keeps happening while a screen of ui_psp.c owns the loop. */
static void modal_tick(void)
{
   plat_present_hook();
   power_service();
   cpuclk_tick();               /* the second clock measurement, 8 s in */
   {
      /* the app has been drawing its screens for 1.5 s: this start worked */
      static unsigned guard_frames;
      if (guard_frames < 90 && ++guard_frames == 90)
         boot_guard_app_ready();
   }
   ra_pump();                   /* the server's answers, in the menus too */
   upd_poll(0, (time_t)plat_wallclock());   /* collects; starts nothing here */
   update_say(0);
   clip_export_service();
   if (plat_quit_requested())
      g_running = 0;
}

/* ---- the OSD -------------------------------------------------------------------- */

static char g_fps_text[40];            /* the FPS chip, as last set */

/* The three chips as the game shows them: fast forward (top right), the
 * frame rate (top left), the session (bottom right). */
static void osd_chips_restore(void)
{
   char chip[32];
   if (g_ff.on)
   {
      snprintf(chip, sizeof(chip), ">> %s", pcfg_ff_name());
      osd_chip_ff(chip);
   }
   else
      osd_chip_ff(NULL);
   osd_chip_fps(g_pcfg.show_fps && g_fps_text[0] ? g_fps_text : NULL);
   osd_session_chip_refresh();
}

/* The answer to a button the player has just pressed -- "Video: fit",
 * "State saved" -- replaces whatever toast is up instead of joining the
 * queue behind it: osd_psp.c shows its queue one at a time, 2.5 s each, so
 * the fifth press of the preset button would otherwise be answered twelve
 * seconds late.  (Toasts that report events, the link's, still queue.)
 * osd_reset forgets the chips too, so they are set again. */
static void toast_now(const char *fmt, ...)
{
   char msg[80];
   va_list ap;

   va_start(ap, fmt);
   vsnprintf(msg, sizeof(msg), fmt, ap);
   va_end(ap);
   osd_reset();
   osd_chips_restore();
   osd_toast("%s", msg);
}


/* ui_host_hooks.h: the look of the console in context goes to whoever draws
 * it -- a GBA's colours and the blend to the renderer, a Game Boy Color's
 * colours to its core (which re-converts its palettes before the next line;
 * display only, nothing a state or a link's hash holds).  At every boot and
 * whenever the Settings rows change. */
/* The rows the player set by hand (look_glue.h): a row on Auto or at its
 * default is the governor's. */
static unsigned app_look_user_rows(void)
{
   const int c = pcfg_display_console();
   unsigned u = 0;
   if (g_pcfg.quality != PCFG_QUALITY_AUTO)
      u |= 1u << LOOK_ROW_QUALITY;
   if (g_pcfg.glow != PCFG_GLOW_DEF || g_pcfg.ambient != PCFG_AMB_ART_GAME)
      u |= 1u << LOOK_ROW_AMBIENT;
   if (g_pcfg.ghost)
      u |= 1u << LOOK_ROW_BLEND;
   if (c == FE_CONSOLE_GBA ? g_pcfg.wide != PCFG_WIDE_DEF
                           : c == FE_CONSOLE_NES && g_pcfg.nes_wide != 0)
      u |= 1u << LOOK_ROW_WIDE;
   return u;
}

/* upscale_vita.c: the governor's own reading of the upscalers' job time */
unsigned upscale_second_avg_us(void);

void ui_host_look_changed(void)
{
   int c = pcfg_display_console();
   /* the look governor (look_glue.h): what is set by hand is not its */
   look_set_user_rows(app_look_user_rows());
   ahead_picture_reset();      /* another Image quality, another cost for the picture side */
   vid_set_quality(g_pcfg.quality);
   /* the cap is read once the drawing thread is idle (vid_set_quality waits
    * for it): look_quality_cap also moves the MMPX flag the drawing side reads */
   ho_guard();
   upscale_look_cap(look_quality_cap());
   /* LCD colours: the renderer's table (GBA, WonderSwan, NES), or the Game
    * Boy Color's own core (gbcore); a Game Boy has its palette row */
   vid_set_look(c == FE_CONSOLE_GBA ? g_pcfg.color
                : c == FE_CONSOLE_WSWAN && g_pcfg.color ? VID_COLOR_WS
                : c == FE_CONSOLE_NES && g_pcfg.color ? VID_COLOR_NES
                : VID_COLOR_RAW,
                pcfg_ghost_modes(c) && !look_rung(3) ? g_pcfg.ghost : 0);
   vid_set_overlays(g_pcfg.scan, g_pcfg.grid);
   vid_set_crt(g_pcfg.crt);
   vid_set_curve(g_pcfg.curve);
   vid_set_text_look(g_pcfg.text_large, g_pcfg.contrast);
   /* Settings > Display > Screen: Auto is a PS TV on a PS TV, else the
    * reference; folded into the colour table (video_vita.c look_lut) */
   vid_set_screen(pk_screen_resolve(g_pcfg.screen, plat_is_pstv()));
   vid_ambient_strength(g_pcfg.glow);
   vid_ambient_mode(app_ambient_mode());
   if (c == FE_CONSOLE_GBC)
      gbmux_set_color_correction(g_pcfg.color ? 1 : 0);
   if (c == FE_CONSOLE_NES)
      app_nes_options();             /* the wide view's soft edges follow the glow */
   fe_evt("display_look console=%s color=%d ghost=%d scan=%d grid=%d glow=%d "
          "wide=%d wide_fill=%d", pcfg_console_tag(c), g_pcfg.color,
          g_pcfg.ghost, g_pcfg.scan, g_pcfg.grid, g_pcfg.glow, g_pcfg.wide,
          g_pcfg.wide_fill);
   fe_evt("display_screen console=%s crt=%d screen=%s profile=%s",
          pcfg_console_tag(c), g_pcfg.crt, pk_screen_tag(g_pcfg.screen),
          pk_screen_tag(vid_screen_profile()));
   fe_evt("display_quality console=%s quality=%d", pcfg_console_tag(c),
          g_pcfg.quality);
   app_wide_apply();
}

/* ---- the look governor (look_glue.h) ------------------------------------- */
/* (g_overlay_name: declared at the top of the file) */
static struct
{
   uint32_t gen;                  /* the generation applied */
   uint64_t t0;                   /* this second's start (0: not started) */
   unsigned vc0;                  /* the display's count then */
   uint64_t emu_sum;              /* the drawn frames' own work this second */
   unsigned emu_n;
   uint64_t draw0;                /* the drawing side's totals then */
   uint32_t drawn0;
   unsigned late0;
} g_lk;

/* The governed look, applied (at a safe point: the xBRZ factor's change
 * makes new textures, never in the middle of a picture). */
static void app_look_apply(const char *why)
{
   g_lk.gen = look_generation();
   ui_host_look_changed();
   vid_ambient_mode(app_ambient_mode());
   if (g_game_console == FE_CONSOLE_NES)
      app_nes_options();
   fe_evt("look_apply why=%s mask=%u cap=%d gen=%u", why, look_mask(),
          look_quality_cap(), look_generation());
}

/* The game's memory: <root>/look/<console>/<xx>/<name>.look */
static void app_look_begin(void)
{
   char path[APP_PATH_CAP];
   const char *name = base_name(g_game.rom_path);
   const char *dot = strrchr(name, '.');
   size_t stem = dot && dot != name ? (size_t)(dot - name) : strlen(name);
   if (path_fmt(path, sizeof(path), "%s/look/%s/%02x/%.*s.look", g_app_root,
                sidecar_console_dir((fe_console_t)g_game_console),
                (unsigned)(sidecar_crc32(name, stem) >> 24), (int)stem,
                name) != 0)
      path[0] = '\0';
   look_begin(path, (int)plat_arm_mhz(), app_look_user_rows());
   memset(&g_lk, 0, sizeof(g_lk));
   look_safe_point(LOOK_AT_START);
   upscale_look_cap(look_quality_cap());
   if (look_generation() != g_lk.gen)
      app_look_apply("start");     /* the look this game needed last time */
   fe_evt("look_start mask=%u user_rows=%u memory=%d", look_mask(),
          app_look_user_rows(), path[0] ? file_size(path, NULL) == 0 : 0);
}

/* ui_host_hooks.h: the Image quality row while the governor eased it */
const char *ui_host_look_label(void)
{
   static char l[40];
   const int cap = look_quality_cap();
   if (!look_running() || !look_steps_on_row(LOOK_ROW_QUALITY))
      return NULL;
   (void)cap;
   snprintf(l, sizeof(l), tr("app.auto_eased"),
            look_tier_name()[0] ? look_tier_name() : "sharp");
   return l;
}

/* ui_host_hooks.h: Settings > About > Extra CPU core */
/* The rewind chip in the interface language (rewind_vita.h; its weak English
 * one is the unit test's). */
const char *rewind_chip_format(int oldest)
{
   return tr(oldest ? "ui.rewind_chip_oldest" : "ui.rewind_chip");
}

const char *ui_host_core4_status(void)
{
   /* The row is "Extra CPU core" + a short value ("in use" / "not available" /
    * "off"): core4_status() is the whole sentence (the players' About line),
    * whose long form ran over the row's own label.  The reason is in the help
    * line under the list. */
   static char v[24];
   const char *s = core4_status(), *c = strstr(s, ": "), *e;
   size_t n;
   if (c)
      s = c + 2;
   e = strstr(s, " (");
   n = e ? (size_t)(e - s) : strlen(s);
   if (n >= sizeof(v))
      n = sizeof(v) - 1;
   memcpy(v, s, n);
   v[n] = 0;
   return !strcmp(v, "in use") ? tr("settings.value.in_use")
        : !strcmp(v, "off") ? tr("settings.value.off")
        : !strcmp(v, "not available") ? tr("settings.value.not_available") : v;
}

/* ui_host_hooks.h: the Fourth core row changed; the probe and the thread
 * layout are decided once at start, so the new choice applies next start */
void app_core4_options(void)
{
   boot_guard_release();              /* the row was changed: theirs again */
   fe_evt("core4_option off=%d applies=next_start", g_pcfg.core4_off);
}

static void app_look_save(const char *why)
{
   const int a = look_save();
   if (a)
      fe_evt("look_memory %s why=%s", a == 1 ? "written" : "deleted", why);
}

/* the clock stopped (a menu, a pause, a load): the second starts again */
static void app_look_window_reset(void)
{
   g_lk.t0 = 0;
   look_reset_window();
}

/* Once per pass of play: a drawn frame's own work (emu_us); once a second
 * the governor hears how the second went. */
static void app_look_pass(uint32_t emu_us, int counts)
{
   const uint64_t now = plat_time_us();
   uint64_t dsum;
   uint32_t dn;
   if (!look_running())
      return;
   ho_draw_stats(&dsum, &dn);
   if (!counts)
   {
      g_lk.t0 = 0;              /* fast forward, a link: not the game's look */
      return;
   }
   if (!g_lk.t0)
   {
      g_lk.t0 = now;
      g_lk.vc0 = plat_vcount();
      g_lk.emu_sum = 0;
      g_lk.emu_n = 0;
      g_lk.draw0 = dsum;
      g_lk.drawn0 = dn;
      g_lk.late0 = g_pace_late;
      return;
   }
   g_lk.emu_sum += emu_us;
   g_lk.emu_n++;
   if (now - g_lk.t0 >= 1000000u)
   {
      const float ref = 16683.0f;
      const int refreshes = (int)(plat_vcount() - g_lk.vc0);
      const uint32_t drawn = dn - g_lk.drawn0;
      const int handoff = ho_active();
      const int half = steady_half();
      int missed;
      char line[320];
      if (handoff)
         missed = !half && refreshes > (int)drawn ? refreshes - (int)drawn : 0;
      else
         missed = (int)(g_pace_late - g_lk.late0);
      (void)look_second(g_lk.emu_n ? (float)g_lk.emu_sum / g_lk.emu_n / ref : 0.f,
                        drawn && handoff ? (float)(dsum - g_lk.draw0) / drawn / ref
                                         : 0.f,
                        (float)upscale_second_avg_us() / ref, refreshes, missed,
                        handoff, half);
      /* (a change applies at once: the governor itself waited for a safe
       * point, or forced it after 12 s) */
      if (look_generation() != g_lk.gen)
         app_look_apply("second");
      if (look_census_line(line, sizeof(line)))
         fe_evt("%s", line);
      g_lk.t0 = 0;
      app_look_pass(0, 1);      /* the next second starts now */
   }
}

/* ui_host_hooks.h: the chip shows the link layer's status line, when the
 * player has not switched the session overlay off. */
void osd_session_chip_refresh(void)
{
   const char *info = link_session_info();
   osd_chip_session(g_pcfg.osd_wireless && info && info[0] ? info : NULL);
}

/* ---- fast forward --------------------------------------------------------------- */

static void ff_stats_evt(void)
{
   unsigned frames = fe_host_frame_count() - g_ff.frames0;
   unsigned vcs = plat_vcount() - g_ff.vc0;
   fe_evt("ff_stats mode=%s frames=%u refreshes=%u drawn=%u us=%u "
          "gate_resyncs=%u heard=%u",
          g_ff.mode == PCFG_FF_3X ? "3x" : g_ff.mode == PCFG_FF_2X ? "2x" :
          g_ff.mode == PCFG_FF_SMOOTH ? "smooth" : "unlimited",
          frames, vcs, g_drawn_total - g_ff.drawn0,
          (unsigned)(plat_time_us() - g_ff.t0), g_ff.gate.resyncs,
          g_ff.heard);
}

static void ff_set(int on)
{
   char chip[32];
   /* The sound goes on through the change: neither side is silent. */
   int heard_through;

   if (g_ff.on)
      ff_stats_evt();
   heard_through = on ? (g_pcfg.ff_audio && !link_local_active() &&
                         (pcfg_ff_mode() == PCFG_FF_2X ||
                          pcfg_ff_mode() == PCFG_FF_3X))
                      : ff_heard();
   g_ff.on = on;
   g_ff.mode = pcfg_ff_mode();
   g_ff.mult = !on ? 0 : g_ff.mode == PCFG_FF_3X ? 3 :
               g_ff.mode == PCFG_FF_2X ? 2 : 0;
   g_ff.heard = 0;
   g_ff.acc[0] = g_ff.acc[1] = 0;
   g_ff.acc_n = 0;
   pk_ffnorm_reset(&g_ff.norm, g_ff.mult ? g_ff.mult : 2);
   g_ff.uncapped = on && !g_ff.mult;
   g_ff.frames0 = g_game_loaded ? fe_host_frame_count() : 0;
   g_ff.vc0 = plat_vcount();
   g_ff.drawn0 = g_drawn_total;
   g_ff.t0 = plat_time_us();
   /* Unlimited does not wait for the display: neither does the present. */
   vid_set_vsync(!g_ff.uncapped);
   if (on)
   {
      snprintf(chip, sizeof(chip), ">> %s", pcfg_ff_name());
      osd_chip_ff(chip);
      fe_evt("ff on mode=%s", pcfg_ff_name());
   }
   else
   {
      osd_chip_ff(NULL);
      fe_host_skip_override(-1);
      ff_gate_arm(&g_ff.gate, 0);
      fe_evt("ff off");
   }
   /* Silent fast forward pushes nothing (sink_audio): what was queued would
    * play out as a stale tail when it starts, and the sound made just before
    * it ends would play late when it ends.  Start clean on both sides.  With
    * its sound kept the stream simply goes on. */
   if (g_game_loaded && !heard_through)
      audio_flush();
   app_pace_reset();               /* fast forward is not a debt of frames */
}

/* ---- the chord guard -------------------------------------------------------
 * START and SELECT are the Game Boy's own buttons AND the first button of
 * every shortcut (SELECT+L saves, SELECT+R loads, START+SELECT opens the
 * menu...).  Passed straight through, as the PSP original does, every
 * shortcut also presses SELECT in the game -- Pokemon answers each quick
 * save with "An item in the BAG can be registered to SELECT", and the menu
 * chord opens the game's own START menu behind ours.
 *
 * So those two are held back for a moment (config.ini chord_guard = 1):
 *   - pressed and let go quickly, alone: the game gets a short press, late
 *     by the length of the tap;
 *   - held alone past CG_WAIT frames: the game gets it from then on;
 *   - a partner button of one of its chords comes down while it waits: the
 *     game never sees it, until it is released.
 * Only START and SELECT wait: nothing in a Game Boy game times them to the
 * frame, and L, R and the d-pad keep their zero latency.  A chord's other
 * buttons are taken from the game when the shortcut fires (chord_took). */
#define CG_WAIT 8                /* frames a guarded button waits alone  */
#define CG_TAP  5                /* length of the press a tap becomes    */

enum { CG_IDLE = 0, CG_PENDING, CG_PASS, CG_SPOILED, CG_TAPPING };
static struct
{
   unsigned char state, t;
} g_cg[2];
static const unsigned CG_BTN[2] = { CTL_START, CTL_SELECT };

/* The buttons that make a chord with `btn` under the current bindings. */
static unsigned chord_partners(unsigned btn)
{
   const ctl_map *m = &g_pcfg.controls;
   unsigned r = 0;
   int a;
   for (a = CTL_GAME_COUNT; a < CTL_ACTIONS; a++)
   {
      unsigned b = m->bind[a];
      if ((b & btn) && (b & ~btn))
         r |= b & ~btn;
   }
   if (m->menu_home == CTL_MENU_START_SELECT && (CTL_MENU_CHORD & btn))
      r |= CTL_MENU_CHORD & ~btn;
   return r;
}

static void chord_guard_reset(void)
{
   memset(g_cg, 0, sizeof(g_cg));
}

/* `pad` is what the game may see this frame (blocked buttons already out);
 * `raw` the whole pad.  Returns `pad` with START/SELECT as the game is to
 * see them. */
static unsigned chord_guard(unsigned pad, unsigned raw)
{
   int i;
   if (!g_pcfg.chord_guard)
      return pad;
   for (i = 0; i < 2; i++)
   {
      unsigned btn = CG_BTN[i];
      unsigned partners = chord_partners(btn);
      int down = (pad & btn) != 0;
      int deliver = 0;
      if (!partners)             /* in no chord: nothing to wait for */
      {
         g_cg[i].state = CG_IDLE;
         continue;
      }
      switch (g_cg[i].state)
      {
      case CG_TAPPING:
         if (down)               /* pressed again before the tap ended */
         {
            g_cg[i].state = CG_PENDING;
            g_cg[i].t = 0;
            break;
         }
         deliver = 1;
         if (++g_cg[i].t >= CG_TAP)
            g_cg[i].state = CG_IDLE;
         break;
      case CG_IDLE:
         if (!down)
            break;
         g_cg[i].state = CG_PENDING;
         g_cg[i].t = 0;
         /* fall through */
      case CG_PENDING:
         if (raw & partners)
            g_cg[i].state = CG_SPOILED;
         else if (!down)
         {
            g_cg[i].state = CG_TAPPING;
            g_cg[i].t = 0;
            deliver = 1;
         }
         else if (++g_cg[i].t >= CG_WAIT)
         {
            g_cg[i].state = CG_PASS;
            deliver = 1;
         }
         break;
      case CG_PASS:
         if (!down)
            g_cg[i].state = CG_IDLE;
         else
            deliver = 1;
         break;
      case CG_SPOILED:
         if (!(raw & btn))
            g_cg[i].state = CG_IDLE;
         break;
      }
      if (deliver)
         pad |= btn;
      else
         pad &= ~btn;
   }
   return pad;
}

/* A shortcut made of several buttons fired: every button of it that is held
 * stays away from the game until it is released. */
static unsigned chord_took(unsigned fired, unsigned pad)
{
   static const struct { unsigned fire; int action; } MAP[] = {
      { CTL_FIRE_SAVE, CTL_SC_SAVE },   { CTL_FIRE_LOAD, CTL_SC_LOAD },
      { CTL_FIRE_SHOT, CTL_SC_SHOT },   { CTL_FIRE_PAUSE, CTL_SC_PAUSE },
      { CTL_FIRE_REWIND, CTL_SC_REWIND } };
   const ctl_map *m = &g_pcfg.controls;
   unsigned took = 0, i;
   for (i = 0; i < sizeof(MAP) / sizeof(MAP[0]); i++)
   {
      unsigned b = m->bind[MAP[i].action];
      if ((fired & MAP[i].fire) && (b & (b - 1)))    /* two buttons or more */
         took |= b;
   }
   return took & pad;
}

/* Once per iteration, before the core runs: the shortcut, the session
 * interlock, and the draw gate's decision for the frame about to run. */
static void ff_frame(unsigned fired, int session, int local)
{
   int press = (fired & CTL_FIRE_FF_PRESS) != 0;
   int want;

   if (g_pcfg.ff_hold)
      want = (fired & CTL_FIRE_FF_HELD) != 0;
   else
   {
      if (press)
         g_ff.toggled = !g_ff.toggled;
      want = g_ff.toggled;
   }
   /* The right stick held to the right: while it is held, in either mode
    * (not in the local link, where a sideways stick switches machines). */
   if ((fired & FIRE_FF_STICK) && !local)
      want = 1;
   if ((session || local) && want)
   {
      /* Both consoles of a session run in step: there is no 3x of that.
       * Nor of the local link, where one press would drive two games. */
      if (press || !g_ff.locked_told)
         toast_now(session ? tr("toast.fast_forward_is_off_during_a")
                           : tr("toast.fast_forward_is_off_while_two"));
      g_ff.locked_told = 1;
      want = 0;
      g_ff.toggled = 0;
   }
   else if (!want)
      g_ff.locked_told = 0;
   if (want != g_ff.on || (want && g_ff.mode != pcfg_ff_mode()))
      ff_set(want);

   /* THE DRAW GATE (psp/ff_gate.h): decide, before the frame is emulated,
    * whether it will be drawn -- at most 30 a second for Unlimited, 60 for
    * Smooth.  A frame turned away is emulated in full but never rendered. */
   if (g_ff.uncapped)
   {
      unsigned period = g_ff.mode == PCFG_FF_SMOOTH
                      ? FF_GATE_PERIOD_SMOOTH_US : FF_GATE_PERIOD_UNLIMITED_US;
      if (period != g_ff.gate.period_us)
         ff_gate_arm(&g_ff.gate, period);
      fe_host_skip_override(!ff_gate_frame(&g_ff.gate, plat_time_us()));
   }
}

/* ---- the FPS chip and the telemetry window --------------------------------------- */

static void fps_chip_frame(void)
{
   uint64_t now;
   if (!g_pcfg.show_fps)
   {
      if (g_fps_t0 || g_fps_text[0])
      {
         g_fps_t0 = 0;
         g_fps_text[0] = '\0';
         osd_chip_fps(NULL);
      }
      return;
   }
   now = plat_time_us();
   if (!g_fps_t0)
   {
      g_fps_t0 = now ? now : 1;
      g_fps_emu = g_fps_drawn = 0;
   }
   else if (now - g_fps_t0 >= 1000000u)
   {
      /* Emulated frames a second (a healthy reading is the GBA's own 59.7,
       * or 60.0 locked to the panel) and, in brackets, new pictures drawn.
       * A window with no frames (the menu) re-arms without flashing 0.0. */
      if (g_fps_emu)
      {
         uint64_t el = now - g_fps_t0;
         unsigned fps10 = (unsigned)((uint64_t)g_fps_emu * 10000000ull / el);
         unsigned drawn = (unsigned)(((uint64_t)g_fps_drawn * 1000000ull +
                                      el / 2) / el);
         snprintf(g_fps_text, sizeof(g_fps_text), tr("app.fps"),
                  fps10 / 10, fps10 % 10, drawn);
         osd_chip_fps(g_fps_text);
      }
      g_fps_t0 = now;
      g_fps_emu = g_fps_drawn = 0;
   }
}

/* Every WINDOW iterations of the game loop, next to fe_host's own heartbeat:
 * what the first hardware runs need to answer -- does a frame fit its slot,
 * does the sound hold its cushion.  A window runs from the start of an
 * iteration to the start of the one WINDOW later, so the rate it reports is
 * the pacer's and not short by the last frame's wait. */
#define WINDOW 600

static struct { uint64_t t0; uint32_t work_sum, work_max; unsigned n, frames0;
                uint32_t swap_sum, swap_max; } g_win;

/* At the top of an iteration (g_app_frame_t0 is set). */
static void window_begin(void)
{
   audio_stats a;
   uint64_t now = g_app_frame_t0;
   unsigned frames = fe_host_frame_count();

   if (!g_win.t0)
   {
      g_win.t0 = now ? now : 1;
      g_win.frames0 = frames;
      g_win.n = 0;
      return;
   }
   if (g_win.n < WINDOW)
      return;
   audio_get_stats(&a);
   /* fps in thousandths, integers only: newlib's %f keeps a heap cache for
    * the life of the process (fe_host.c's av_info line explains). */
   fe_evt("vita_win loops=%u frames=%u fps_x1000=%u work_us=%u/%u late=%u "
          "forgiven=%u caught=%u caught_us=%u swap_us=%u/%u q=%u/%u/%u",
          g_win.n,
          frames - g_win.frames0,
          (unsigned)((uint64_t)(frames - g_win.frames0) * 1000000000ull /
                     (now - g_win.t0 ? now - g_win.t0 : 1)),
          g_win.work_sum / g_win.n, g_win.work_max, g_pace_late,
          g_pace_forgiven, g_caught, g_caught ? g_caught_us / g_caught : 0,
          g_win.swap_sum / g_win.n, g_win.swap_max, g_q_taken, g_q_glass,
          g_q_waits);
   {
      /* CENSUS (one line a window): each default-on 1.4 feature says it is
       * there and what it did, so a run proves it acted (gate: census).
       * steady = Steady pacing on / windows spent drawing every second
       * frame; wide = the NES wide picture shown; jit = blocks the GBA
       * recompiler translated this window (gpsp_jit_counters). */
      extern uint32_t gpsp_jit_counters(uint32_t *out, uint32_t n);
      extern uint32_t gpsp_smc_partial_active(void);
      extern uint32_t smc_partial_emergencies;
      static unsigned emerg_told;
      static uint32_t jl[16];
      uint32_t jc[16], d[16];
      int k;
      memset(jc, 0, sizeof(jc));
      gpsp_jit_counters(jc, 16);
      for (k = 0; k < 16; k++)
      {
         d[k] = jc[k] - jl[k];
         jl[k] = jc[k];
      }
      fe_evt("census steady=%d half_passes=%u wide=%d jit_blocks=%u console=%d",
             g_pcfg.steady_pacing, g_steady_half_passes,
             g_game_console == FE_CONSOLE_NES ? nescore_wide_shown() : -1,
             (unsigned)(d[0] + d[1]), g_game_console);
      /* the recompiler this window (cpu_threaded.c gpsp_jit_counters): RAM
       * flushes that discard code, code-write traps, tag-only flushes,
       * blocks translated, VM syncs, revived, reclaims, dispatch-cache hits;
       * also the census of smc_partial and dispatch_cache */
      if (g_game_console == FE_CONSOLE_GBA)
         fe_evt("vita_jit smc_partial=%u ram_flush=%u smc_traps=%u tag_flush=%u "
                "blocks=%u vm_syncs=%u revived=%u reclaims=%u dcache_hits=%u "
                "emergencies=%u", gpsp_smc_partial_active(), d[4], d[6], d[7],
                d[0] + d[1], d[2], d[8], d[13], d[14], smc_partial_emergencies);
      if (g_game_console == FE_CONSOLE_GBA)
      {
         /* the window's worst frame: demand vs speculative blocks, VM syncs
          * and their time, translation time, ROM pages (cpu_threaded.c) */
         extern uint32_t gpsp_jit_worst_line(char *buf, uint32_t cap);
         char wl[320];
         if (gpsp_jit_worst_line(wl, sizeof(wl)))
            fe_evt("%s", wl);
      }
      if (smc_partial_emergencies && !emerg_told)
      {
         emerg_told = 1;
         fe_evt("JIT EMERGENCY smc_partial_emergencies=%u: a full flush stood in "
                "for a partial one (must stay 0; docs/TECHNICAL.md)",
                smc_partial_emergencies);
      }
   }
   g_caught = g_caught_us = 0;
   g_q_taken = g_q_glass = g_q_waits = 0;
   g_win.swap_sum = g_win.swap_max = 0;
   {
      /* The picture drawn on another core this window (render_thread.h):
       * frames, the thread's time, the emulator's copy at line 160, its
       * wait at the end of the frame; with render_thread = 2 the frames
       * and pixels that differed from the core's own picture. */
      {
         rt_stats_t rs;
         rt_stats(&rs);
         if (rs.frames)
            fe_evt("vita_render frames=%u render_us=%u/%u copy_us=%u "
                   "pages=%u wait_us=%u/%u checked=%u bad_frames=%u "
                   "bad_px=%u log=%u/%u", rs.frames, rs.render_avg_us,
                   rs.render_max_us, rs.copy_avg_us, rs.vram_pages,
                   rs.wait_avg_us, rs.wait_max_us, rs.checked,
                   rs.bad_frames, rs.bad_px, rs.log_entries, rs.log_overflows);
      }
      /* The GPU's time over a frame as last measured (gpu_time = 1). */
      {
         unsigned gn, gavg, gmax;
         vid_gpu_time_stats(&gn, &gavg, &gmax);
         if (gn)
            fe_evt("vita_gpu samples=%u gpu_us=%u/%u", gn, gavg, gmax);
      }
      /* The slowest of each part of drawing the picture this window
       * (video_vita.h vid_draw_parts): what makes a frame's `blt` long. */
      {
         unsigned dp[VID_DP_N];
         vid_draw_parts(dp);
         fe_evt("vita_draw look=%u remake=%u lock=%u collect=%u submit=%u "
                "stage=%u upload=%u draw=%u", dp[VID_DP_LOOK],
                dp[VID_DP_REMAKE], dp[VID_DP_LOCK], dp[VID_DP_COLLECT],
                dp[VID_DP_SUBMIT], dp[VID_DP_STAGE], dp[VID_DP_UPLOAD],
                dp[VID_DP_DRAW]);
      }
      /* The CPU upscalers' work in this window (nothing when none is
       * chosen): pictures finished and how long each took beside the game,
       * pictures dropped because the one before was not finished, the share
       * of stripes that had changed, the factor it settled on. */
      upscale_stats_t up;
      vid_upscale_stats(&up);
      if (up.jobs || up.dropped)
      {
         int ids[3], k, n = upscale_thread_ids(ids, 3);
         static const char *const tag[3] = { "up0", "up1", "up2" };
         for (k = 0; k < n; k++)
            plat_thread_watch(tag[k], ids[k]);
         fe_evt("vita_upscale filter=%s jobs=%u us=%u/%u dropped=%u "
                "scaled_pct=%u slid_pct=%u prep_us=%u helped_pct=%u "
                "factor=%u threads=%u async=%u prep=%u/%u/%u/%u/%u/%u "
                "job=%u/%u late=%u/%u/%u late_f=%u/%u/%u stepped=%u",
                vid_filter_name(vid_filter()), up.jobs, up.avg_us, up.max_us,
                up.dropped, up.scaled_pct, up.slid_pct, up.prep_us,
                up.helped_pct, up.factor, up.threads, up.async,
                up.prep_part[0], up.prep_part[1], up.prep_part[2],
                up.prep_part[3], up.prep_part[4], up.prep_part[5],
                up.job_part[0], up.job_part[1], up.late,
                up.late_slid, up.late_pct, up.late_f[0], up.late_f[1],
                up.late_f[2], up.stepped);
      }
      /* The wide picture: frames its profile took a snapshot of the game's
       * map, how many of them the picture on screen did not bear out (their
       * margins stayed black), and how well the snapshot matched. */
      if (wide_margin_px())
      {
         wide_stats_t ws;
         wide_stats(&ws);
         unsigned spx = 0, sbad = 0;
         wide_selftest_get(&spx, &sbad);
         unsigned sruns = 0, sframes = 0, sclone = 0, sticks = 0, sus = 0;
         fe_gbadual_scout_stats(&sruns, &sframes, &sclone, &sticks, &sus);
         unsigned sser = 0, sunser = 0, srate = 0;
         fe_gbadual_scout_stats2(&sser, &sunser, &srate);
         fe_evt("vita_wide profile=%d margin=%d w=%u latched=%u refused=%u "
                "held=%u checked=%u mismatched=%u worst=%u selftest=%u/%u "
                "auto=%u/%u cuts=%u oracle=%u/%u scout=%u/%u/%u learned=%u "
                "clone_us=%u scout_ticks=%u scout_us=%u ser_us=%u unser_us=%u "
                "rate_x16=%u",
                wide_profile_id(), wide_margin_px(), g_show.w, ws.latched,
                ws.refused, ws.held, ws.checked, ws.mismatched, ws.worst,
                sbad, spx, ws.auto_known, ws.auto_known + ws.auto_unknown,
                ws.cuts, ws.auto_wrong, ws.auto_right + ws.auto_wrong,
                ws.scouts, sruns, sframes, ws.scout_learned, sclone, sticks, sus,
                sser, sunser, srate);
         /* core_phase = 3: where the margins' time goes, per frame */
         if (g_sw.core_phase >= 3 && g_win.n)
            fe_evt("vita_wide_prof hook_us=%u strip_us=%u rest_us=%u",
                   wide_prof_hook_us / g_win.n, wide_prof_strip_us / g_win.n,
                   wide_prof_rest_us / g_win.n);
         wide_prof_hook_us = wide_prof_strip_us = wide_prof_rest_us = 0;
      }
      /* vita.ini up_bench = N: N times, a window apart, every filter is
       * timed on the frame on screen (a tenth of a second each time). */
      if (g_sw.up_bench > 0 && g_last.pix && !link_session_up() &&
          fe_host_frame_count() > 900)
      {
         char line[320];
         g_sw.up_bench--;
         upscale_bench(g_last.pix, g_last.w, g_last.h, g_last.pitch, line,
                       sizeof(line));
         fe_evt("upscale_bench %ux%u us: %s", g_last.w, g_last.h, line);
         app_pace_reset();
      }
   }
   fe_evt("vita_audio level=%u avg=%u target=%u follow_ppm=%d under=%u "
          "starved=%u dropped=%u trims=%u port_err=%u",
          a.level, a.level_avg, a.target, a.follow_ppm, a.underruns,
          a.starved, a.dropped, a.trims, a.port_errors);
   {
      /* Where the threads ran this window: core/affinity/us run/preempted
       * by threads/by interrupts/moved between cores (plat.h). */
      char line[480];
      plat_thread_report(line, sizeof(line));
      if (line[0])
         fe_evt("vita_threads %s", line);
   }
   g_win.t0 = now ? now : 1;
   g_win.work_sum = g_win.work_max = 0;
   g_win.n = 0;
   g_win.frames0 = frames;
}

/* At its end: what the iteration's work cost, the wait not included. */
static void window_note(uint32_t work_us)
{
   /* The fourth core's watchdog: one beat of the emulator's own clock and a
    * look at the threads on that core, once per frame (a paused game or an
    * open menu never reaches here, so it never trips on them).  A trip has
    * already moved the threads back to the user cores. */
   (void)core4_poll(plat_time_us());
   g_win.work_sum += work_us;
   if (work_us > g_win.work_max)
      g_win.work_max = work_us;
   g_win.n++;
}

/* ---- boot --------------------------------------------------------------------- */

/* The GBA core takes its ROM cache in 1 MiB blocks up to this cap; the
 * default is 32, i.e. 32 MiB for every game.  A Vita holds any cartridge
 * whole, so the cap is simply the cartridge: an 8 MiB game then leaves the
 * other 24 MiB to the heap (a cable session's second cartridge, artwork).
 * A core global, like the PSP frontend's use of it. */
extern uint32_t gamepak_buffer_cap;
/* The GBA cartridge clock's time source (gba_memory.c): the console's own
 * clock instead of the C library's idea of it, as the PSP frontend sets. */
extern time_t (*gpsp_wallclock)(void);
/* The GBA core's ROM-read observer (gba_memory.c): the loading screen. */
extern void (*gpsp_rom_load_progress)(unsigned loaded, unsigned total);

/* Who the game is, for the link menus and the cheat files: the GBA header
 * code (0xAC), the GB cartridge title (0x134), its name under roms/ (the
 * key of linkmode.txt) and a name for screens. */
static void game_identity(void)
{
   const char *base = base_name(g_game.rom_path), *t;
   size_t n = strlen(g_app_rom_dir);
   /* the bytes the core runs: the unpacked file of a zipped game */
   FILE *f = fopen(g_game.zipped ? g_game.boot_path : g_game.rom_path, "rb");
   char *dot;

   g_game.code[0] = g_game.gb_title[0] = '\0';
   if (f)
   {
      if (g_game.console == FE_CONSOLE_GBA)
      {
         if (fseek(f, 0xAC, SEEK_SET) == 0 && fread(g_game.code, 1, 4, f) == 4)
            g_game.code[4] = '\0';
         else
            g_game.code[0] = '\0';
      }
      else if (g_game.console == FE_CONSOLE_NES || g_game.console == FE_CONSOLE_WSWAN)
         g_game.gb_title[0] = '\0';          /* no title field: the name is */
      else if (fseek(f, 0x134, SEEK_SET) == 0 &&
               fread(g_game.gb_title, 1, 16, f) == 16)
         g_game.gb_title[16] = '\0';
      else
         g_game.gb_title[0] = '\0';
      fclose(f);
   }
   /* A game of roms/ is keyed by its name under it; any other (an extra
    * folder, a full path in autoboot.txt) by its file's name -- the browser
    * keys its Link mode edit the same way (ui_psp.c rom_link_key). */
   if (n && !strncmp(g_game.rom_path, g_app_rom_dir, n) &&
       g_game.rom_path[n] == '/')
      snprintf(g_game.key, sizeof(g_game.key), "%s", g_game.rom_path + n + 1);
   else
      snprintf(g_game.key, sizeof(g_game.key), "%s", base);
   t = g_game.code[0] ? link_game_title(g_game.code) : NULL;
   snprintf(g_game.name, sizeof(g_game.name), "%s", t ? t : base);
   dot = t ? NULL : strrchr(g_game.name, '.');
   if (dot && dot != g_game.name)
      *dot = '\0';
}

/* Everything a fresh game starts from, whatever the last one left. */
static void game_state_reset(void)
{
   g_quit = QUIT_NONE;
   g_quit_why[0] = '\0';
   memset(&g_ff, 0, sizeof(g_ff));
   g_blit_suppress = 0;
   g_app_drew = 0;
   g_app_keys = 0;
   g_prev_pad = pad_now();   /* what is held now is not a new press */
   g_pad_block = g_prev_pad;
   g_chord_frames = 0;
   chord_guard_reset();
   g_menu_was_open = 0;
   g_view_error = NULL;
   g_view_err_part = ERR_NONE;
   memset(&g_tap, 0, sizeof(g_tap));
   g_tap.wait = 1;
   g_rs_side = 0;
   g_rs_left = g_rs_right = 0;
   g_cheat_btn = 0;
   g_wake_menu = 0;
   g_shot_pending = 0;
   g_faults_seen = 0;
   g_snap_have = 0;
   g_fps_t0 = 0;
   g_fps_emu = g_fps_drawn = 0;
   memset(&g_win, 0, sizeof(g_win));
   app_frame_forget();
   vid_set_vsync(1);
}

/* Boot `rom_path` as `console`.  0 = the game is running. */
/* ---- a save made somewhere else (SAVE IMPORT) --------------------------------
 *
 * A game that has no battery save of its own here yet takes one it finds in
 * a place players' saves usually are (save_sync.h, save_sync_import_find),
 * copied (never moved) under this app's own name for it, before the core
 * loads it.  A file taken from import/ is renamed *.imported, so deleting the
 * save later does not bring the old one back.
 *
 * A game that has a save keeps it: Settings > This game > Import save puts
 * another in its place (a verified backup first).
 *
 * The cores take any layout (fe_host.c sram_load / gb_sram_load): a file of
 * the wrong size keeps what it can and is rewritten in the standard layout
 * at the first save. */
#define SAVE_IMPORT_MAX (256L * 1024L)
static char g_import_note[160];
static int  g_save_swapped;    /* save_sync_import_apply at this boot */

static int save_copy(const char *from, const char *to, long size)
{
   char tmp[APP_PATH_CAP + 8];
   unsigned char *buf;
   size_t got;
   FILE *f;
   int ok;

   if (size <= 0 || size > SAVE_IMPORT_MAX ||
       path_fmt(tmp, sizeof(tmp), "%s.import", to) != 0)
      return -1;
   buf = (unsigned char *)malloc((size_t)size);
   if (!buf)
      return -1;
   f = fopen(from, "rb");
   got = f ? fread(buf, 1, (size_t)size, f) : 0;
   if (f)
      fclose(f);
   ok = got == (size_t)size;
   if (ok)
   {
      f = fopen(tmp, "wb");
      ok = f && fwrite(buf, 1, (size_t)size, f) == (size_t)size;
      if (f && fclose(f) != 0)
         ok = 0;
      if (ok && rename(tmp, to) != 0)
         ok = 0;
      if (!ok)
         remove(tmp);
   }
   free(buf);
   return ok ? 0 : -1;
}

static void save_import(const char *rom_path, const char *save_path, int kind)
{
   char cand[APP_PATH_CAP], probe[APP_PATH_CAP + 8];
   const char *from;
   long size = 0;
   int i, where = 0;

   g_import_note[0] = 0;
   errno = 0;
   i = file_size(save_path, NULL);
   /* only ENOENT means there is no save: rename() on the Vita deletes what
    * it lands on */
   if (i != 0 && errno != ENOENT)
      return;
   if (i == 0)
   {
      /* it has one: a file waiting in import/ is only announced */
      if (save_sync_import_waiting(save_path, rom_path, kind))
         snprintf(g_import_note, sizeof(g_import_note), "%s",
                  tr("app.import_waiting"));
      return;
   }
   for (i = 0; i < 3; i++)
   {
      static const char *const side[3] = { ".bak", ".tmp", ".old" };
      if (path_fmt(probe, sizeof(probe), "%s%s", save_path, side[i]) == 0)
      {
         errno = 0;
         if (file_size(probe, NULL) == 0 || errno != ENOENT)
            return;
      }
   }
   if (save_sync_import_find(save_path, rom_path, kind, cand, sizeof(cand),
                             &where) != 1 || file_size(cand, &size) != 0)
      return;
   from = where == SS_FROM_IMPORT ? "import" :
          where == SS_FROM_GAMEDIR ? tr("app.this_folder") :
          where == SS_FROM_EMU4VITA ? "Emu4Vita++" : "RetroArch";
   if (save_copy(cand, save_path, size) != 0)
   {
      fe_evt("save_import failed from=\"%s\" to=\"%s\" size=%ld", cand,
             save_path, size);
      snprintf(g_import_note, sizeof(g_import_note),
               tr("app.a_save_was_found_but_could"));
      return;
   }
   fe_evt("save_import from=\"%s\" to=\"%s\" size=%ld where=%s", cand,
          save_path, size, from);
   if (where == SS_FROM_IMPORT && save_sync_import_retire(cand) != 0)
      fe_evt("save_import keep_source rename_failed path=\"%s\"", cand);
   snprintf(g_import_note, sizeof(g_import_note), tr("app.save_imported_from"),
            from);
   /* A save from RetroArch (its folder, or Game.srm beside the game) stays
    * in step with RetroArch's file from now on (save_sync.h). */
   if ((where == SS_FROM_RETROARCH || where == SS_FROM_GAMEDIR) &&
       has_ext(cand, ".srm"))
   {
      save_sync_link(save_path, cand);
      if (save_sync_enabled())
         snprintf(g_import_note, sizeof(g_import_note), "%s",
                  tr("app.save_from_retroarch_kept_in_sync"));
   }
   else
      save_sync_imported(save_path);
}

/* ---- display and screenshot settings kept in vita.ini (Settings rows) -----
 * Players asked for these; 1.2 puts them in Settings (ui_host_hooks.h):
 * Grid strength, Screen overlay and Screenshot folder.  Written through the
 * vita.ini document that is read at boot. */
static int vita_ini_put(const char *key, const char *value)
{
   char ini[APP_PATH_CAP];
   if (path_fmt(ini, sizeof(ini), "%s/vita.ini", g_app_root) != 0)
      return -1;
   if (g_vita_ini)
      return fe_ini_doc_set(g_vita_ini, key, value) == 0 &&
             fe_ini_doc_save(g_vita_ini, ini) == 0 ? 0 : -1;
   return fe_ini_set(ini, key, value) == 0 ? 0 : -1;
}

/* The bezel for a game (playerkit/src/pk_bezel.h): its own choice or
 * overlays/<stem>.png, else the console's choice or overlays/<console>.png
 * (none when Screen overlay is off).  (g_overlay_name: above, with the
 * look governor's use of it.) */
static char g_overlay_rom[APP_PATH_CAP];
static fe_console_t g_overlay_console;

static const char *overlay_tag(int console)
{
   static const char *const tag[FE_CONSOLE_COUNT] =
      { "gba", "gb", "gbc", "snes", "nes", "ws", "md", "sms", "gg", "sg", "scd" };
   return tag[console >= 0 && console < FE_CONSOLE_COUNT ? console : 0];
}

/* The game's name as the files use it ("" in the game list). */
static void overlay_stem(char *stem, size_t cap)
{
   char *dot;
   snprintf(stem, cap, "%s", g_overlay_rom[0] ? base_name(g_overlay_rom) : "");
   dot = strrchr(stem, '.');
   if (dot && dot != stem)
      *dot = '\0';
}

/* The console the choice speaks of: the game's, or the list's tab. */
static int overlay_console(void)
{
   return g_overlay_rom[0] ? (int)g_overlay_console : g_pcfg.console;
}

/* What the menu's bezel rows show.  They are drawn for every picture of the
 * menu, and all of this is on the card: it is read when the rows come up and
 * after a change, not every time. */
static struct
{
   uint64_t at;                /* the last time a row asked; 0: read it */
   int console, own, files, fit;
   char choice[PKB_NAME], name[PKB_NAME], path[APP_PATH_CAP];
} g_bezel_rows;

/* The choice.ini key the menu's row reads and writes (pkb_key). */
static void overlay_key(char *key, size_t cap)
{
   char stem[PKB_KEY];
   overlay_stem(stem, sizeof(stem));
   pkb_key(g_app_root, stem, overlay_tag(overlay_console()), g_pgame.override,
           key, cap);
}

static void overlay_apply(const char *rom_path, fe_console_t console)
{
   char op[APP_PATH_CAP], stem[PKB_KEY];

   g_bezel_rows.at = 0;
   if (rom_path != g_overlay_rom)
      snprintf(g_overlay_rom, sizeof(g_overlay_rom), "%s", rom_path ? rom_path : "");
   g_overlay_console = console;
   g_overlay_name[0] = op[0] = '\0';
   overlay_stem(stem, sizeof(stem));
   vid_set_overlay_fit(pkb_fit(g_app_root));
   if (g_sw.overlays && g_overlay_rom[0])
      pkb_resolve(g_app_root, stem, overlay_tag(console), op, sizeof(op),
                  g_overlay_name, sizeof(g_overlay_name));
   if (vid_set_overlay(op) != 0)
   {
      fe_evt("overlay failed path=%s", op);
      g_overlay_name[0] = '\0';
   }
   /* The glow beside the picture is for a picture with nothing else beside
    * it: a bezel or shell the player put there is not covered by it. */
   vid_ambient_mode(app_ambient_mode());
}

int ui_host_sync_ra_on(void) { return g_sync_ra; }

/* The menu action "Export save for other emulators" (docs/SAVES.md): the
 * running game's save as a plain file, `dest` = SS_DEST_RETROARCH (where
 * RetroArch looks) or SS_DEST_ROM_SAV (Game.sav beside the game).  0 = done or
 * already there; `note` is the sentence to show, `where` the file's path.  Not
 * tied to the Sync RetroArch saves setting. */
int ui_host_export_save(int dest, char *where, size_t wcap, char *note, size_t cap)
{
   int kind = g_game.console == FE_CONSOLE_GBA ? SS_KIND_GBA :
              g_game.console == FE_CONSOLE_GBC ? SS_KIND_GBC :
              g_game.console == FE_CONSOLE_GB ? SS_KIND_GB :
              g_game.console == FE_CONSOLE_NES ? SS_KIND_NES : SS_KIND_WSWAN;
   fe_host_sram_flush(1);      /* the bytes the game has now, on the card */
   return save_sync_export_now(g_game.save_path, g_game.rom_path, kind, dest,
                               where, wcap, note, cap);
}

/* Settings > This game > Import save: the running game's save is replaced at
 * its next start (save_sync.h).  `note` = the sentence to show. */
int ui_host_import_save(char *note, size_t cap)
{
   int kind = g_game.console == FE_CONSOLE_GBA ? SS_KIND_GBA :
              g_game.console == FE_CONSOLE_GBC ? SS_KIND_GBC :
              g_game.console == FE_CONSOLE_GB ? SS_KIND_GB :
              g_game.console == FE_CONSOLE_NES ? SS_KIND_NES : SS_KIND_WSWAN;
   fe_host_sram_flush(1);
   return save_sync_import_stage(g_game.save_path, g_game.rom_path, kind, note, cap);
}

/* Settings > This game > Game Boy type: the running game's line in
 * gb_override.txt (gbkind.h), the file the list scan and the direct launch
 * already read; used from the next start. */
int ui_host_gb_kind_get(void)
{
   char ovr[APP_PATH_CAP];
   if (path_fmt(ovr, sizeof(ovr), "%s/gb_override.txt", g_app_root) != 0)
      return 0;
   (void)gbk_overrides_load(ovr);
   return gbk_override_for(g_game.rom_path);
}

int ui_host_gb_kind_set(int kind)
{
   char ovr[APP_PATH_CAP];
   if (path_fmt(ovr, sizeof(ovr), "%s/gb_override.txt", g_app_root) != 0)
      return -1;
   kind = kind == GBK_GB ? GBK_GB : kind == GBK_GBC ? GBK_GBC : GBK_NONE;
   if (gbk_override_store(ovr, g_game.rom_path, kind) != 0)
      return -1;
   (void)gbk_overrides_load(ovr);
   return 0;
}

void ui_host_sync_ra_set(int on)
{
   g_sync_ra = on ? 1 : 0;
   save_sync_set_enabled(g_sync_ra);
   fe_evt("sync_ra_saves on=%d saved=%d", g_sync_ra,
          vita_ini_put("sync_ra_saves", g_sync_ra ? "1" : "0") == 0);
}

/* Settings > CPU speed (cpuclock.h): 500 MHz (default) or 444 MHz. */
int ui_host_cpu_fast(void) { return cpuclk_fast(); }

void ui_host_cpu_set(int fast)
{
   g_sw.cpu_fast = fast ? 1 : 0;
   cpuclk_set(g_sw.cpu_fast);
   fe_evt("cpu_mhz setting=%d saved=%d", g_sw.cpu_fast ? 500 : 444,
          vita_ini_put("cpu_mhz", g_sw.cpu_fast ? "500" : "444") == 0);
}

const char *ui_host_cpu_note(void) { return cpuclk_note(); }
/* ---- A and B buttons (Settings > Controls) --------------------------------
 * One switch for the whole app: with Circle as A the pad hands Cross and
 * Circle over exchanged (plat.h), so the menus, the game's buttons and every
 * shortcut follow, and the hints draw the circle where the cross was.  The
 * choice is config.ini ab_buttons; with none, the Vita's own Enter button. */
static int ab_circle(void)
{
   if (g_pcfg.ab_buttons >= 0)
      return g_pcfg.ab_buttons;
   /* Not chosen here.  A player who already moved A or B in Button mapping
    * has their own layout: the Vita's setting must not turn it around. */
   if (g_pcfg.controls.bind[CTL_GAME_A] != ctl_default(CTL_GAME_A) ||
       g_pcfg.controls.bind[CTL_GAME_B] != ctl_default(CTL_GAME_B))
      return 0;
   return pspcompat_enter_is_circle();
}

static void ab_apply(void)
{
   int circle = ab_circle();
   plat_pad_face_swap(circle);
   pspcompat_face_swap(circle);
   vid_set_face_glyphs(circle);
   fe_evt("ab_buttons circle_is_a=%d chosen=%d", circle, g_pcfg.ab_buttons >= 0);
}

int ui_host_ab_circle(void) { return ab_circle(); }
void ui_host_buttons_changed(void) { ab_apply(); }

/* Settings > Controls > Button test: the hardware as it is now (ui_host_hooks.h). */
void ui_host_btn_read(ui_btn_state *s)
{
   plat_pad pp;
   plat_touch_pt pt[6];
   int x[4], y[4], i, n;
   memset(s, 0, sizeof(*s));
   memset(&pp, 0, sizeof(pp));
   pp.lx = pp.ly = pp.rx = pp.ry = 128;
   plat_pad_read(&pp);
   s->buttons = pp.buttons & 0xFFFFu;
   s->lx = pp.lx;
   s->ly = pp.ly;
   s->rx = pp.rx;
   s->ry = pp.ry;
   s->front_n = plat_touch_points(pt, 6);
   if (s->front_n > 0)
   {
      s->front_x = pt[0].x;
      s->front_y = pt[0].y;
   }
   n = plat_rear_points(pt, 4);
   for (i = 0; i < n; i++)
   {
      x[i] = pt[i].x;
      y[i] = pt[i].y;
   }
   s->rear_n = n;
   s->rear = ctl_rear_zones(x, y, n);
   s->front_use = zapper_active() ? tr("app.aims_and_fires_zapper")
                : g_sw.touch_menu && g_pcfg.touch && g_pcfg.tap_menu ? tr("app.a_tap_opens_the_menu")
                : tr("app.nothing");
}

int ui_host_overlay_on(void) { return g_sw.overlays; }

static char g_bezels[PKB_LIST_MAX][PKB_NAME];

/* path, name: the bezel in use now ("" none); in the game list, the console's */
static void bezel_rows(void)
{
   char key[PKB_KEY], stem[PKB_KEY];
   const uint64_t now = plat_time_us();
   const int con = overlay_console();
   const int same = g_bezel_rows.at && now - g_bezel_rows.at < 1000000u &&
                    g_bezel_rows.console == con &&
                    g_bezel_rows.own == g_pgame.override;
   g_bezel_rows.at = now ? now : 1;
   if (same)
      return;
   g_bezel_rows.console = con;
   g_bezel_rows.own = g_pgame.override;
   overlay_key(key, sizeof(key));
   if (!pkb_get(g_app_root, key, g_bezel_rows.choice, sizeof(g_bezel_rows.choice)))
      g_bezel_rows.choice[0] = '\0';
   overlay_stem(stem, sizeof(stem));
   g_bezel_rows.path[0] = g_bezel_rows.name[0] = '\0';
   if (g_sw.overlays)
      pkb_resolve(g_app_root, stem, overlay_tag(con), g_bezel_rows.path,
                  sizeof(g_bezel_rows.path), g_bezel_rows.name,
                  sizeof(g_bezel_rows.name));
   g_bezel_rows.files = pkb_list(g_app_root, g_bezels);
   g_bezel_rows.fit = pkb_fit(g_app_root);
}

const char *ui_host_overlay_choice(void)
{
   bezel_rows();
   return g_bezel_rows.choice;
}

const char *ui_host_overlay_name(void)
{
   /* in the game list: what the console's own would be */
   if (!g_overlay_rom[0])
   {
      bezel_rows();
      return g_bezel_rows.name;
   }
   return g_overlay_name;
}

int ui_host_overlay_has_files(void)
{
   bezel_rows();
   return g_bezel_rows.files > 0;
}

/* Left / Right on the row: Auto, each PNG of overlays/, Off.  The picture
 * behind the menu changes when the file has been read (off the draw thread). */
void ui_host_overlay_step(int dir)
{
   char key[PKB_KEY];
   int n, at;                      /* 0 Auto, 1..n a file, n + 1 Off */
   bezel_rows();
   n = g_bezel_rows.files;
   overlay_key(key, sizeof(key));
   at = g_sw.overlays ? pkb_index(g_bezel_rows.choice, g_bezels, n) : n + 1;
   at = (at + (dir < 0 ? n + 1 : 1)) % (n + 2);
   pkb_set_index(g_app_root, key, at, g_bezels, n);
   if (at != n + 1 && !g_sw.overlays)
   {
      g_sw.overlays = 1;
      vita_ini_put("overlays", "1");
   }
   g_bezel_rows.at = 0;
   bezel_rows();
   if (g_overlay_rom[0])
   {
      snprintf(g_overlay_name, sizeof(g_overlay_name), "%s", g_bezel_rows.name);
      vid_ambient_mode(app_ambient_mode());
   }
   vid_set_overlay_async(g_bezel_rows.path);
   fe_evt("overlays on=%d choice=%s=%s name=\"%s\"", at != n + 1, key,
          at == 0 ? "auto" : at == n + 1 ? "off" : g_bezels[at - 1],
          g_bezel_rows.name);
}

void ui_host_overlay_preview(int x, int y, int w, int h)
{
   if (!g_overlay_rom[0])
   {
      bezel_rows();
      vid_set_overlay_async(g_bezel_rows.path);
   }
   vid_overlay_preview(x, y, w, h);
}

int ui_host_bezel_fit(void)
{
   bezel_rows();
   return g_bezel_rows.fit;
}

void ui_host_bezel_fit_set(int on)
{
   pkb_set(g_app_root, "fit", on ? NULL : "0");
   g_bezel_rows.at = 0;
   vid_set_overlay_fit(on);
   fe_evt("bezel_fit on=%d", on ? 1 : 0);
}

const char *ui_host_shot_dir(void) { return g_sw.shot_dir; }
const char *ui_host_pictures_dir(void) { return g_pictures_dir; }

int ui_host_shot_dir_set(const char *dir)
{
   char d[sizeof(g_sw.shot_dir)];
   size_t n;
   struct stat st;
   snprintf(d, sizeof(d), "%s", dir ? dir : "");
   n = strlen(d);
   while (n && (d[n - 1] == '/' || d[n - 1] == ' '))
      d[--n] = '\0';
   if (n)
   {
      if (!strchr(d, ':') && d[0] != '/')
         return -1;                     /* needs its device: ux0:... */
      if (stat(d, &st) != 0)
         mkdir(d, 0777);
      if (stat(d, &st) != 0 || !S_ISDIR(st.st_mode))
         return -1;
   }
   snprintf(g_sw.shot_dir, sizeof(g_sw.shot_dir), "%s", d);
   fe_evt("screenshot_dir set path=\"%s\" saved=%d", d,
          vita_ini_put("screenshots", d) == 0);
   return 0;
}

/* ---- a zipped game (zip_rom.h) ---------------------------------------------
 *
 * The list asks what console a .zip's cartridge is for (cached by name and
 * size: the scan asks once per folder pass).  Starting one unpacks it into
 * unzipped/ -- one game at a time: the last one unpacked is removed first --
 * unless the copy there already came from this very file (unzipped/<name>
 * .key: the zip's size, time and the entry's CRC).  Patches are not applied
 * to zipped games. */
#define ZIP_CACHE_N 2048
static struct { uint32_t key; unsigned size; signed char console; }
   g_zipc[ZIP_CACHE_N];

int ui_host_zip_console(const char *path, unsigned size)
{
   zip_rom_entry e;
   uint32_t key = fe_crc32(0, path, strlen(path)) | 1u;
   unsigned slot = key % ZIP_CACHE_N;
   int c;
   if (g_zipc[slot].key == key && g_zipc[slot].size == size)
      return g_zipc[slot].console;
   c = zip_rom_peek(path, &e) == 0 ? e.console : -1;
   if (c == FE_CONSOLE_MD)
   {
      /* a .bin in the archive gets the loose file's test: SEGA at 0x100 or an SMD header (another system's .bin is not listed) */
      size_t nl = strlen(e.name);
      if (nl > 4 && !strcasecmp(e.name + nl - 4, ".bin"))
      {
         unsigned char head[0x110];
         int got = zip_rom_head(path, &e, head, sizeof(head));
         if (got < 0 || !gamedb_md_head_ok(head, (unsigned)got, e.usize))
            c = -1;
      }
   }
   g_zipc[slot].key = key;
   g_zipc[slot].size = size;
   g_zipc[slot].console = (signed char)c;
   fe_evt("zip_peek path=\"%s\" console=%d entry=\"%s\"", path, c, e.name);
   return c;
}

/* Why the last zip_unpack refused (a line for the notice); "" when it did not */
static char g_arc_note[96];

/* The notice's last line for an archive that did not start */
static const char *arc_note(const char *path)
{
   if (g_arc_note[0])
      return g_arc_note;
   return has_ext(path, ".7z") ? tr("app.the_7z_file_could_not_be") : tr("app.the_zip_file_could_not_be");
}

static int zip_unpack(const char *zip, fe_console_t console, char *out,
                      size_t cap, long *size)
{
   zip_rom_entry e;
   struct stat zs;
   char dir[APP_PATH_CAP], key[APP_PATH_CAP + 8], last[APP_PATH_CAP + 16];
   char want[96], have[96] = "", prev[APP_PATH_CAP] = "", stem[APP_PATH_CAP];
   const char *ext, *why = NULL;
   long have_size = -1;
   int rc = zip_rom_peek(zip, &e);
   FILE *f;

   if (rc != 0)
      why = rc == -2 ? "zip_unsupported" : "zip_no_game";
   else if (e.console != (int)console)
      why = "zip_other_console";
   g_arc_note[0] = '\0';
   if (why)
   {
      if (rc == -2 && e.usize > ZIP_ROM_MAX)
         snprintf(g_arc_note, sizeof(g_arc_note), tr("app.the_game_in_it_is_over"), ZIP_ROM_MAX >> 20);
      else if (rc == -2 && e.method == 7 && e.csize > SZ_ROM_BLOCK_MAX)
         snprintf(g_arc_note, sizeof(g_arc_note), tr("app.its_block_is_over_mb_too"), SZ_ROM_BLOCK_MAX >> 20);
      else if (rc == -2)
         snprintf(g_arc_note, sizeof(g_arc_note), tr("app.it_is_encrypted_or_packed_in"));
      else if (rc != 0)
         snprintf(g_arc_note, sizeof(g_arc_note), tr("app.no_game_this_app_can_start"));
      else
         snprintf(g_arc_note, sizeof(g_arc_note), tr("app.the_game_in_it_is_for"));
      fe_evt("boot_refused reason=%s path=%s", why, zip);
      return -1;
   }
   ext = console == FE_CONSOLE_GBC ? ".gbc" : console == FE_CONSOLE_GB ? ".gb"
       : console == FE_CONSOLE_SNES ? ".smc" : ".gba";
   if (console == FE_CONSOLE_NES)
   {
      /* the entry's own kind: a disk image, a UNIF file or an iNES cartridge */
      size_t nl = strlen(e.name);
      ext = nl > 5 && !strcasecmp(e.name + nl - 5, ".unif") ? ".unif"
          : nl > 4 && !strcasecmp(e.name + nl - 4, ".unf") ? ".unf"
          : nl > 4 && !strcasecmp(e.name + nl - 4, ".fds") ? ".fds" : ".nes";
   }
   if (console == FE_CONSOLE_WSWAN)
   {
      size_t nl = strlen(e.name);
      ext = nl > 4 && !strcasecmp(e.name + nl - 4, ".wsc") ? ".wsc"
          : nl > 4 && !strcasecmp(e.name + nl - 4, ".pc2") ? ".pc2" : ".ws";
   }
   if (ui_console_is_sega(console))
   {
      /* the entry's own extension: md.bin runs it as the console the launch file names, and an SMD file is told by its bytes */
      static const char *const sx[] = { ".md", ".gen", ".smd", ".bin", ".68k", ".sms", ".gg", ".sg", ".sc" };
      size_t nl = strlen(e.name), k;
      ext = console == FE_CONSOLE_MD ? ".md" : console == FE_CONSOLE_SMS ? ".sms"
          : console == FE_CONSOLE_GG ? ".gg" : ".sg";
      for (k = 0; k < sizeof(sx) / sizeof(sx[0]); k++)
         if (nl > strlen(sx[k]) && !strcasecmp(e.name + nl - strlen(sx[k]), sx[k]))
            ext = sx[k];
   }
   snprintf(stem, sizeof(stem), "%s", base_name(zip));
   stem[strlen(stem) - arc_ext_len(zip)] = '\0';          /* ".zip" or ".7z" */
   if (path_fmt(dir, sizeof(dir), "%s/unzipped", g_app_root) != 0 ||
       path_fmt(out, cap, "%s/%s%s", dir, stem, ext) != 0 ||
       path_fmt(key, sizeof(key), "%s.key", out) != 0 ||
       path_fmt(last, sizeof(last), "%s/last.txt", dir) != 0 ||
       stat(zip, &zs) != 0)
   {
      fe_evt("boot_refused reason=zip_path path=%s", zip);
      return -1;
   }
   mkdir(dir, 0777);
   snprintf(want, sizeof(want), "zip=%ld:%ld crc=%08lx size=%lu",
            (long)zs.st_size, (long)zs.st_mtime, e.crc, e.usize);
   if ((f = fopen(key, "r")) != NULL)
   {
      if (!fgets(have, sizeof(have), f))
         have[0] = '\0';
      fclose(f);
      have[strcspn(have, "\r\n")] = '\0';
   }
   if (!strcmp(have, want) && file_size(out, &have_size) == 0 &&
       have_size == (long)e.usize)
   {
      fe_evt("zip_unpack reused=1 path=%s", out);
      *size = have_size;
      return 0;
   }
   /* one game at a time: the one unpacked before goes */
   if ((f = fopen(last, "r")) != NULL)
   {
      if (!fgets(prev, sizeof(prev), f))
         prev[0] = '\0';
      fclose(f);
      prev[strcspn(prev, "\r\n")] = '\0';
      if (prev[0] && strcmp(prev, out) &&
          !strncmp(prev, dir, strlen(dir)) && prev[strlen(dir)] == '/' &&
          !strchr(prev + strlen(dir) + 1, '/'))
      {
         char pk[APP_PATH_CAP + 8];
         remove(prev);
         if (path_fmt(pk, sizeof(pk), "%s.key", prev) == 0)
            remove(pk);
      }
   }
   remove(key);
   ui_loading_update(tr("app.unpacking_game"), 0, 0);   /* the loading screen, when it is up: a big .7z takes a moment */
   rc = zip_rom_extract(zip, &e, out);
   fe_evt("zip_unpack rc=%d entry=\"%s\" method=%d size=%lu path=%s", rc,
          e.name, e.method, e.usize, out);
   if (rc != 0)
   {
      snprintf(g_arc_note, sizeof(g_arc_note), rc == -2 ? (e.method == 7 ? tr("app.it_is_damaged_or_packed_in") : tr("app.the_game_in_it_is_damaged")) : tr("app.the_game_in_it_could_not"));
      fe_evt("boot_refused reason=%s path=%s",
             rc == -2 ? "zip_crc" : "zip_extract", zip);
      return -1;
   }
   if ((f = fopen(key, "w")) != NULL)
   {
      fprintf(f, "%s\n", want);
      fclose(f);
   }
   if ((f = fopen(last, "w")) != NULL)
   {
      fprintf(f, "%s\n", out);
      fclose(f);
   }
   *size = (long)e.usize;
   return 0;
}

/* The game id a Two players room names for a SNES library file (the list's Settings > Two players filters the rooms with it).
 * A zip is unpacked as the start would do it (the same cache, so the start does not unpack it twice). */
int ui_host_snes_game_id(const char *path, char out[9])
{
   char un[APP_PATH_CAP];
   long usz = 0;

   if (!path || !out)
      return 0;
   out[0] = '\0';
   if (is_arc(path))
   {
      zip_rom_entry e;
      fe_console_t zc = FE_CONSOLE_SNES;
      if (zip_rom_peek(path, &e) >= -2 && e.console >= 0 && ui_console_is_sega(e.console))
         zc = (fe_console_t)e.console;
      if (zip_unpack(path, zc, un, sizeof(un), &usz) != 0)
         return 0;
      path = un;
   }
   return link_snes_game_id(path, out);
}

static int game_boot(const char *rom_path, fe_console_t console)
{
   fe_host_config cfg;
   long size = 0;
   int rc;

   const char *rom_file = rom_path;     /* the cartridge's bytes      */
   static char unzipped[APP_PATH_CAP];

   memset(&g_game, 0, sizeof(g_game));
   game_state_reset();
   if (file_size(rom_path, &size) != 0 ||
       path_fmt(g_game.rom_path, sizeof(g_game.rom_path), "%s", rom_path) != 0)
   {
      fe_evt("boot_refused reason=no_rom path=%s", rom_path);
      return -1;
   }
   if (is_arc(rom_path))
   {
      /* A zipped game: the cartridge is unpacked once into unzipped/ and
       * started from there; its saves and states stay beside the .zip,
       * named after it (Game.zip -> Game.sav). */
      if (zip_unpack(rom_path, console, unzipped, sizeof(unzipped), &size)
             != 0)
         return -1;
      rom_file = unzipped;
      g_game.zipped = 1;
   }
   /* A GBA cartridge begins with a 192-byte header.  A shorter file is not
    * one, and the GBA core, which takes any file, would run its zero-filled
    * remainder for ever. */
   if (console == FE_CONSOLE_GBA && size < 0xC0)
   {
      fe_evt("boot_refused reason=not_a_cartridge size=%ld path=%s", size,
             rom_path);
      return -1;
   }
   /* ...and one that is long enough but is not a cartridge either (a
    * download cut short and padded, another kind of file under this name)
    * does worse than run nothing: the core follows its bytes as code, and
    * on the twins that ends in a crash (x86) or in a frame that never
    * finishes (ARM).  Every cartridge, homebrew included, begins with a
    * branch (0xEA in the entry word's top byte) and carries 0x96 at 0xB2;
    * a file with NEITHER is refused -- one sign is enough to be let in. */
   if (console == FE_CONSOLE_GBA)
   {
      unsigned char hdr[0xC0];
      FILE *f = fopen(rom_file, "rb");
      size_t got = f ? fread(hdr, 1, sizeof(hdr), f) : 0;
      if (f)
         fclose(f);
      if (got != sizeof(hdr) || (hdr[3] != 0xEA && hdr[0xB2] != 0x96))
      {
         fe_evt("boot_refused reason=not_a_cartridge header=%02x/%02x "
                "path=%s", got > 3 ? hdr[3] : 0, got > 0xB2 ? hdr[0xB2] : 0,
                rom_path);
         return -1;
      }
   }
   g_game.console = console;
   snprintf(g_game.boot_path, sizeof(g_game.boot_path), "%s", rom_file);
   if (rom_file == rom_path)
   {
      /* A patch beside the game (rom_patch.h): the cores load the patched
       * copy; the saves stay the game's own. */
      long psize = 0;
      int prc = patch_prepare(rom_path, g_game.boot_path,
                              sizeof(g_game.boot_path), &psize);
      if (prc == 1)
      {
         g_game.patched = 1;
         size = psize;
      }
      else
         snprintf(g_game.boot_path, sizeof(g_game.boot_path), "%s",
                  g_game.rom_path);
   }
   g_game.rom_bytes = size;

   /* PER-CONSOLE DISPLAY PROFILE (docs/DISPLAY-FEATURES.md): the running
    * ROM's console decides scale, filter, ambient bars and DMG palette.
    * Before ui_loading_begin, which bakes the ambient texture. */
   g_pcfg.console = (int)console;
   pcfg_display_select((int)console);
   {
      /* PER-GAME SETTINGS (config_psp.h): games/<ROM file name>.ini, which
       * may give this game a look of its own. */
      char gpath[APP_PATH_CAP];
      const char *bn = base_name(rom_path);
      if (path_fmt(gpath, sizeof(gpath), "%s/games/%s.ini", g_app_root,
                   bn) != 0 || strlen(gpath) >= FE_INI_PATH_CAP)
      {
         /* A name too long for the settings file's path (fe_util.h): its
          * first 60 characters and a checksum of the whole name. */
         if (path_fmt(gpath, sizeof(gpath), "%s/games/%.60s-%08x.ini",
                      g_app_root, bn,
                      (unsigned)fe_crc32(0, (const uint8_t *)bn,
                                         strlen(bn))) != 0 ||
             strlen(gpath) >= FE_INI_PATH_CAP)
            gpath[0] = 0;
      }
      pcfg_game_begin(gpath, (int)console);
      g_zap_told = -1;
      g_zap_trig = 0;
      g_zap_keep = 0;
      /* The crash-loop guard: the marker for this start; a game that closed
       * the app twice in a row starts with the safe picture */
      if (boot_guard_game_begin(rom_path, guard_risky((int)console)) &&
          boot_guard_take_look())
         pcfg_game_safe_look();
   }
   vid_set_mode(g_pcfg.scale, g_pcfg.filter);
   ui_host_look_changed();
   vid_ambient_mode(app_ambient_mode());
   vid_ambient_fallback(ui_console_shade((int)console));
   overlay_apply(rom_path, console);
   fe_evt("display_profile console=%s scale=%s filter=%s ambient=%d "
          "gb_palette=%d", pcfg_console_tag((int)console),
          vid_scale_name(g_pcfg.scale), vid_filter_name(g_pcfg.filter),
          g_pcfg.ambient, g_pcfg.gb_palette);

   /* The battery save sits beside the ROM, named as the PSP names it: the
    * ROM's extension replaced, except that a GB or GBC game keeps it in the
    * name, so "Game.gb" and "Game.gba" never share a file.  The states and
    * everything else go under the app folder (psp/sidecar.h); what an older
    * version left beside the ROM is moved there. */
   if (psp_rom_path_suffix(g_game.save_path, sizeof(g_game.save_path),
                           rom_path,
                           console == FE_CONSOLE_GBA ? ".sav" :
                           console == FE_CONSOLE_NES ? ".srm" :
                           console == FE_CONSOLE_WSWAN ? ".srm" :
                           gbk_ext_kind(rom_path) == GBK_GBC ||
                           (gbk_ext_kind(rom_path) == GBK_NONE &&
                            console == FE_CONSOLE_GBC) ? ".gbc.sav" : ".gb.sav")
          != 0 ||
       sidecar_state1(g_game.state_path, sizeof(g_game.state_path),
                      g_app_root, rom_path, console) != 0 ||
       sidecar_legacy_state1(g_game.legacy_state_path,
                             sizeof(g_game.legacy_state_path), rom_path,
                             console) != 0)
   {
      fe_evt("boot_refused reason=sidecar_path_too_long rom=%s", rom_path);
      return -1;
   }
   {
      sidecar_mig mig;
      char flat[APP_PATH_CAP];
      sidecar_make_dirs(g_app_root);
      if (sidecar_flat_of(flat, sizeof(flat), g_game.state_path) != 0)
         flat[0] = '\0';
      /* 1.2 beside the ROM, 1.3 flat: into the game's bucket, once */
      sidecar_migrate_game(g_game.legacy_state_path, flat, g_game.state_path, &mig);
      {
         char d[APP_PATH_CAP];
         const char *sl = strrchr(g_game.state_path, '/');
         if (sl && (size_t)(sl - g_game.state_path) < sizeof(d))
         {
            memcpy(d, g_game.state_path, (size_t)(sl - g_game.state_path));
            d[sl - g_game.state_path] = '\0';
            mkdir(d, 0777);       /* the bucket, for the states to come */
         }
      }
      if (mig.moved || mig.copied || mig.failed || mig.kept)
         fe_evt("sidecar_migrate rom=%s moved=%u copied=%u failed=%u kept=%u",
                rom_path, mig.moved, mig.copied, mig.failed, mig.kept);
      /* a file beside the ROM that the game's folder has a copy of: out of
       * the ROM folder (save_sync.h), so it holds the ROM and its save */
      if (mig.kept)
         (void)save_sync_tidy_beside_rom(g_game.legacy_state_path,
                                         g_game.state_path);
   }
   {
      char sync_note[160], rsm[APP_PATH_CAP];
      int kind = console == FE_CONSOLE_GBA ? SS_KIND_GBA :
                 console == FE_CONSOLE_GBC ? SS_KIND_GBC :
                 console == FE_CONSOLE_GB ? SS_KIND_GB :
                 console == FE_CONSOLE_NES ? SS_KIND_NES : SS_KIND_WSWAN;
      if (psp_state_resume_path(rsm, sizeof(rsm), g_game.state_path) != 0)
         rsm[0] = 0;
      /* a save the player asked for (Import save) before anything reads it;
       * "Continue" is a moment of the old one, so it is set aside too */
      g_save_swapped = save_sync_import_apply(g_game.save_path, rsm, sync_note,
                                              sizeof(sync_note));
      if (g_save_swapped != 0)
         snprintf(g_import_note, sizeof(g_import_note), "%s", sync_note);
      else
         save_import(rom_path, g_game.save_path, kind);
      save_sync_game_start(g_game.save_path, sync_note, sizeof(sync_note));
      if (sync_note[0])
         snprintf(g_import_note, sizeof(g_import_note), "%s", sync_note);
      /* 1.4: a plain copy for RetroArch, once per game (save_sync.h); the
       * sentence is shown once, the census line every start */
      save_sync_set_game(g_game.save_path, rom_path, kind);
      save_sync_heal_game(g_game.save_path, rom_path, kind, sync_note,
                          sizeof(sync_note));
      if (sync_note[0])
         snprintf(g_import_note, sizeof(g_import_note), "%s", sync_note);
   }
   ui_set_state_base(g_game.state_path);
   ui_loading_begin(rom_path);
   game_identity();
   fe_evt("game rom=%s size=%ld console=%s code=%s save=%s", rom_path, size,
          console_name(console),
          g_game.code[0] ? g_game.code : g_game.gb_title, g_game.save_path);

   memset(&cfg, 0, sizeof(cfg));
   cfg.console        = console;
   cfg.rom_path       = g_game.boot_path;   /* patched, if it has a patch */
   cfg.system_dir     = app_bios_dir();  /* gba_bios.bin, if there is one   */
   cfg.save_path      = g_game.save_path;
   cfg.video_frame    = sink_video;
   cfg.audio_frames   = sink_audio;
   cfg.input_bitmask  = sink_input;
   cfg.time_us        = plat_time_us;
   cfg.yield_thread   = sink_yield;
   if (g_sw.core_phase)
   {
      /* the clock first: the core refuses a level without one */
      smc_prof_clock = app_prof_clock;
      core_phase_set_level((unsigned)g_sw.core_phase);
      cfg.core_phase = app_core_phase;
   }
   cfg.wallclock      = plat_wallclock;
   cfg.gb_palette     = g_pcfg.gb_palette;
   cfg.gbc_raw_colors = !g_pcfg.gbc_color_correction;
   /* the Game Boy core: this game's own choice, else Settings > Gameplay > Game Boy core */
   cfg.gb_accurate    = g_pgame.on && g_pgame.gb_core >= 0 ? g_pgame.gb_core : g_pcfg.gb_core;
   cfg.boot_status    = loading_stage;

   if (console == FE_CONSOLE_GBA)
   {
      uint32_t blocks = (uint32_t)((size + (1 << 20) - 1) >> 20);
      gamepak_buffer_cap = blocks < 1 ? 1 : blocks > 32 ? 32 : blocks;
      gpsp_wallclock = plat_wallclock;
      /* [rtc] the in-game clock is the Vita's own (fe_host.c); CONFIG.INI
       * rtc_realtime=0 is the kill switch back to base + frames played.
       * [save-type] this game's own battery type, if the player chose one. */
      cfg.gba_rtc_frames_only = g_pcfg.rtc_realtime ? 0 : 1;
      cfg.gba_save_type       = g_pgame.save_type;
#ifdef GBA_LINK
      /* The link partner's machine (instance B, docs/GBA-LINK-MIRROR.md) is
       * loaded with the game and stays loaded: the simplest of fe_host's
       * arrangements, and the one the local link needs.  The PSP lends B's
       * memory to the ROM cache between sessions and reloads the game
       * around each one (section 19) because it has 24 MiB; none of that
       * is needed here.
       *   gba_dual          B exists
       *   gba_dual_session  ...and waits for a session (or the local link)
       *                     instead of running as the bench pair
       *   gba_dual_late 0   loaded at boot, not at session start
       *   gba_link_nolend   B's memory is never the ROM cache's */
      cfg.gba_dual         = 1;
      cfg.gba_dual_session = 1;
      cfg.gba_dual_late    = 0;
      cfg.gba_link_nolend  = 1;
      /* faster link play (g_sw above) */
      cfg.gba_dual_cable_fast = g_sw.gba_link_fast >= 0 &&
                                g_sw.gba_link_fast <= 3 ? g_sw.gba_link_fast
                                                        : 0;
      cfg.gba_dual_partner_audio = g_sw.gba_link_headless_audio == 2 ? -1 :
                                   g_sw.gba_link_headless_audio ? 0 : 1;
      if (g_sw.link_bench)
      {
         static char hash_path[APP_PATH_CAP];
         cfg.gba_dual_session = 0;      /* the bench pair, not a session */
         cfg.gba_dual_mirror  = 1;
         if (path_fmt(hash_path, sizeof(hash_path), "%s/log/linkhash.txt",
                      g_app_root) == 0)
            cfg.gba_dual_hash = hash_path;
      }
#endif
   }
   /* The link layer's hooks for this boot: the stall absorption, the bulk
    * lane, the partner-cartridge lookup. */
   link_host_config(&cfg);
   ui_linkmode_load(g_app_rom_dir);

   if (console == FE_CONSOLE_GBA)      /* [rtc] this game's Clock (RTC) row */
      fe_host_option_set("gpsp_rtc", g_pgame.rtc_mode == PCFG_RTC_ON ? "enabled"
                         : g_pgame.rtc_mode == PCFG_RTC_OFF ? "disabled"
                         : "auto");
   if (!g_sw.drc)
      fe_host_option_set("gpsp_drc", "disabled");
   gpsp_rom_load_progress = loading_progress;
   if (console == FE_CONSOLE_NES)
   {
      /* disksys.rom (the Disk System BIOS, supplied by the player) beside the
       * game or in the app folder */
      char sysdir[APP_PATH_CAP];
      if (path_fmt(sysdir, sizeof(sysdir), "%s/nes", g_app_root) == 0)
         gbmux_nes_system_dir(sysdir);
   }
   if (console == FE_CONSOLE_WSWAN)
      app_ws_options();          /* this game's Rotation, Vertical play, palette */
   if (console == FE_CONSOLE_NES)
      app_nes_options();         /* Wide view */
   if (console == FE_CONSOLE_GBA)
   {
      /* before the load: they take effect at load / reset (both machines) */
      extern void gpsp_smc_partial_set(uint32_t on);
      extern void gbab_gpsp_smc_partial_set(uint32_t on) __attribute__((weak));
      extern void gpsp_dispatch_cache_set(uint32_t on) __attribute__((weak));
      extern void gbab_gpsp_dispatch_cache_set(uint32_t on) __attribute__((weak));
      extern void gpsp_jit_lazy_set(uint32_t on, uint32_t budget);
      extern void gbab_gpsp_jit_lazy_set(uint32_t on, uint32_t budget) __attribute__((weak));
      gpsp_jit_lazy_set((uint32_t)g_jit_lazy, (uint32_t)g_jit_lazy_budget);
      if (gbab_gpsp_jit_lazy_set)
         gbab_gpsp_jit_lazy_set((uint32_t)g_jit_lazy, (uint32_t)g_jit_lazy_budget);
      gpsp_smc_partial_set((uint32_t)g_sw.smc_partial);
      if (gbab_gpsp_smc_partial_set)
         gbab_gpsp_smc_partial_set((uint32_t)g_sw.smc_partial);
      if (gpsp_dispatch_cache_set)
         gpsp_dispatch_cache_set((uint32_t)g_sw.dispatch_cache);
      if (gbab_gpsp_dispatch_cache_set)
         gbab_gpsp_dispatch_cache_set((uint32_t)g_sw.dispatch_cache);
      fe_evt("jit_switches smc_partial=%d dispatch_cache=%d jit_lazy_exits=%d "
             "jit_lazy_budget=%d", g_sw.smc_partial, g_sw.dispatch_cache,
             g_jit_lazy, g_jit_lazy_budget);
   }
   rc = fe_host_boot(&cfg);
   gpsp_rom_load_progress = NULL;
   {
      double fps = console == FE_CONSOLE_NES && rc == 0 ? gbmux_nes_fps() : 0.0;
      g_frame_ns = fps > 1.0 ? (uint64_t)(1e9 / fps + 0.5) : GBA_FRAME_NS;
      /* the NES machine's calls come once per refresh (vsync) or once per
       * g_frame_ns (timer): a 50 Hz game runs 5 frames of 6 on the first */
      gbmux_set_display_rate(g_sw.pace_mode == PACE_VSYNC
                             ? (double)plat_refresh_mhz() / 1000.0
                             : 1e9 / (double)g_frame_ns);
   }
   /* The link menus' view of this game: can it host a Link Cable room in
    * this boot (instance B loaded)? */
   mgift_vita_game(rc == 0 && console == FE_CONSOLE_GBA ? g_game.code
                                                        : NULL);
   g_game_console = rc == 0 ? (int)console : -1;
   ui_set_game(console == FE_CONSOLE_GBA ? g_game.code : NULL,
               console == FE_CONSOLE_GBA ? NULL : g_game.gb_title,
               g_game.key, rc == 0 ? fe_host_gba_cable_ready() : 0);
   if (rc != 0)
   {
      ui_loading_finish(0);
      fe_host_session_reset();
      fe_evt("boot_failed rc=%d rom=%s", rc, rom_path);
      return -1;
   }
   ui_loading_finish(1);
   g_game_loaded = 1;
   if (fe_host_gb_core_notice_take() == 1)
      osd_toast(tr("toast.accurate_core_can_t_run_this_cartridge"));
   g_faults_seen = fe_host_guest_faults();   /* the count is the process's */
   fe_evt("gba_cable_ready=%d", fe_host_gba_cable_ready());
   plat_memory_report();        /* now the core has taken its memory */

   g_steady_at_boot = 1;
   app_steady_options();
   g_steady_at_boot = 0;
   g_ahead_began = 0;
   app_quick_options();       /* Quick response: this game's mode */
   g_audio_ok = audio_start(fe_host_sample_rate(), pace_speed_x1e6()) == 0;
   fe_evt("audio on=%d in_rate=%u out_rate=%u grain=%u speed_x1e6=%u",
          g_audio_ok, fe_host_sample_rate(), AUDIO_OUT_RATE, AUDIO_GRAIN,
          pace_speed_x1e6());
   if (!g_audio_ok)
      osd_toast(tr("toast.audio_output_unavailable"));
   if (g_import_note[0])
      osd_toast("%s", g_import_note);
   if (g_patch_note[0])
   {
      if (!g_game.patched)
         osd_toast(tr("toast.patch_not_applied"));
      osd_toast("%s", g_patch_note);
   }
   io_start();

   {
      /* (a zipped game's checksum and header are the unpacked file's) */
      int n = cheats_load(g_app_root, g_game.zipped ? g_game.boot_path
                                                    : g_game.rom_path, console);
#ifdef __vita__
      int pend = cheats_db_pending();
      fe_evt("cheats_load n=%d enabled=%d match=%d db=\"%s\" deferred=%d", n,
             cheats_enabled_count(), pend ? 0 : cheats_db_match(),
             pend ? "" : cheats_db_game(), pend);
#else
      fe_evt("cheats_load n=%d enabled=%d match=%d db=\"%s\"", n,
             cheats_enabled_count(), cheats_db_match(), cheats_db_game());
#endif
   }
   link_game_begin();
   link_local_game_begin();
   osd_session_chip_refresh();
   sgb_border_begin();
   sensor_game_begin();         /* before the rewind sizes its log */
   gbcam_game_begin();
   rewind_configure(g_pcfg.rewind, g_pcfg.rewind_mb);
   rewind_game_begin();
   resume_game_begin();
   /* after the cheats are loaded: Hardcore takes them out of the core */
   ra_game_begin(g_game.boot_path, console);
   /* the game list's preview of this game (clip_vita.h) */
   clip_game_begin(g_pcfg.previews && g_sw.clips);
   fe_evt("clip_begin on=%d", g_pcfg.previews && g_sw.clips);

   app_pace_reset();
   return 0;
}

/* The game goes away: cheats and the link first (while the core still
 * exists), then the sound, the writer thread, and only then fe_host flushes,
 * closes the save and unloads the core -- the order the save's safety
 * depends on.  Afterwards the process is where a fresh boot's is, for the
 * next game: `hold` keeps the "Returning to game list" picture moving while
 * all that happens (docs/INPROC-RETURN.md). */
static void game_unload(int hold)
{
   unsigned frames = fe_host_frame_count();

   boot_guard_game_end();       /* a clean leave: the start worked */
   pcfg_game_end();             /* its own settings written, the console's back */
   sensor_game_end();
   gbcam_game_end();

   if (hold)
   {
      app_backdrop_from_snapshot();
      ui_return_hold();
   }
   if (g_ff.on)
      ff_set(0);
   ctl_turbo_stop(&g_turbo);    /* the game was left: nothing auto-fires */
   mgift_vita_stop(1);          /* the cart leaves with the game */
   mgift_vita_game(NULL);
   g_game_console = -1;
   cheats_flush();
   cheats_button(0);
   link_local_game_end();       /* the pair first: it runs on this game */
   link_game_end();
   if (hold) ui_return_tick();
   audio_stop();
   io_stop();
   rewind_game_end();           /* its memory back, before the next game's */
   clip_game_end();
   if (hold) ui_return_tick();
   fe_evt("game_unload frames=%u", frames);
   /* The second GBA machine goes with the game.  fe_host_shutdown leaves it
    * alone (on the PSP it comes and goes with a session); here every GBA
    * game brings it up at boot, so without this each game played would
    * leave its buffers behind.  Before the first machine's: the two share
    * the cartridge. */
   if (fe_gbadual_loaded())
      fe_gbadual_unload();
   fe_host_shutdown();
   g_game_loaded = 0;
   cheats_unload();
   ui_cheat_search_free();
   if (hold) ui_return_tick();

   /* A fresh boot's per-game state. */
   fe_host_session_reset();
   osd_reset();
   ui_close();
   vid_ambient_drop();
   vid_set_vsync(1);
   app_frame_forget();
}

void app_quit_game(const char *why)
{
   if (g_quit == QUIT_NONE)
      g_quit = QUIT_GAMELIST;
   snprintf(g_quit_why, sizeof(g_quit_why), "%s", why ? why : "");
   fe_evt("quit_game why=\"%s\"", g_quit_why);
}

/* ---- the in-game menu's actions -------------------------------------------------
 * ui_frame() returns what the player asked for; the loop does it.  One case
 * per action: a new action is a new case. */
static void menu_action(ui_action act)
{
   if (act != UI_ACT_NONE)
   {
      g_view_error = NULL;       /* a reason lasts until the next action */
      g_view_err_part = ERR_NONE;
   }
   switch (act)
   {
   case UI_ACT_NONE:
   case UI_ACT_RESUME:           /* ui_frame closed the menu itself */
      break;

   case UI_ACT_SAVESTATE:
   {
      /* The Save states page stays open and reports on its own plate
       * (docs/UI-OVERLAY.md section 13); the toast is for any other page. */
      int rc = link_locks_states() ? -1
             : state_save_slot((unsigned)ui_state_slot());
      if (!ui_state_save_done(rc))
         osd_toast(rc == 0 ? tr("toast.state_saved") : rc == -3 ? tr("toast.slot_is_locked")
                                                      : tr("toast.state_save_failed"));
      break;
   }
   case UI_ACT_UNDOLOAD:
   {
      int rc = link_locks_states() ? -1
             : ra_hardcore_active() ? -2 : state_undo_load();
      if (rc == -2)
         fe_evt("hardcore_refused what=state_load via=undo");
      if (!ui_state_load_done(rc))
         osd_toast(rc == 0 ? tr("toast.load_undone") : tr("toast.nothing_to_undo"));
      break;
   }
   case UI_ACT_LOADSTATE:
   {
      /* Loaded: the menu closes, back into the game. */
      int rc = link_locks_states() ? -1
             : ra_hardcore_active() ? -2
             : state_load_slot((unsigned)ui_state_slot(), "menu");
      if (rc == -2)
         fe_evt("hardcore_refused what=state_load via=menu");
      if (!ui_state_load_done(rc))
         osd_toast(rc == 0 ? tr("toast.state_loaded")
                   : rc == -2 ? tr("toast.hardcore_mode_states_cannot_be_loaded")
                   : fe_host_state_other_core_take()
                       ? tr("toast.this_state_is_from_the_other_gb_core")
                       : tr("toast.no_state_to_load"));
      break;
   }

   /* ---- Play together: the network (app_vita.h part A, link_vita.c).
    * What each expects is ui_host_hooks.h section 7.  The two ways of
    * linking exclude each other, and that is decided HERE, so neither link
    * file needs to know the other. */
   case UI_ACT_NET_HOST:
      /* The menu stays open on its waiting page and reads the outcome from
       * the view (link_view_set): the room, or the reason. */
      if (link_local_active())
         g_view_error = tr("app.stop_the_two_player_game_on");
      else if (mgift_vita_active())
         g_view_error = tr("app.stop_mystery_gift_first");
      else
      {
         g_view_err_part = ERR_NET;
         link_action(1);
      }
      break;
   case UI_ACT_NET_JOIN:
      /* The menu has closed; what to join is *ui_join_target(). */
      if (link_local_active())
         toast_now(tr("toast.stop_the_two_player_game_on"));
      else if (mgift_vita_active())
         toast_now(tr("toast.stop_mystery_gift_first"));
      else
         link_action(0);
      break;
   case UI_ACT_NET_DISCONNECT:
      /* Stop hosting, cancel a Host still coming up, or end the session. */
      link_disconnect();
      break;
   case UI_ACT_ONLINE_OPEN_JOIN:
      /* The room's game is another file than the running one: leave this
       * game (no notice: the player chose it), open that file, and join
       * the room once it is up (the target is still *ui_join_target()). */
      snprintf(g_next_rom, sizeof(g_next_rom), "%s", ui_online_open_path());
      g_join_pending = g_next_rom[0] != '\0';
      if (g_join_pending)
         app_quit_game("");
      break;

   /* ---- Play together: two players on this Vita (part B, local_vita.c).
    * The menu stays open on its page for all three. */
   case UI_ACT_NET_LOCAL:
      if (link_net_busy())
         g_view_error = tr("app.end_the_network_game_first");
      else
      {
         g_view_err_part = ERR_LOCAL;
         link_local_start();
         app_wide_apply();
      }
      break;
   case UI_ACT_NET_LOCAL_STOP:
      link_local_stop();
      app_wide_apply();
      break;
   case UI_ACT_NET_LOCAL_SWAP:
      link_local_next_view();
      break;

   /* ---- Mystery Gift (vita/mgift_vita.c): the screen stays open and
    * reads its two lines from mgift_ui_line1/2. */
   case UI_ACT_NET_MGIFT:
      mgift_vita_start();
      break;
   case UI_ACT_NET_MGIFT_STOP:
      mgift_vita_stop(0);
      break;

   case UI_ACT_GAMELIST:
      /* The full clean unload (save flushed, threads stopped), then the
       * game list again, in this process. */
      pcfg_save();
      g_quit = QUIT_GAMELIST;
      break;
   case UI_ACT_RELAUNCH:
      /* On the PSP: a setting that is only read at boot changed, restart
       * the app.  The Vita's UI never returns it (nothing there is latched
       * that way); were it to, the game list reads its settings each time
       * it opens, so going back to it is the restart. */
      pcfg_save();
      g_quit = QUIT_GAMELIST;
      break;
   case UI_ACT_EXIT:
      g_quit = QUIT_EXIT;
      break;
   }
}

/* ---- the game loop ---------------------------------------------------------------- */

/* The tail of every iteration: the OSD over whatever was drawn, the
 * present, the wait for this frame's refresh.
 *
 * PRESENT, THEN WAIT -- the reverse of the PSP's loop, which waits for the
 * blank and swaps inside it because its swap is immediate and would tear.
 * The Vita's is a flip queued for the next blank: queued as soon as the
 * frame is drawn it is on the glass at the very next refresh, one whole
 * refresh sooner than a flip queued after waiting.  That refresh is input
 * latency, and it costs nothing to give back.  The pacer then waits for the
 * blank the flip happens on, so the next frame's pad is read just after
 * it. */
/* The drawing side of smooth hand-over (handoff_glue.h): on the drawing
 * thread, what frame_present below does on this one. */
static void ho_draw(const uint16_t *pix, unsigned w, unsigned h, size_t pitch,
                    uint32_t seq, int user, const void *extra)
{
   const uint64_t ts0 = plat_time_us();
   uint32_t d;
   (void)user;
   (void)seq;                  /* only the picture trace reads it */
   PIC_TRACE(seq, pix, w, h, pitch);
   vid_draw_frame(pix, w, h, pitch);
   osd_draw_snap((const osd_snap *)extra);
   {
      const uint64_t ts = plat_time_us();
      plat_present_hook();
      vid_swap();
      present_note();
      d = (uint32_t)(plat_time_us() - ts);
      g_win.swap_sum += d;
      if (d > g_win.swap_max)
         g_win.swap_max = d;
      ho_note_present_wait(d);   /* the cost handed to the pacer leaves this out */
   }
   (void)ts0;
}

static void frame_present(int paced)
{
   int handed = 0;
   if (ho_staged())
   {
      if (g_app_drew)
         ho_abandon();           /* something drew here: that is the picture */
      else
      {
         /* the toasts as of this frame go with it; its cost is this
          * thread's work for it */
         /* (a rewind step's picture is not a frame of play: no cost for
          * Steady pacing, as the old path fed none; a pass that ran no
          * frame of its own counts from its start) */
         osd_take((osd_snap *)ho_staged_extra());
         ho_commit(rewind_active() ? 0u
                   : (uint32_t)(plat_time_us() - (g_ho_t0 >= g_app_frame_t0
                                                  ? g_ho_t0 : g_app_frame_t0)));
         handed = 1;
      }
   }
   if (handed)
      ho_consume_inline();       /* the twin: drawn here, as before */
   else if (ho_threaded() && !g_app_drew)
      ;                          /* the display is the drawing thread's */
   else
   {
   if (g_app_drew)
      osd_draw();
   if (paced || g_app_drew)      /* unlimited: only when there is a picture */
   {
      /* (how long the present waits: the display queue full) */
      const uint64_t ts = plat_time_us();
      uint32_t d;
      plat_present_hook();
      vid_swap();                /* presents only if a whole frame was drawn */
      present_note();
      d = (uint32_t)(plat_time_us() - ts);
      g_win.swap_sum += d;
      if (d > g_win.swap_max)
         g_win.swap_max = d;
   }
   }
   if (paced)
   {
      /* The frame is presented -- its scene is with the GPU from here, not
       * after the time lent below -- and its refresh is not due: lend the
       * time to the CPU upscalers (upscale_vita.h), up to the point from
       * which a stripe could make the NEXT frame late.  Nothing when no
       * upscaler is at work, or when the frame used its time itself.
       * Neither the upscalers' help (it writes the texture not on screen)
       * nor the scout touches the frame just presented. */
      uint64_t spent = plat_time_us() - g_app_frame_t0;
      /* ...and before that, to the wide view's scout (gpsp/wide.h): the
       * second machine looks a second ahead of the player's, a few of its
       * frames in each of ours, when the wide view asks and nothing else
       * has that machine. */
      const unsigned scout_until = SCOUT_UNTIL_US;
      if (g_wide_mode == WIDE_AUTO && spent < scout_until && !g_ff.uncapped)
      {
#ifdef VITA
         fe_gbadual_scout_tick((unsigned)(scout_until - spent), plat_time_us,
                               g_app_keys);
#else
         /* (a twin's clock stands still while it computes: a fixed share) */
         fe_gbadual_scout_tick(0, NULL, g_app_keys);
#endif
         spent = plat_time_us() - g_app_frame_t0;
      }
      /* (not with a drawing thread: the upscalers are its work then) */
      if (spent < HELP_UNTIL_US && !ho_threaded())
         upscale_help((unsigned)(HELP_UNTIL_US - spent));
      pace_frame();
   }
}

/* The session as the menus draw it: the network's view, the local link's
 * word on top (its error), and main_vita.c's own refusals. */
static void link_view_set(void)
{
   ui_link_view v;
   const char *err;

   memset(&v, 0, sizeof(v));
   v.conn = g_pcfg.net_conn;
   v.rtt_ms = -1;
   v.signal_pct = -1;
   link_ui_view(&v);
   if (g_view_err_part != ERR_NET)
      v.error = NULL;
   err = v.error;
   link_local_ui_view(&v);
   if (g_view_err_part != ERR_LOCAL)
      v.error = err;
   if (v.state == UI_LINK_OFF && (!v.error || !v.error[0]))
      v.error = g_view_error;
   ui_set_link(&v);
}

/* A tap on the screen while the menu is closed: 1 once, with the native
 * (960x544) point, when a finger that came down has gone up again within a
 * third of a second without wandering.  Nothing when config.ini says
 * touch = 0 (the UI's switch for a panel that misbehaves). */
/* A deliberate press of a finger, not only a flick of one: up to 0.6 s on
 * the glass, rolling up to 5 mm (the first limits, 0.33 s and 3.5 mm, were a
 * practised tap's; the owner's first taps on a console opened nothing). */
#define TAP_FRAMES 36
#define TAP_SLOP   48

static int touch_tap(int *nx, int *ny)
{
   pc_touch t;

   if (!g_pcfg.touch)
      return 0;
   pspcompat_touch(&t);
   if (g_tap.wait)
   {
      g_tap.wait = t.down;
      g_tap.down = 0;
      return 0;
   }
   if (t.down)
   {
      if (!g_tap.down)
      {
         g_tap.down = 1;
         g_tap.moved = 0;
         g_tap.frames = 0;
         g_tap.x = t.nx;
         g_tap.y = t.ny;
      }
      else
      {
         g_tap.frames++;
         if (abs(t.nx - g_tap.x) > TAP_SLOP || abs(t.ny - g_tap.y) > TAP_SLOP)
            g_tap.moved = 1;
      }
      return 0;
   }
   if (!g_tap.down)
      return 0;
   g_tap.down = 0;
   if (g_tap.moved || g_tap.frames > TAP_FRAMES)
   {
      /* In the log: "the menu does not open" has to be told apart from a
       * panel that reports nothing (a touch that is not a tap is rare). */
      fe_evt("touch_not_tap x=%d y=%d frames=%d moved=%d", g_tap.x, g_tap.y,
             g_tap.frames, g_tap.moved);
      return 0;
   }
   *nx = g_tap.x;
   *ny = g_tap.y;
   return 1;
}

/* One iteration with the in-game menu open: the core is paused, the link
 * keeps being served, the UI draws and says what to do. */
static void menu_frame(unsigned pad)
{
   ui_action act;

   link_view_set();
   act = ui_frame(pad, link_locks_states(), link_session_info());
   g_app_drew = 1;
   menu_action(act);
   /* The chips are the game's: over a menu they would sit on its header
    * and its footer (which carry the session themselves: HOSTING / LINKED).
    * Toasts still show. */
   osd_chip_session(NULL);
   osd_chip_ff(NULL);
   osd_chip_fps(NULL);
   frame_present(1);
   osd_chips_restore();
}

/* The pause overlay (its shortcut) and the wake overlay (after a suspend)
 * are one screen: the frozen frame with a plate over it, modal, "Continue"
 * or "Quit to game list". */
static void wake_overlay(void)
{
   int choice;

   app_snapshot_take();
   choice = ui_wake_menu(g_snap_have ? g_snap : NULL, (int)g_snap_w,
                         (int)g_snap_h, base_name(g_game.rom_path));
   g_wake_menu = 0;                /* also one asked for while it was up */
   fe_evt("wake_menu choice=%s", choice ? "game_list" : "continue");
   if (choice)
      g_quit = QUIT_GAMELIST;
   g_prev_pad = pad_now();   /* the button that chose is not the game's */
   g_pad_block = g_prev_pad;
   g_tap.wait = 1;
   g_fps_t0 = 0;
   audio_flush();
   app_pace_reset();
}

/* Player 2's menu chord (a second controller's Start + Select, held). */
static unsigned g_chord2_frames;
static uint64_t g_chord2_t0;

static void game_loop(void)
{
   upscale_gov_reset();            /* a new game starts at the full factor */
   g_join_frames = 0;
   while (g_running && g_quit == QUIT_NONE)
   {
      unsigned pad, pad_new, fired, frames;
      int session, local, runs, i, rs_side, rs_flick, rw_want, tx = 0, ty = 0, tapped;
      int steady_on = 0;
      uint32_t caught_now = 0;
      uint64_t t_drawn = 0;
      plat_pad pp;
      const char *rw_note;

      g_app_frame_t0 = plat_time_us();
      g_app_drew = 0;
      g_catchup_ok = 0;           /* (set again where the core runs) */
      window_begin();
      power_service();
      ra_pump();
      resume_tick(play_tick());
      {
         /* A battery save that did not reach the card: say so while the
          * player can still do something about it (free space, save again
          * later), not in a log nobody reads. */
         static unsigned save_fails_seen;
         static uint64_t save_fail_told_us;
         unsigned fails = fe_host_save_failures();
         if (fails != save_fails_seen &&
             (!save_fail_told_us ||
              plat_time_us() - save_fail_told_us >= 30000000u))
         {
            /* (once, then at most every 30 s while writes keep failing) */
            save_fails_seen = fails;
            save_fail_told_us = plat_time_us() ? plat_time_us() : 1;
            fe_evt("save_failed_shown count=%u", fails);
            {
               char line[128];
               toast_now("%s", ds_failed_line(tr("app.save"), g_game.save_path, line,
                                              sizeof(line)));
            }
         }
      }

      {
         static unsigned g_stick_state;
         memset(&pp, 0, sizeof(pp));
         pp.lx = pp.ly = pp.rx = pp.ry = 128;
         plat_pad_read(&pp);
         pad = pad_now();
         if (g_pcfg.stick != CTL_STICK_MOVE)
         {
            int dx = (int)pp.lx - 128, dy = (int)pp.ly - 128;
            unsigned sb = 0;
            if (dx < -PSPCOMPAT_STICK_DEADZONE) sb |= PSP_CTRL_LEFT;
            if (dx >  PSPCOMPAT_STICK_DEADZONE) sb |= PSP_CTRL_RIGHT;
            if (dy < -PSPCOMPAT_STICK_DEADZONE) sb |= PSP_CTRL_UP;
            if (dy >  PSPCOMPAT_STICK_DEADZONE) sb |= PSP_CTRL_DOWN;
            pad &= ~(sb & ~pp.buttons);
            if (g_pcfg.stick == CTL_STICK_CUSTOM)
               pad |= ctl_stick_bits(CTL_STICK_CUSTOM, pp.lx, pp.ly,
                                     &g_stick_state);
         }
      }
      pad_new = pad & ~g_prev_pad;
      g_prev_pad = pad;
      g_app_pad = pad;
      /* Every remappable shortcut, evaluated once from this frame's pad
       * (psp/ctl_map.c); the context gates stay at each use below. */
      fired = ctl_shortcuts(&g_pcfg.controls, pad, pad_new);
      g_pad_block &= pad;
      g_pad_block |= chord_took(fired, pad);
      {
         unsigned gpad = chord_guard(pad & ~g_pad_block, pad);
         g_app_keys = ctl_game_mask(&g_pcfg.controls, gpad);
         if (g_game_console == FE_CONSOLE_WSWAN)
         {
            /* The WonderSwan's buttons are the Vita's own physical face layout
             * (pspcompat_pad_raw avoids Asian Circle/Cross menu swap).  Held
             * sideways its A and B are Circle and Cross (Triangle and Square
             * stay Rewind and Fast-forward); upright the four face buttons are
             * its second cross, the game's: those shortcuts give way to it
             * there (the right stick still fast-forwards). */
            unsigned wb = 0;
            if (!ui_active())
            {
               unsigned raw = pspcompat_pad_raw();
               unsigned raw_mask = ~g_pad_block;
               if (ab_circle())
               {
                  unsigned fb = g_pad_block & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE);
                  if (fb && fb != (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE))
                     raw_mask ^= PSP_CTRL_CROSS | PSP_CTRL_CIRCLE;
               }
               wb = ws_buttons((gpad & ~(PSP_CTRL_CROSS | PSP_CTRL_CIRCLE)) |
                               (raw & raw_mask & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE)) |
                               ws_rear_keys(gpad));
            }
            if (wscore_showing() == WSCORE_SHOW_HORIZONTAL)
               wb &= ~(WSCORE_SQUARE | WSCORE_TRIANGLE);
            else
               fired &= ~(CTL_FIRE_FF_HELD | CTL_FIRE_FF_PRESS | CTL_FIRE_REWIND);
            wscore_set_buttons(wb);
         }
      }

      /* The right stick is no control of a Game Boy: pulled down it is
       * the "button" of a cheat cartridge (the few codes that act only
       * while it is held; cheats_vita.h), flicked sideways it switches
       * which machine of the local link the pad drives. */
      if (g_sw.pad_trace > 0)
      {
         static unsigned raw_was = ~0u, pad_was = ~0u;
         if (pp.buttons != raw_was || pad != pad_was)
         {
            g_sw.pad_trace--;
            fe_evt("pad_trace frame=%u raw=%08x pad=%08x keys=%04x ui=%d",
                   fe_host_frame_count(), pp.buttons, pad, g_app_keys,
                   ui_active());
            raw_was = pp.buttons;
            pad_was = pad;
         }
      }
      sensor_frame(&pp);
      gbcam_frame();
      gbprint_frame();
      if (sensor_owns_stick())
         pp.rx = pp.ry = 128;   /* the stick is the sensor's: no gestures */
      rs_side = pp.rx < 128 - RSTICK_PUSH || pp.rx > 128 + RSTICK_PUSH;
      rs_flick = rs_side && !g_rs_side && !ui_active();
      g_rs_side = rs_side;
      /* ...and held to the left it rewinds (or right fast-forwards) when
       * Settings > Controls says so, once it has been there a tenth of a
       * second (a thumb that brushes the stick does not undo a jump). */
      g_rs_left = pp.rx < 128 - RSTICK_PUSH ? g_rs_left + 1 : 0;
      g_rs_right = pp.rx > 128 + RSTICK_PUSH ? g_rs_right + 1 : 0;
      if (g_pcfg.stick_rewind && g_rs_right >= RSTICK_REWIND_HOLD)
         fired |= FIRE_FF_STICK;
      /* (the stick rewinds/FFs only when Settings > Controls says so) */
      rw_want = (fired & CTL_FIRE_REWIND) ||
                (g_pcfg.stick_rewind && g_rs_left >= RSTICK_REWIND_HOLD);
      if (rw_want)               /* its chord contains fast forward's */
      {
         fired &= ~(CTL_FIRE_FF_HELD | CTL_FIRE_FF_PRESS | FIRE_FF_STICK);
         g_ff.toggled = 0;
      }
      if ((pp.ry > 128 + RSTICK_PUSH) != g_cheat_btn)
      {
         g_cheat_btn = !g_cheat_btn;
         cheats_button(g_cheat_btn);
      }

      /* ---- the two link layers (app_vita.h has the order) ----------------- */
      app_wide_apply();           /* the pair may have ended by itself */
      local = link_local_active();
      if (local)
      {
         /* The partner's machine has a pad of its own where a second
          * controller exists (plat.h: which port); else local_vita.c
          * switches the one pad between the two machines, and takes it
          * from the player's (g_app_keys) while it drives the partner's. */
         plat_pad p2;
         int have2, real2;
         uint32_t keys2;
         memset(&p2, 0, sizeof(p2));
         have2 = real2 = plat_pad_read2(&p2);
         keys2 = have2 ? ctl_game_mask(&g_pcfg.controls,
                                                pad_psp_bits(&p2)) : 0;
         /* No controller, but player 2 is asked to play on the glass. */
         if (!have2 && link_local_touch_keys(&keys2))
            have2 = 1;
         /* The second controller's own menu chord: either player can open
          * the menu.  Its Start and Select are held back from the game once
          * the chord is down, and neither player's buttons reach a game
          * until they are let go. */
         if (real2 && !ui_active() &&
             (p2.buttons & (PSP_CTRL_START | PSP_CTRL_SELECT)) ==
                (PSP_CTRL_START | PSP_CTRL_SELECT))
         {
            if (!g_chord2_frames)
               g_chord2_t0 = g_app_frame_t0;
            if (++g_chord2_frames >= MENU_CHORD_FRAMES ||
                g_app_frame_t0 - g_chord2_t0 >= MENU_CHORD_US)
            {
               g_chord2_frames = 0;
               link_local_block_held();
               menu_open("chord2");
               continue;
            }
         }
         else
            g_chord2_frames = 0;
         /* (with two pads too: the view is then whose sound is heard and
          * which picture is the large one) */
         if (rs_flick)
            link_local_next_view();
         link_local_pads(g_app_keys, keys2, have2);
      }
      link_frame();
      if (g_join_pending && ++g_join_frames >= 20 && g_quit == QUIT_NONE)
      {
         /* The game for a room is up and has drawn its first frames: now
          * join (the room is still *ui_join_target()) */
         g_join_pending = 0;
         fe_evt("online_join_pending go frames=%u", g_join_frames);
         link_action(0);
      }
      link_local_frame();
      session = link_session_up();
      if (g_quit != QUIT_NONE)
         break;                  /* app_quit_game from inside a link layer */
      boot_guard_tick(plat_time_us());   /* 20 s of play: the start worked */
      {
         /* Smooth hand-over: as set (or vita.ini's override), never in a
          * link of either kind nor the bench pair (lockstepped machines
          * draw where they run) */
         const int want = (g_sw.handoff >= 0 ? g_sw.handoff != 0
                                             : g_pcfg.smooth_handoff) &&
                          !boot_guard_safe() &&
                          !session && !local && !g_sw.link_bench &&
                          !link_owns_picture() && !g_ho_fell_back;
         if (ho_running() && want != g_ho_want)
         {
            ho_set_enabled(want);
            fe_evt("handoff_enabled on=%d session=%d local=%d", want,
                   session, local);
            g_ho_want = want;
         }
      }

      /* Turbo: one step per pad sample, for the frame about to run.  Off
       * in a link (both consoles must get the same buttons from the same
       * presses; upstream turns it off there too), in the menu and while
       * rewinding; a Hold button still down starts afresh afterwards. */
      /* Mystery Gift: the phone's parcel and the cart, every turn (the
       * menu may be open on its page); the shortcut (Controls > Mystery
       * Gift, SELECT+DOWN) toggles it when no other button is held, and
       * its buttons reach neither the game nor another shortcut until they
       * are let go (psp/mgift_shortcut.h's rule). */
      mgift_vita_frame();
      {
         static unsigned mg_consumed;
         unsigned chord = g_pcfg.controls.bind[CTL_SC_MGIFT];
         unsigned conflicts = 0xF3F9u & ~chord;
         if (mg_consumed)
         {
            if (!(pad & mg_consumed))
               mg_consumed = 0;
            else
               g_app_keys &= ~ctl_game_mask(&g_pcfg.controls, mg_consumed);
         }
         else if (chord && !ui_active() && g_game_console == FE_CONSOLE_GBA &&
                  (pad & chord) == chord && !(pad & conflicts))
         {
            mg_consumed = chord;
            g_pad_block |= chord;
            g_app_keys &= ~ctl_game_mask(&g_pcfg.controls, chord);
            if (mgift_vita_active())
               mgift_vita_stop(0);
            else
               mgift_vita_start();
         }
      }
      if (ui_active() || rw_want)
         ctl_turbo_stop(&g_turbo);
      else if (g_turbo.live || ctl_turbo_bound(&g_pcfg.controls))
         ctl_turbo_pad(&g_pcfg.controls, &g_turbo, pad & ~g_pad_block,
                       pad_new & ~g_pad_block, fe_host_frame_count(),
                       !session && !local);

      /* ---- the in-game menu ---------------------------------------------- */
      /* With two controllers either one drives the menu (and its pages). */
      pspcompat_pad2_menu(ui_active() && local);
      if (ui_active())
      {
         g_menu_was_open = 1;
         /* the corners are the game's, and Button mapping's while it waits
          * for a button: to the rest of the menu a finger on the back is not
          * a press (its "any button" notes would close under a grip) */
         menu_frame(ui_capturing() ? pad : pad & ~CTL_REAR_ALL);
         if (plat_quit_requested())
            g_running = 0;
         continue;
      }
      if (g_menu_was_open)
      {
         /* It closed (Resume, a loaded state, O on the top page). */
         g_menu_was_open = 0;
         g_pad_block = pad;
         g_app_keys = 0;
         if (link_local_active())
            link_local_block_held();   /* ...player 2's too */
         g_tap.wait = 1;         /* nor is the finger that closed it a tap */
         g_fps_t0 = 0;           /* the time in the menu is not a frame rate */
         rewind_configure(g_pcfg.rewind, g_pcfg.rewind_mb);   /* Settings */
         ab_apply();             /* ...and A and B, if Button mapping moved them */
         cheats_flush();
         audio_flush();          /* the sound stopped with the game */
         app_pace_reset();
         fe_evt("menu_closed frame=%u", fe_host_frame_count());
         /* a safe point for a change of look; Settings may have set a row
          * by hand (ui_host_look_changed told the governor) */
         look_safe_point(LOOK_AT_MENU);
         if (look_generation() != g_lk.gen)
            app_look_apply("menu");
      }
      {
         /* START and SELECT going down or up, in the log (a person's
          * presses: a few lines a minute). */
         static unsigned ss_was;
         unsigned ss = pad & (PSP_CTRL_START | PSP_CTRL_SELECT);
         if (ss != ss_was)
            fe_evt("pad_menu_keys pad=%04x was=%x", pad, ss_was);
         ss_was = ss;
      }
      if ((pad & (PSP_CTRL_START | PSP_CTRL_SELECT)) ==
          (PSP_CTRL_START | PSP_CTRL_SELECT))
      {
         /* A quarter of a second by the frame count, or by the clock when
          * frames are slow (two machines at 26 a second made it a second's
          * hold on a console). */
         if (!g_chord_frames)
            g_chord_t0 = g_app_frame_t0;
         if (++g_chord_frames >= MENU_CHORD_FRAMES ||
             g_app_frame_t0 - g_chord_t0 >= MENU_CHORD_US)
         {
            menu_open("chord");
            continue;            /* its first frame is the next iteration */
         }
      }
      else
      {
         /* Let go too soon: said in the log, so a report of "the menu does
          * not open" can be told from a chord that never reached us. */
         if (g_chord_frames)
            fe_evt("menu_chord_short frames=%u", g_chord_frames);
         g_chord_frames = 0;
      }

      /* ---- the finger ------------------------------------------------------ */
      tapped = touch_tap(&tx, &ty);
      if (g_game_console == FE_CONSOLE_NES && zapper_active() != g_zap_told)
      {
         g_zap_told = zapper_active();
         fe_evt("zapper active=%d", g_zap_told);
      }
      if (zapper_active())
      {
         zapper_frame();               /* the screen is the gun's */
         tapped = 0;
      }
      if (tapped)
      {
         vid_rect_t r;
         if (g_sgb_shown)
            vid_picture_rect(256, 224, &r);    /* the border is the picture */
         else
            vid_picture_rect(g_show.w, g_show.h, &r);
         if (local)
         {
            /* The other machine's picture: the pad drives that one now.
             * The one already in hand: the menu, as with one game (found on
             * a console: with taps taken for switching there was no way to
             * the menu but the chord). */
            if (link_local_tap(tx, ty) == 2 && g_sw.touch_menu && g_pcfg.tap_menu && !(pad & ~CTL_REAR_ALL))
            {
               menu_open("touch");
               continue;
            }
         }
         else if (g_sw.touch_menu && g_pcfg.tap_menu && !(pad & ~CTL_REAR_ALL) && !link_net_busy() && g_last.pix)
         {
            /* A tap on the screen opens the menu, which is the touch
             * screen's from there on.  Conservative: a short still tap, no
             * button held (a thumb that brushes the glass in the middle of
             * play is not one), and never while the network is in use.
             * ANYWHERE on the screen since 1.4: it had to be on the picture,
             * and a Game Boy picture at a whole-number size leaves most of
             * the glass beside it ("touching the screen for settings doesn't
             * work on GB/GBC"); a turned WonderSwan picture likewise. */
            fe_evt("tap_menu x=%d y=%d on_picture=%d console=%d", tx, ty,
                   tx >= r.x && tx < r.x + r.w && ty >= r.y && ty < r.y + r.h,
                   g_game_console);
            menu_open("touch");
            continue;
         }
         else if (!local)
            fe_evt("tap_ignored x=%d y=%d pad=%04x busy=%d frame=%d "
                   "rect=%d,%d,%d,%d touch_menu=%d", tx, ty, pad,
                   link_net_busy(), g_last.pix != NULL, r.x, r.y, r.w, r.h,
                   g_sw.touch_menu);
      }

      /* ---- shortcuts ------------------------------------------------------- */
      if ((fired & CTL_FIRE_SHOT) && !ui_capturing())
         g_shot_pending = 1;
      if (fired & CTL_FIRE_PAUSE)
      {
         if (session)
            toast_now(tr("toast.pause_is_off_during_a_link"));
         else
            g_wake_menu = 1;
      }
      /* Quick save / quick load: slot 1, the menu has all five. */
      if (fired & CTL_FIRE_SAVE)
      {
         if (link_locks_states())
            toast_now(tr("toast.cannot_save_a_state_during_a"));
         else
         {
            int src = state_save_slot(1);
            toast_now(src == 0 ? tr("toast.state_saved") : src == -3 ? tr("toast.slot_1_is_locked")
                                                           : tr("toast.save_failed"));
         }
      }
      else if (fired & CTL_FIRE_LOAD)
      {
         if (link_locks_states())
            toast_now(tr("toast.cannot_load_a_state_during_a"));
         else if (ra_hardcore_active())
         {
            fe_evt("hardcore_refused what=state_load via=chord");
            toast_now(tr("toast.hardcore_mode_states_cannot_be_loaded"));
         }
         else
         {
            int lrc = state_load_slot(1, "chord");
            toast_now(lrc == 0 ? tr("toast.state_loaded")
                      : fe_host_state_other_core_take()
                          ? tr("toast.this_state_is_from_the_other_gb_core")
                          : tr("toast.no_saved_state"));
         }
      }
      /* A state picked on the game list's shelf: once, as soon as the core
       * has run a frame. */
      /* ...but not while RetroAchievements is still finding out whether
       * Hardcore applies to this game (ra_vita.h): a game it turns out not
       * to know is not refused.  Twenty seconds at most. */
      if (g_autoload_slot && fe_host_frame_count() >= 1 &&
          (!ra_hardcore_pending() || fe_host_frame_count() >= 60 * 20))
      {
         int slot = g_autoload_slot;
         g_autoload_slot = 0;
         if (ra_hardcore_active())
         {
            fe_evt("hardcore_refused what=state_load via=%s",
                   slot == PSP_STATE_RESUME ? "continue" : "shelf");
            toast_now(tr("toast.hardcore_mode_starting_from_the_save"));
         }
         else if (slot == PSP_STATE_RESUME)
         {
            /* Continue: where the game was left (resume_take) -- unless a
             * patch was put beside the game since: that moment is of the
             * game without it. */
            struct stat rs, ps;
            char pt[APP_PATH_CAP + 8], had[200];
            FILE *pf;
            int known = 0;
            had[0] = 0;
            if (path_fmt(pt, sizeof(pt), "%s.pt", g_res.path) == 0 &&
                (pf = fopen(pt, "rb")) != NULL)
            {
               size_t k = fread(had, 1, sizeof(had) - 1, pf);
               had[k] = 0;
               fclose(pf);
               known = 1;
            }
            if (known && strcmp(had, g_patch_key[0] ? g_patch_key : "-\n"))
            {
               fe_evt("state_load via=continue refused=patch_changed");
               toast_now(tr("toast.the_patch_changed_starting_from_the"));
            }
            else if (!known && g_game.patched && stat(g_res.path, &rs) == 0 &&
                stat(g_game.boot_path, &ps) == 0 && rs.st_mtime < ps.st_mtime)
            {
               fe_evt("state_load via=continue refused=patched_since");
               toast_now(tr("toast.patched_since_it_was_left_starting"));
            }
            else if (state_load_path(sidecar_read_path(g_res.path,
                        g_game.legacy_state_path, g_game.state_path, pt,
                        sizeof(pt)), "continue") != 0)
               toast_now(fe_host_state_other_core_take()
                         ? tr("toast.that_state_is_from_the_other_gb_core_starting")
                         : tr("toast.could_not_continue_starting_from_the"));
         }
         else if (state_load_slot((unsigned)slot, "shelf") != 0)
         {
            if (fe_host_state_other_core_take())
               toast_now(tr("toast.this_state_is_from_the_other_gb_core"));
            else
               toast_now(tr("toast.could_not_load_state"), slot);
         }
      }
      /* Not on the press that asked for the pause screen: with the default
       * bindings (TRIANGLE, and SELECT+TRIANGLE) that press is both, and a
       * player who pauses does not mean to change the picture.  (The PSP
       * does both, for the sake of its 3.0 behaviour.) */
      if ((fired & CTL_FIRE_VIDEO) && !(fired & CTL_FIRE_PAUSE))
      {
         const char *name = vid_cycle_preset();
         g_pcfg.scale  = vid_scale_mode();
         /* (with an explicit Image quality the preset changes the size
          * only, and the requested filter stays saved for Auto) */
         if (g_pcfg.quality == PCFG_QUALITY_AUTO)
            g_pcfg.filter = vid_filter();
         pcfg_display_save();    /* this console's profile only */
         fe_evt("video_mode scale=%s filter=%s", vid_scale_name(g_pcfg.scale),
                vid_filter_name(vid_filter()));
         toast_now(tr("toast.video"), name);
      }
      /* (not `local`: the local link fast-forwards both of its machines) */
      ff_frame(fired, session, 0);

      /* ---- pause / wake: modal, over the frozen frame ---------------------- */
      if (g_wake_menu)
      {
         wake_overlay();
         continue;
      }
      fps_chip_frame();

      /* ---- rewind (rewind_vita.h): while its control is held the game runs
       * backwards -- the step's own frame is run and drawn in there -- and
       * continues from the frame on screen when it is let go.  Not in a
       * link of either kind, nor in the bench pair: a state is one machine. */
      {
         /* Hardcore (ra_vita.h): no going back.  Said once per hold. */
         static int hc_told;
         if (rw_want && !local && ra_hardcore_active())
         {
            if (!hc_told)
            {
               hc_told = 1;
               fe_evt("hardcore_refused what=rewind");
               toast_now(tr("toast.hardcore_mode_rewind_is_off"));
            }
            rw_want = 0;
         }
         else if (!rw_want)
            hc_told = 0;
      }
      /* rewinding: no picture waits, the newest is shown */
      ho_set_force_drop(g_ff.on || rw_want || rewind_active());
      i = rewind_frame(rw_want && !local, session || local ||
                       link_locks_states() || g_sw.link_bench);
      if ((rw_note = rewind_notice()) != NULL)
         toast_now("%s", tr(rw_note));
      if (i)
      {
         ho_discard();           /* what was in flight is of the other way */
         ra_state_loaded();      /* the frames ahead are run again */
         g_pad_block = pad;      /* its buttons are not the game's afterwards */
         g_fps_t0 = 0;
         if (plat_quit_requested())
            g_running = 0;
         frame_present(1);
         continue;
      }

      /* ---- where the GBA's picture is drawn (render_thread.h): on another
       * core, unless a link has two machines to keep in step */
      rt_frame_begin(g_game.console == FE_CONSOLE_GBA && !session && !local &&
                     !g_sw.link_bench && !link_owns_picture()
                     ? g_sw.render_thread : RT_OFF);

      /* ---- catching up: the frames the last one fell behind by, not drawn */
      g_caught_us_frame = 0;
      g_catchup_ok = g_pcfg.full_speed && !g_ff.on && !session && !local &&
                     !g_sw.link_bench && !link_owns_picture();
      /* The smoothing governor (upscale_gov_*) stays off: busy moments
       * skip drawing a frame, they never lower the smoothing chosen. */
      upscale_gov_enable(0);
      if (g_catchup && g_catchup_ok)
      {
         const unsigned n = g_catchup < CATCHUP_PER_FRAME ? g_catchup
                                                          : CATCHUP_PER_FRAME;
         const uint64_t t0 = plat_time_us();
         unsigned k;
         for (k = 0; k < n; k++)
         {
            fe_host_skip_override(1);
            g_blit_suppress = 1;
            fe_host_run_frame();
            ra_frame(0);
            rewind_capture();
            plat_frame_ran();
            audio_frame();
         }
         fe_host_skip_override(-1);
         g_blit_suppress = 0;
         /* their refreshes are paid for */
         if (g_sw.pace_mode == PACE_VSYNC)
            g_app_vc_target += n;
         else
            g_next_ns += (uint64_t)n * g_frame_ns;
         g_caught += n;
         caught_now = n;
         g_caught_us_frame = (unsigned)(plat_time_us() - t0);
         g_caught_us += g_caught_us_frame;
      }
      g_catchup = 0;

      /* ---- run the core ------------------------------------------------------ */
      runs = g_ff.mult ? g_ff.mult : 1;
      /* Steady pacing in its half mode: two frames, the second drawn, on
       * two refreshes (below) -- the game's speed exactly, an even cadence */
      steady_on = !g_ff.on && !session && !local && !g_sw.link_bench &&
                  !link_owns_picture() && steady_half();
      if (steady_on)
      {
         runs = 2;
         g_steady_half_passes++;
      }
      ho_set_pace(steady_on);
      for (i = 0; i < runs; i++)
      {
         uint32_t emu_t0 = 0;
         int ahead_run = 0;
         if (i == runs - 1)
            g_ho_t0 = t_drawn = plat_time_us();
         g_blit_suppress = (i != runs - 1);
         /* 3x: the two frames before the one shown are not drawn at all
          * (they were drawn and thrown away: the picture's whole cost) */
         if (g_blit_suppress)
            fe_host_skip_override(1);
         /* Quick response: a drawn frame at normal speed is run ahead (ahead_glue.h) */
         if (runs == 1 && ahead_mode() != AHEAD_MODE_OFF)
         {
            ahead_run = ahead_decide(app_ahead_blocked(session, local, steady_on, rw_want || rewind_active()));
            fe_host_ahead_set(ahead_run);
            emu_t0 = (uint32_t)plat_time_us();
         }
         fe_host_run_frame();    /* -> sink_video, sink_audio */
         if (runs == 1 && ahead_mode() != AHEAD_MODE_OFF)
         {
            fe_host_ahead_set(0);
            if (!app_ahead_blocked(session, local, steady_on, rw_want || rewind_active()))
               ahead_cost((uint32_t)plat_time_us() - emu_t0, ahead_run);
         }
         if (g_game_console == FE_CONSOLE_WSWAN)
            ws_layout_hint();
         ra_frame(session || local || g_sw.link_bench);
         if (g_blit_suppress)
            fe_host_skip_override(-1);
         rewind_capture();
         plat_frame_ran();
         /* A game being played keeps the console awake.  The menus and
          * the game list do not: left alone there it dims and sleeps, as
          * the owner set it to. */
         plat_power_tick();
         /* Once per refresh: with its sound kept, fast forward sends one
          * refresh of sound per batch (ff_audio_push). */
         if (!g_ff.on || (ff_heard() && i == runs - 1))
            audio_frame();
      }
      g_blit_suppress = 0;
      /* every frame of the pass, drawn or not (the mailbox's game clock) */
      ho_note_emulated((uint32_t)runs + caught_now);
      frames = fe_host_frame_count();
      /* The preview keeps the game as it is played: not fast forward, not
       * a link of either kind (their timing is not to be touched), not the
       * LINKING screen. */
      if (!g_ff.on && !session && !local && !g_sw.link_bench &&
          !link_owns_picture())
         clip_frame(g_last.pix, g_last.w, g_last.h, g_last.pitch,
                    g_game_keys);
      else if (session || local)
         clip_game_end();     /* a link: its memory back, no preview */

      /* The LINKING screen covers the game while a session is set up. */
      if (link_draw())
         g_app_drew = 1;
      /* A battery save made during fast forward must not wait for it to end
       * to reach the card: the writer runs below this thread. */
      (void)fe_host_sram_ff_nudge(g_ff.on);
      {
         unsigned faults = fe_host_guest_faults();
         if (faults != g_faults_seen)
         {
            /* The core reset the game after a jump into nothing. */
            g_faults_seen = faults;
            cheats_apply();
            ra_game_reset();
            toast_now(tr("toast.emulation_fault_game_was_reset"));
         }
      }
      keys_script_frame(fe_host_frame_count());
      if (!session && !local && !g_sw.link_bench)
         cpuclk_tick();          /* (once; not while a link is running) */
      if (g_shot_pending)
      {
         g_shot_pending = 0;
         screenshot_write();
      }
      clip_export_service();     /* a clip saved while the game ran */

      window_note((uint32_t)(plat_time_us() - g_app_frame_t0));
      {
         /* once a second: the vcount misses and the GXM census (the
          * self-check), then the hand-over's own census (gate: census);
          * vc_miss = refreshes that showed no new picture this second --
          * "locked 60" on a console whatever the emulated fps */
         char hl[320];
         ho_second_tick();
         if (ahead_census_line(hl, sizeof(hl)))
         {
            unsigned af, ax;
            fe_host_ahead_stat(&af, &ax);
            fe_evt("%s failed=%u", hl, ax);
         }
         if (ho_census_line(hl, sizeof(hl)))
         {
            uint64_t dsum, ssum;
            uint32_t dn, sn;
            ho_draw_stats(&dsum, &dn);
            ho_swap_stats(&ssum, &sn);
            fe_evt("%s guard_waits=%u vc_miss=%u vc_presents=%u draw_work_us=%llu "
                   "present_wait_us=%llu pictures=%u", hl, ho_guard_waits(),
                   g_vc_last_vm, g_vc_last_vp, (unsigned long long)dsum,
                   (unsigned long long)ssum, dn);
         }
      }
      if (ho_active() && ahead_mode() != AHEAD_MODE_OFF)
      {
         /* Quick response also hears the drawing thread: with xBRZ saturating it the emulating thread's cost alone looks fine
          * (ahead_glue.h ahead_picture).  The interval is taken every pass; fast forward and rewind drop pictures on purpose. */
         uint32_t pdraw, pmiss;
         ho_picture_pass(&pdraw, &pmiss);
         if (!g_ff.on && !session && !local && !g_sw.link_bench && !ui_active() && !rewind_active())
            ahead_picture(pdraw, pmiss);
      }
      else
         ho_picture_rebase();     /* not taken now (Off, no hand-over): the next interval starts from here, not from the last time */
      if (!g_ff.on && !session && !local && !g_sw.link_bench && !ui_active())
      {
         int changed = 0, half = 0;
         uint32_t cost;
         if (ho_active())
         {
            /* hand-over: the cost of each picture the drawing thread
             * finished, the larger of the two threads' work for it */
            int ch;
            while (ho_poll_cost(&cost))
            {
               ch = 0;
               half = steady_add(cost, &ch);
               changed |= ch;
            }
         }
         else
            half = steady_add((uint32_t)(plat_time_us() - t_drawn), &changed);
         if (changed)
            fe_evt("steady mode=%s frame=%u", half ? "half" : "full", fe_host_frame_count());
      }
      /* the look governor: this pass's drawn frame, once a second a verdict */
      app_look_pass((uint32_t)(plat_time_us() - t_drawn),
                    !g_ff.on && !session && !local && !g_sw.link_bench &&
                    !ui_active() && !rewind_active() && !link_owns_picture());
      if (steady_on)
      {
         /* the frame shown stands for two refreshes */
         if (g_sw.pace_mode == PACE_VSYNC)
            g_app_vc_target++;
         else
            g_next_ns += g_frame_ns;
      }
      {
         /* A frame is bad when its own work (the catch-up frames it ran
          * for an earlier one left out) took more than 16 ms of the 16.7,
          * or the display was missed (pace_frame's `late`, last frame's),
          * or the smoothing missed a picture (upscale_gov_miss). */
         static unsigned late_seen;
         const uint64_t own = plat_time_us() - g_app_frame_t0;
         const int over = own > g_caught_us_frame + GOV_WORK_US ||
                          g_pace_late != late_seen;
         int mv;
         late_seen = g_pace_late;
         mv = upscale_gov_frame(over);
         if (mv)
            fe_evt("smooth_gov step=%s level=%d", mv < 0 ? "down" : "up",
                   upscale_gov_level());
      }
      if (plat_quit_requested() ||
          (g_sw.autoexit_frames && frames >= g_sw.autoexit_frames))
         g_running = 0;
      frame_present(!g_ff.uncapped);
   }
}

/* ---- main ------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
   pspcompat_io_mark_owner();
   static char rom_path[APP_PATH_CAP];
   char path[APP_PATH_CAP];
   int first = 1, games = 0;

   if (plat_init(argc, argv) != 0)
      plat_exit(1);
   if (roots_init() != 0)
   {
      plat_console("GBAdhoc: the data folder's path is not usable\n");
      plat_exit(1);
   }

   bubble_dry_run();
   path_fmt(path, sizeof(path), "%s/log/gbadhoc.log", g_app_root);
   if (fe_evt_init_rotating(path, 0, 2u * 1024u * 1024u, 3) != 0)
      plat_console("GBAdhoc: cannot open the log file\n");
   fe_evt_set_clock(evt_clock);
   fe_evt_set_buffered();
   fe_evt("diag_session revision=6 history=3 file_limit=2097152 tracking=local");
   fe_evt("boot app=GBAdhoc version=%s platform=vita root=%s", GBADHOC_VERSION,
          g_app_root);
   boot_guard_init(g_app_root);   /* settles what an earlier run left unfinished */
   /* vita.ini, read once: the switches, the extra folders and the link's
    * settings ask it for some fifty keys, each of which was an open, a scan
    * and a close of the file on the card. */
   {
      static fe_ini_doc vita_ini;
      char ini[APP_PATH_CAP];
      unsigned hits0 = fe_ini_doc_hits();
      int bound = path_fmt(ini, sizeof(ini), "%s/vita.ini", g_app_root) == 0 &&
                  fe_ini_doc_load(&vita_ini, ini) == 0 && vita_ini.ok;
      if (bound)
         fe_ini_doc_bind(&vita_ini, ini);
      read_switches();
      menu_log_start();
      rom_roots_init();
      fe_ini_doc_bind(NULL, NULL);
      g_vita_ini = bound ? &vita_ini : NULL;
      fe_evt("vita_ini bound=%d hits=%u", bound, fe_ini_doc_hits() - hits0);
   }
   fe_evt("switches pace_mode=%d drc=%d autoexit_frames=%u link_bench=%d "
          "io_thread=%d refresh_mhz=%u", g_sw.pace_mode, g_sw.drc,
          g_sw.autoexit_frames, g_sw.link_bench, g_sw.io_thread,
          plat_refresh_mhz());
   plat_memory_report();
   /* 500 MHz where the console allows it (444 otherwise), the PSVshell
    * profile, and the measured clock in the log. */
   cpuclk_boot(g_app_root, g_sw.cpu_fast);
   if (g_sw.xbrz_dist != SW_XBRZ_DIST_DEF)
      upscale_xbrz_dist(g_sw.xbrz_dist);
   if (g_sw.up_slide != 2)
      upscale_slide_mode(g_sw.up_slide);
   vid_set_tex_mem(g_sw.tex_mem);
   vid_set_gpu_time(g_sw.gpu_time);
   upscale_fade_drop(g_sw.fade_drop);
   /* The fourth CPU core (docs/FOURTH-CORE.md): probed once, here, before
    * any worker thread of the game exists; core4 = off in vita.ini skips it
    * and every thread stays where 1.3 had it. */
   {
      /* Settings > Gameplay > Fourth core (config.ini core4 = off) or the
       * test switch in vita.ini: either one keeps the 1.3 layout.  The row
       * applies from the next start (threads exist from here on). */
      char c4[16];
      const int cfg_off = g_app_config[0] &&
                          fe_ini_get(g_app_config, "core4", c4, sizeof(c4)) &&
                          (c4[0] == 'o' || c4[0] == 'O' || c4[0] == '0');
      core4_init(g_core4_off || cfg_off || boot_guard_core4_off());
   }
   plat_thread_watch("main", 0);
   if (g_sw.main_cpu >= 0)
      fe_evt("main_cpu core=%d rc=%d", g_sw.main_cpu,
             plat_thread_pin(g_sw.main_cpu));
   wide_selftest_set(g_sw.wide >= 0 && (g_sw.wide & 8));
   wide_set_profiles(!(g_sw.wide >= 0 && (g_sw.wide & 32)));
   fe_gbadual_scout_log(g_sw.wide >= 0 && (g_sw.wide & 16));
   app_wide_apply();
   fe_evt("switches2 up_bench=%d xbrz_dist=%d wide=%d vm_probe=%d pad_trace=%d "
          "keys_script=%d up_slide=%d main_cpu=%d tex_mem=%d drain=%d "
          "core_phase=%d fade_drop=%d render_thread=%d "
          "gpu_time=%d mhz=%u mhz_measured=%u",
          g_sw.up_bench, g_sw.xbrz_dist, g_sw.wide, g_sw.vm_probe,
          g_sw.pad_trace, g_sw.keys_script, g_sw.up_slide, g_sw.main_cpu,
          g_sw.tex_mem, g_sw.drain, g_sw.core_phase, g_sw.fade_drop,
          g_sw.render_thread, g_sw.gpu_time, plat_arm_mhz(),
          plat_arm_mhz_measured());
   if (g_sw.vm_probe > 0)
   {
      static char path[APP_PATH_CAP];
      if (path_fmt(path, sizeof(path), "%s/log/vm_probe.txt", g_app_root) == 0)
         plat_vm_probe(g_sw.vm_probe, path);
   }

   pcfg_load(g_app_config);
   if (boot_guard_take_app_revert())
   {
      pcfg_revert_risky();     /* closed twice before the list: safe picture */
      fe_evt("boot_guard reverted_global");
   }
   /* What every system dialog needs once per process -- the keyboard a
    * cheat's name is typed on, the ad hoc connection screen: here, before
    * either can be asked for (pspcompat.c; nothing on the twin). */
   pspcompat_dialogs_init();
   ab_apply();                 /* A and B: the choice, else the Vita's own */
   /* The twin's finger and keyboard come from its script (nothing on the
    * console, where pspcompat.c reads the panel itself). */
   pspcompat_host_touch(plat_script_touch);
   pspcompat_host_ime(plat_script_ime);
   vid_init();
   vglyph_dir(plat_app_dir());   /* the font files of the package: names in other alphabets */
   vid_set_mode(g_pcfg.scale, g_pcfg.filter);
   /* Text size and High contrast apply from the first menu on */
   vid_set_text_look(g_pcfg.text_large, g_pcfg.contrast);
   fe_evt("video backend=%s", vid_backend_name());
   ui_set_thumb_buffer(g_thumbs);
   pspcompat_host_vblank_hook(modal_tick);

   if (path_fmt(path, sizeof(path), "%s%scheats.db", plat_app_dir(),
                plat_app_dir()[strlen(plat_app_dir()) - 1] == ':' ? "" : "/")
          == 0)
   {
      /* opened on demand by the first cheats database query, like gamedb.txt
       * below, so cold boot never stalls on app0:cheats.db */
      cheats_db_open_later(path);
      fe_evt("cheats_db_deferred path=%s", path);
   }
   if (path_fmt(path, sizeof(path), "%s%sgamedb.txt", plat_app_dir(),
                plat_app_dir()[strlen(plat_app_dir()) - 1] == ':' ? "" : "/")
          == 0)
   {
      /* read by the first lookup, on the thread that makes it (the cover
       * fetcher or the menu loader), not here before the list can show;
       * power_service() logs its size once it has been read */
      gamedb_open_later(path);
      fe_evt("gamedb deferred path=%s", path);
   }
   if (path_fmt(path, sizeof(path), "%s/playlog.txt", g_app_root) == 0)
      play_log_load(path);
   snes_session_collect();      /* back from snes.bin: its report */
   bubble_back();               /* back from bubble.bin: its answer */
   if (g_snes_end_l1)
   {
      app_notice(g_snes_end_l1, g_snes_end_l2, NULL, 6000);
      g_snes_end_l1 = g_snes_end_l2 = NULL;
   }
   boot_guard_player_end(0, -1);   /* (settled above when a report was due) */
   {
      char gt[64], g1[160], g2[160], gfull[400];
      if (boot_guard_take_notice(gt, sizeof(gt), g1, sizeof(g1), g2, sizeof(g2),
                                 gfull, sizeof(gfull)))
         app_notice(gt, g1, g2, 9000);
   }
   ra_boot(g_app_root, g_sw.ra_host, GBADHOC_VERSION,
#ifdef __vita__
           ra_online
#else
           NULL
#endif
           );
   {
      /* (the same document: nothing has written vita.ini since) */
      char ini[APP_PATH_CAP];
      unsigned hits0 = fe_ini_doc_hits();
      int bound = g_vita_ini &&
                  path_fmt(ini, sizeof(ini), "%s/vita.ini", g_app_root) == 0;
      if (bound)
         fe_ini_doc_bind(g_vita_ini, ini);
      link_boot();
      fe_ini_doc_bind(NULL, NULL);
      fe_evt("vita_ini link bound=%d hits=%u", bound, fe_ini_doc_hits() - hits0);
   }
   art_start();
   update_begin();

   while (g_running)
   {
      fe_console_t console = (fe_console_t)g_pcfg.console;
      int slot = 0;

      /* ---- which game ---- */
      /* the launcher's game, once: a refused one is not asked again (nor
       * replaced by autoboot.txt's) when the list comes back */
      int launched = -1;
      int snes_menu = 0;         /* the list's Settings > Two players (SNES): 1 host, 2 join */
      if (g_next_rom[0])
      {
         /* Online: the game the room needs (nothing else is asked first) */
         snprintf(rom_path, sizeof(rom_path), "%s", g_next_rom);
         g_next_rom[0] = '\0';
         launched = 0;
      }
      else
      {
         launched = g_launch_tried ? -1
                                   : rom_from_launch(rom_path, sizeof(rom_path));
         g_launch_tried = 1;
      }
      if (launched == 1)
         app_notice(tr("notice.this_game_could_not_be_started"), g_launch_note,
                    tr("notice.the_launcher_s_path_was_used"), 6000);
      if (launched == 0)
      {
         console = console_for(rom_path);
         if (g_from_bubble)
         {
            char st[APP_PATH_CAP], rsm[APP_PATH_CAP];
            g_from_bubble = 0;
            if (sidecar_state1(st, sizeof(st), g_app_root, rom_path, console) == 0 &&
                psp_state_resume_path(rsm, sizeof(rsm), st) == 0 &&
                file_size(rsm, NULL) == 0)
               slot = PSP_STATE_RESUME;
         }
         fe_evt("launch rom=%s console=%s slot=%d", rom_path, console_name(console), slot);
      }
      else if (first && launched < 1 &&
               rom_from_autoboot(rom_path, sizeof(rom_path)) == 0)
      {
         console = console_for(rom_path);
         slot = g_autoboot_slot;
         fe_evt("autoboot rom=%s slot=%d", rom_path, slot);
      }
      else
      {
         menu_log_start();
         int br = ui_browser(g_app_rom_dir, rom_path, sizeof(rom_path), &slot,
                             &console);
         if (br > 0)
            continue;            /* a setting the list reads when it opens */
         if (br != 0)
         {
            fe_evt("browser exit rc=%d", br);
            break;
         }
         /* "Join online" in the list's Settings chose this game for a room */
         if (ui_online_take_pending())
            g_join_pending = 1;
         snes_menu = ui_snes_two_take();
      }
      first = 0;
      if (!g_running)
         break;

      /* ---- load ---- */
      upd_stop();                /* no request of ours while a game runs */
      if (!menu_log_stop())
      {
         app_notice(tr("notice.storage_is_still_busy"), tr("notice.please_try_again_in_a_moment"),
                    NULL, 2000);
         continue;
      }
      if (console == FE_CONSOLE_SNES)
      {
         /* Two players: Join online chose this game for a room (guest), or the list's Settings > Two players did (host or guest),
          * or vita.ini snes_two says which */
         const int two = g_join_pending ? 2 : snes_menu ? snes_menu : g_sw.snes_two;
         link_snes_link snes_lk;
         g_join_pending = 0;
         /* snes.bin takes over; it only comes back here on failure */
         char snes_arg[APP_PATH_CAP * 2 + 2];
         int src;
         snprintf(snes_arg, sizeof(snes_arg), "%s", rom_path);
         if (is_arc(rom_path))
         {
            /* a zipped game: the program gets the unpacked file and, after a
             * '|' (never in a file name on the card), where its save lives:
             * beside the zip, because unzipped/ is emptied for the next game */
            char un[APP_PATH_CAP];
            long usz = 0;
            size_t zl = strlen(rom_path);
            if (zip_unpack(rom_path, console, un, sizeof(un), &usz) != 0)
            {
               app_notice(tr("notice.this_game_could_not_be_started"), base_name(rom_path),
                          arc_note(rom_path), 6000);
               continue;
            }
            snprintf(snes_arg, sizeof(snes_arg), "%s|%.*s.srm", un,
                     (int)(zl - arc_ext_len(rom_path)), rom_path);
         }
         g_snes_lk = NULL;
         if (two)
         {
            char gm[APP_PATH_CAP], nm2[APP_PATH_CAP];
            const char *bar2 = strchr(snes_arg, '|');
            snprintf(gm, sizeof(gm), "%.*s", (int)(bar2 ? (size_t)(bar2 - snes_arg) : strlen(snes_arg)), snes_arg);
            play_name_of(rom_path, nm2, sizeof(nm2));
            if (snes_link_page(two == 1, gm, nm2, &snes_lk) != 0)
               continue;            /* cancelled or failed: back to the game list */
            g_snes_lk = &snes_lk;
         }
         {
            /* 1.4: the SNES save (Game.srm beside the game or its zip) gets
             * the same record, backup and plain copy for RetroArch as the
             * others; snes.bin has no way to call back, so this is done now
             * and brings the previous session's changes across */
            char srm[APP_PATH_CAP], note[160];
            const char *sl = strrchr(rom_path, '/');
            const char *dt = strrchr(rom_path, '.');
            if (dt && (!sl || dt > sl) &&
                path_fmt(srm, sizeof(srm), "%.*s.srm",
                         (int)(dt - rom_path), rom_path) == 0)
            {
               save_sync_game_start(srm, note, sizeof(note));
               save_sync_heal_game(srm, rom_path, SS_KIND_SNES, note, sizeof(note));
            }
         }
         {
            /* the launch file (snes.bin reads it; the argument stays) and
             * the start in Recent, as for a game run here */
            char game[APP_PATH_CAP], save[APP_PATH_CAP], nm[APP_PATH_CAP];
            const char *bar = strchr(snes_arg, '|');
            const char *dt = strrchr(rom_path, '.');
            snprintf(game, sizeof(game), "%.*s",
                     (int)(bar ? (size_t)(bar - snes_arg) : strlen(snes_arg)),
                     snes_arg);
            if (bar)
               snprintf(save, sizeof(save), "%s", bar + 1);
            else
               snprintf(save, sizeof(save), "%.*s.srm",
                        (int)(dt ? (size_t)(dt - rom_path) : strlen(rom_path)),
                        rom_path);
            if (player_launch_write(FE_CONSOLE_SNES, game, save, rom_path, slot) != 0 && g_snes_lk)
            {
               /* Two players without its launch file would start the game alone while the other console waits */
               g_snes_lk = NULL;
               app_notice(tr("notice.the_two_player_game_could_not"), tr("notice.the_launch_file_could_not_be"), NULL, 5000);
               continue;
            }
            play_name_of(rom_path, nm, sizeof(nm));
            play_log_add(nm, (uint32_t)plat_wallclock(), 0, 1);
            (void)play_log_save();
         }
         src = snes_launch(snes_arg);
         g_snes_lk = NULL;
         fe_evt("snes_launch failed rc=%08x", (unsigned)src);
         app_notice(tr("notice.this_game_could_not_be_started"), base_name(rom_path),
                    "The SNES program (snes.bin) did not start.", 6000);
         continue;
      }
      if (ui_console_is_sega(console))
      {
         /* md.bin takes over (it only comes back here on failure).  A zipped game is unpacked to unzipped/ with its own
          * extension; its save sits beside the zip, as the SNES one does. */
         char game[APP_PATH_CAP], save[APP_PATH_CAP], nm[APP_PATH_CAP], note[160];
         const char *sl = strrchr(rom_path, '/');
         const char *dt = strrchr(rom_path, '.');
         int src;
         /* Two players (md.bin's link, playerkit pk_link): as for the SNES, Join online chose this game for a room (guest), or the
          * list's Settings > Two players did, or vita.ini snes_two says which; not for the Game Gear (one controller) */
         const int two = !ui_sega_two_ok(console) ? 0 : g_join_pending ? 2 : snes_menu ? snes_menu : g_sw.snes_two;
         link_snes_link sega_lk;
         g_join_pending = 0;
         snprintf(game, sizeof(game), "%s", rom_path);
         snprintf(save, sizeof(save), "%.*s.srm",
                  (int)(dt && (!sl || dt > sl) ? (size_t)(dt - rom_path) : strlen(rom_path)), rom_path);
         if (is_arc(rom_path))
         {
            long usz = 0;
            if (zip_unpack(rom_path, console, game, sizeof(game), &usz) != 0)
            {
               app_notice(tr("notice.this_game_could_not_be_started"), base_name(rom_path),
                          arc_note(rom_path), 6000);
               continue;
            }
         }
         g_snes_lk = NULL;
         if (two)
         {
            char nm2[APP_PATH_CAP];
            play_name_of(rom_path, nm2, sizeof(nm2));
            if (snes_link_page(two == 1, game, nm2, &sega_lk) != 0)
               continue;            /* cancelled or failed: back to the game list */
            g_snes_lk = &sega_lk;
         }
         /* the save (Game.srm) gets the same record, backup and plain copy for RetroArch as the others; md.bin has no way
          * to call back, so this is done now and brings the previous session's changes across */
         save_sync_game_start(save, note, sizeof(note));
         save_sync_heal_game(save, rom_path, console == FE_CONSOLE_MD ? SS_KIND_MD : console == FE_CONSOLE_SMS ? SS_KIND_SMS
                                           : console == FE_CONSOLE_GG ? SS_KIND_GG : console == FE_CONSOLE_SCD ? SS_KIND_SCD : SS_KIND_SG, note, sizeof(note));
         if (player_launch_write(console, game, save, rom_path, slot) != 0)
         {
            g_snes_lk = NULL;
            app_notice(two ? tr("notice.the_two_player_game_could_not") : tr("notice.this_game_could_not_be_started"), base_name(rom_path),
                       tr("notice.the_launch_file_could_not_be"), 6000);
            continue;
         }
         play_name_of(rom_path, nm, sizeof(nm));
         play_log_add(nm, (uint32_t)plat_wallclock(), 0, 1);
         (void)play_log_save();
         src = sega_launch(console, game);
         fe_evt("sega_launch failed rc=%08x", (unsigned)src);
         app_notice(tr("notice.this_game_could_not_be_started"), base_name(rom_path),
                    "The Sega program (md.bin) did not start.", 6000);
         continue;
      }
      artfetch_pause(1);         /* the game has the card and the network */
      if (game_boot(rom_path, console) != 0)
      {
         g_join_pending = 0;
         boot_guard_game_end();     /* refused cleanly: not a crash */
         pcfg_game_end();
         artfetch_pause(0);
         app_notice(tr("notice.this_game_could_not_be_started"),
                    base_name(rom_path),
                    is_arc(rom_path) ? arc_note(rom_path)
                    : tr("notice.the_file_may_be_damaged_or"),
                    6000);
         continue;
      }
      games++;
      g_autoload_slot = (slot >= 1 && slot <= PSP_STATE_SLOT_COUNT) ||
                        slot == PSP_STATE_RESUME ? slot : 0;
      if (g_save_swapped > 0)    /* an imported save: start from it */
         g_autoload_slot = 0;
      fe_evt("session game=%d slot=%d", games, g_autoload_slot);
      play_begin(rom_path);
      keys_script_start();
      if (g_pcfg.hints > 0)
      {
         /* The one line nothing on screen says once the game is up, shown
          * ONCE, in the first game ever played (config.ini hints, which is
          * then 0 and saved at once): how to reach the menu, and what
          * Square does. */
         /* (UX review G1: it ran off both screen edges; 40 characters) */
         osd_toast(g_pcfg.touch && g_sw.touch_menu && g_pcfg.tap_menu &&
                   !zapper_active()
                   ? tr("toast.menu_tap_the_screen_or_start")
                   : tr("toast.menu_hold_start_select"));
         fe_evt("hints shown have=%d", g_pcfg.hints);
         g_pcfg.hints = 0;
         pcfg_save();
      }

      /* ---- play ---- */
      {
         /* Smooth hand-over (handoff_glue.h): a drawing thread for this
          * game; anything else that draws waits for it (vid_enter_hook) */
         const int on = ho_start((uint32_t)(g_frame_ns / 1000u),
                                 sizeof(osd_snap), ho_draw, g_sw.draw_core,
                                 g_sw.draw_prio);
         g_ho_want = -1;
         ho_selfcheck_begin();
         vid_enter_hook = on ? ho_guard : NULL;
         if (g_look_gov)
            app_look_begin();      /* the best look, or what the game needed */
         else
            fe_evt("look_start off=1 reason=ini");
         fe_evt("handoff_start handoff=%d started=%d where=%s setting=%d "
                "override=%d", (g_sw.handoff >= 0 ? g_sw.handoff != 0
                                                  : g_pcfg.smooth_handoff),
                on, ho_where(), g_pcfg.smooth_handoff, g_sw.handoff);
      }
      game_loop();
      vid_enter_hook = NULL;
      {
         uint32_t shown = ho_shown_total();
         ho_stop();
         fe_evt("handoff_stop shown=%u guard_waits=%u", (unsigned)shown,
                ho_guard_waits());
      }
      {
         char sum[400];
         look_summary(sum, sizeof(sum));
         if (sum[0])
            fe_evt("look_summary %s", sum);
         app_look_save("end");
         look_end();
         upscale_look_cap(0);
      }
      rt_frame_begin(RT_OFF);      /* the next game starts drawing as before */

      /* ---- unload ---- */
      {
         int to_list = g_running && g_quit == QUIT_GAMELIST;
         char why[sizeof(g_quit_why)];
         snprintf(why, sizeof(why), "%s", g_quit_why);
         fe_evt("game_end reason=%s",
                !g_running ? "exit" : g_quit == QUIT_EXIT ? "menu_exit"
                                                           : "game_list");
         if (!g_snap_have || !ui_active())
            app_snapshot_take();   /* the menu's own is the clean picture */
         play_end();
         ra_game_end();
         /* The battery first: the picture and the clip are seconds of card
          * writes, and a player who closes the app from LiveArea meanwhile
          * must not lose the save for them. */
         fe_host_sram_flush(1);
         if (file_size(g_game.save_path, NULL) == 0)
            ui_savset_add(g_game.save_path);   /* the list's "save present" */
         resume_game_end();         /* where it was left, for Continue */
         sgb_border_end();
         scene_save();
         clip_save_game();
         keys_script_end();
         game_unload(to_list);
         g_overlay_rom[0] = '\0';      /* Settings now speak of the list */
         artfetch_pause(0);
         if (!to_list)
            break;
         if (why[0])
            app_notice(tr("notice.the_game_was_closed"), why, NULL, 6000);
      }
   }

   fe_evt("shutdown games=%d", games);
   rt_shutdown();
   cover_preload_stop();
   if (!menu_load_shutdown(250000))
      fe_evt("menu_local shutdown_timeout_us=250000 storage_retained=1");
   if (!clip_preview_shutdown(250000))
      fe_evt("home_clip shutdown_timeout_us=250000");
   artfetch_stop();
   upd_stop();
   clip_export_stop(3000000);
   gbprint_stop();
   ra_shutdown();
   link_shutdown();
   pcfg_save();
   vid_term();
   boot_guard_game_end();
   boot_guard_app_ready();       /* a clean exit is a start that worked */
   fe_evt("exit ok");
   if (!menu_log_stop()) plat_exit(1); /* do not close a live writer's FILE */
   fe_evt_close();
   plat_exit(0);
   return 0;
}
