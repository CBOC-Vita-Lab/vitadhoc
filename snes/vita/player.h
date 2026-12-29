/*
 * The SNES player's behaviour, without the console: launch protocol, the
 * playerkit menu and its host, save states, battery RAM writes, cheats, the
 * resume point, steady pacing, the session report and the log. Portable C++
 * (no Vita calls) so the Linux twin runs exactly this code with the software
 * renderer; snes/vita/main.cpp adds the console's screen, sound, pads, touch,
 * keyboard, clocks and threads around it.
 *
 * Licence: links only snes/ and playerkit/ code (Snes9x is not GPL compatible:
 * nothing from gpsp/ may be linked into snes.bin).
 *
 * Copyright CBOC-Vita. MIT licence (see snes/frontend/LICENSE).
 */
#ifndef SNES_PLAYER_H
#define SNES_PLAYER_H

#include <atomic>
#include <stdint.h>
#include <string>
#include <vector>

#include "host.h"
#include "picture.h"
#include "pk_palsmooth.h"
#include "pk_launch.h"
#include "pk_menu.h"
#include "pk_input.h"
#include "pk_states.h"
#include "pk_notice.h"
#include "pk_pace.h"
#include "pk_look.h"
#include "pk_uiprefs.h"
#include "pk_speed.h"
#include "pk_ra.h"
#include "pk_ahead.h"

namespace snesp {

/* What the console side gives the player. */
class Platform {
public:
	virtual ~Platform() {}
	virtual uint64_t now_us() = 0;
	virtual void pause_us(unsigned us) = 0;
	/* the writer thread has work (signal it); a platform without a writer thread returns false and the
	 * player runs the work itself, at once */
	virtual bool wake_writer() = 0;
	/* the picture now on screen (RGB565), for the state pictures; false when there is none */
	virtual bool current_frame(pk::Frame *f) = 0;
	/* "Add a cheat": ask for the code (and a name) with the keyboard; the answer comes back through
	 * SnesPlayer::cheat_entered(). */
	virtual void ask_cheat_text() = 0;
	/* picture settings changed (the drawing code may keep caches) */
	virtual void picture_changed() {}
	/* append text to the log file (called on the writer thread, or the main thread at the end) */
	virtual void log_write(const std::string &chunk) = 0;
};

/* One piece of work for the writer thread. */
struct WriterJob {
	enum Kind { SRM = 1, STATE, RESUME, SETTINGS, LOG, WIDEMAP, LOOKMEM, SHOT } kind;
	pk::StateJob state;
	std::vector<uint8_t> bytes;
	std::string text;
	pic_settings ps;
	std::string path, path2;
	int shot_w = 0, shot_h = 0;
	int result = 0;
	pk::SaveReport rep;
	bool remove_file = false;      /* LOOKMEM: delete `path` instead of writing `text` */
	bool quick = false;            /* a quick save (its notice is the player's, the menu may be closed) */
	WriterJob() : kind(SRM) {}
};

/* A queue the writer thread empties, in order. Shared with the game thread through a spin lock (the
 * Vita has no usable mutex); jobs themselves are never touched by both at once. */
class Writer {
public:
	void post(WriterJob *j);
	/* the writer thread: run one job; false when there was none */
	bool work_one(class SnesPlayer *p);
	/* finished jobs, oldest first (the game thread takes them) */
	void take_done(std::vector<WriterJob *> &out);
	bool idle();
	int pending();
private:
	pk::SpinLock lk_;
	std::vector<WriterJob *> todo_, done_;
	int running_ = 0;
	std::atomic<size_t> done_n_{ 0 };
};

struct StartResult {
	bool ok = false;
	std::string fatal1, fatal2;    /* why the game cannot start, for the screen */
	int cpu_mhz = 0;               /* 0 = the player's default (500, else 444) */
	bool enter_is_cross = true;
};

class SnesPlayer : public pk::MenuHost {
public:
	enum { ROW_PIXELS = pk::ROW_HOST_BASE + 1, ROW_HIRES, ROW_INTERLACE, ROW_MULTITAP, ROW_STEADY, ROW_SCALER,
	       ROW_REWIND_LEN = pk::ROW_HOST_BASE + 30, ROW_FILTER = pk::ROW_HOST_BASE + 31 };
	explicit SnesPlayer(Platform *pf);
	~SnesPlayer();

	/* ---- start-up ----
	 * `root`: the app's data folder ("ux0:data/GBAdhoc"). `system_enter_cross`: the console's own
	 * Enter button, used when there is no launch file. Reads launch/snes.ini (or the arguments), moves
	 * old states, brings in a RetroArch save, applies a patch, loads the game, reads cheats, controls and
	 * picture settings. */
	StartResult start(int argc, char **argv, const std::string &root, bool system_enter_cross);
	/* after start: a resume point or a slot asked for by the launch file (call once, before the first frame) */
	void apply_start_mode();
	/* ---- wide view ----
	 * The platform calls this every frame (cheap) with the screen size it draws to: it works out the margin the picture
	 * shape wants (pic_wide_margin) and switches the core's wide view on, off or to another margin when that changes
	 * ("Auto": on unless the steady pacer is thinning frames; "On": always, where the shape has room; "Off"). Between
	 * frames, on the game thread. */
	void wide_apply(int scr_w, int scr_h);
	bool wide_active() const { return wide_on_; }
	int wide_margin() const { return wide_m_; }
	/* the writer thread's loop body (also run by the player itself when there is no thread) */
	Writer &writer() { return writer_; }
	void run_writer_job(WriterJob *j);

	/* ---- look governor (playerkit/INTEGRATION.md section 8; the ladder is docs/DEFAULTS-1.4.md section 5) ----
	 * Every game starts with the best look. When this game cannot hold 60 with it, the least visible sacrifice is made
	 * first (the pixel art scaler xBR 2x -> sharp, then interlace blend off, then hi-res blend off; the wide view is never switched off, its resolution will be degraded instead), remembered for the game (<root>/look/snes/..) and
	 * given back when there is room. A row the player set by hand (blend Off) is never touched.
	 * picture() is the look to show: the player's settings with the governor's sacrifices applied; the settings files
	 * only ever get the player's own values. */
	enum { LOOK_SCALER = 0, LOOK_ILACE, LOOK_HIRES };   /* rung ids = positions in the ladder (player.cpp) */
	/* the game starts: the CPU clock in MHz now (the remembered look is for one clock); call once, before the first frame */
	void look_start(int mhz);
	/* once a second of play (not while a menu, pause or load is up): the costs are fractions of one refresh (1 = 16.7 ms);
	 * `filter_max_us` is the slowest scaled picture of the second (0 when unmeasured) */
	void look_second(const pk::LookSecond &s, uint32_t filter_max_us = 0);
	/* after the menu closed, a scene change or blank frames: a change that waited for one is applied now */
	void look_safe_point(pk::LookSafe k);
	void look_reset_window() { look_.reset_window(); look_pace_reset(); }
	const pk::LookGovernor &look() const { return look_; }

	/* ---- every frame while the game runs ---- */
	/* pads and a finished tap on the game picture; returns true when the menu should open */
	bool input(const pk::PadSample pads[pk::MAX_PLAYERS], bool tapped, uint64_t now_ms, uint32_t frame);
	/* draw (render) emulated frame number `frame`? (steady pacing: even frames only in half mode) */
	bool want_render(uint32_t frame) const;
	/* ---- fast forward and rewind (playerkit pk_speed) ----
	 * speed_plan: once per display refresh, before the frames; `normal` = the frames this refresh would run. Fast forward multiplies it (2x or
	 * 3x), rewinding makes it 1 (a landing or a standing picture). run_frame replaces snes_host_run_frame (it captures the state for rewind);
	 * true when the core ran a frame. audio_filter works in place on the core's audio and returns the frames to keep (mixed down under fast
	 * forward, none while rewinding). speed_draws: draw frame `i` of `n` this refresh? speed_busy: fast forward is on or the game is rewinding
	 * (the picture hand-over drops, nothing waits). Not in a linked game: the session steps both machines itself. */
	int speed_plan(int normal);
	bool run_frame(bool render);
	/* rewind's capture off the frame's path (playerkit pk_speed): the platform switches it on once and then calls capture_idle() every refresh
	 * where the game thread would only wait for the next one; `late` = this pass already missed its refresh (the capture is put off) */
	void set_capture_deferred(bool on) { speed_.set_defer_capture(on); }
	void capture_idle(bool late) { speed_.capture_idle(late); }
	unsigned captures_put_off() const { return speed_.captures_put_off(); }
	size_t audio_filter(int16_t *lr, size_t frames);
	bool speed_draws(int i, int n) const { return speed_.draw_this(i, n); }
	bool speed_busy() const { return speed_.busy(); }
	/* the main thread's non-emulation time of a refresh (Unlimited fast forward takes it off its budget) */
	void speed_other_us(uint32_t us) { speed_.note_other_us(us); }
	/* the helper thread's step (called by the writer thread when it has nothing else): packs the newest rewind state */
	bool speed_pack() { return speed_.pack(); }
	/* two-player or online play, Hardcore: rewind and fast forward are off (a press gives `why` as its notice) */
	void set_speed_locked(bool locked, const char *why = 0) { speed_.set_locked(locked, why); }
	const pk::Speed &speed() const { return speed_; }
	/* ---- "Quick response": run-ahead by one frame (snes_host_run_frame_ahead, playerkit pk_ahead.h) ----
	 * run_frame() runs a drawn frame at normal speed ahead when the governor wants it (never linked, in fast forward, rewind or Steady
	 * pacing's half mode). The platform tells it the emulating thread's time of a drawn frame at normal speed (ahead_cost) and, once
	 * per refresh, what the drawing thread did (ahead_picture: Auto holds off and stops while the picture side runs late);
	 * set_ahead_hold: something else needs the room now (the Super FX chip is slowed to keep the game at full speed). */
	void ahead_cost(uint32_t emu_us);
	void ahead_picture(uint32_t draw_us, uint32_t missed);
	void ahead_picture_reset() { ahead_.picture_reset(); }
	void set_ahead_hold(bool hold) { ahead_hold_ = hold; }
	void set_ahead_auto_hold(bool hold);
	bool ahead_ran() const { return ahead_ran_; }           /* the last run_frame() ran ahead */
	int quick() const { return quick_; }
	const pk::AheadGovernor &ahead() const { return ahead_; }
	std::string ahead_line();                               /* one census line for the log; counters start over */
	pk::PaceMode pace_mode() const { return pacer_.mode(); }
	/* cost of a drawn frame (us): the frame's own work, for the pacing decision */
	void drawn_cost(uint32_t cost_us);
	/* after each emulated frame (battery RAM watch, resume point, finished writes, notices) */
	void after_frame(uint64_t now_us);
	/* the Vita is about to sleep: write the battery RAM now */
	void suspend();

	/* ---- the menu ---- */
	void open_menu(int player);
	bool menu_open() const { return menu_.is_open(); }
	/* returns MENU_GAME_LIST / MENU_EXIT when the player chose to leave */
	pk::MenuEvent menu_update(const pk::MenuInput &in);
	void menu_prepare(pk::Gfx *g) { menu_.prepare_textures(g); }
	void menu_draw(pk::Gfx *g, pk::Text *t) { menu_.draw(g, t); }
	/* Picture > Bezel: moves when the choice or "Fit picture to bezel" changed */
	unsigned bezel_serial() const { return bezel_serial_; }
	bool bezel_row_selected() const { return menu_.page() == pk::Menu::PAGE_PICTURE && (menu_.cursor_row_id() == ROW_BEZEL || menu_.cursor_row_id() == ROW_BEZELFIT); }
	void menu_drawn();      /* the menu's first frame is on screen: now the battery RAM may be written */
	pk::Menu &menu() { return menu_; }
	void cheat_entered(bool ok, const std::string &code, const std::string &name);
	/* "Search memory": after add_cheat's keyboard hook asked, the platform asks for the number instead when this says so */
	bool search_value_wanted(std::string *title) { if (!search_ask_) return false; search_ask_ = false; if (title) *title = search_title_; return true; }
	void search_value_entered(bool ok, const std::string &text) { menu_.search_value_entered(ok, text); }

	/* in-game notices (drawn by the platform over the game) */
	pk::Notices &notices() { return menu_.notices(); }

	/* ---- a linked two-player game (netplay.h) ----
	 * The launch file asked for a link: the game starts new, nothing the link computes is saved (no battery RAM watch,
	 * no resume point, no states, no cheats), and the player's pad 1 is only the LOCAL player's buttons (the session
	 * feeds both pads of the one machine). The loop steps snesnet::Link instead of snes_host_run_frame(). */
	bool linked() const { return req_.link.active(); }
	/* a file holding exactly the image the machine runs (the session's identity): the game file itself, or a copy under
	 * <root>/launch/ when the image is patched or lost a copier header; "" when not linked */
	const std::string &link_rom() const { return link_rom_; }
	/* the local player's buttons of the last input() (the SNES mask of host.h) */
	unsigned link_pad() const { return link_pad_; }
	/* how the link ended, for session.txt and the app's message */
	void set_link_result(const std::string &result, int err, const std::string &err_name, int frames)
	{
		link_result_ = result; link_err_ = err; link_err_name_ = err_name; link_frames_ = frames;
	}
	void set_link_peer_reason(int r) { link_peer_reason_ = r; }

	/* ---- the end ---- */
	/* resume point, battery RAM, settings, log, session.txt; afterwards the platform starts the app */
	void finish(pk::ExitReason why);

	/* ---- for the platform and tests ---- */
	const pic_settings &picture() const { return eff_; }   /* ps_ with the look governor applied */
	/* Screen, Text size, High contrast: the settings every console shares (display.ini, pk_uiprefs.h); ui_serial() counts changes */
	const pk::UiPrefs &ui() const { return ui_; }
	/* the Vita's system language (SCE_SYSTEM_PARAM_ID_LANG) for Language: Automatic; set before start() */
	void set_system_lang(int v) { system_lang_ = v; }
	unsigned ui_serial() const { return ui_serial_; }
	const pk::LaunchRequest &request() const { return req_; }
	bool have_launch_file() const { return have_launch_; }
	const std::string &game_name() const { return game_; }
	const std::string &root() const { return root_; }
	const std::string &rom_path() const { return rom_; }
	const std::string &srm_path() const { return srm_; }
	pk::States *states() { return states_; }
	pk::SessionTracker &session() { return session_; }
	const pk::Profile &profile() const { return profile_; }
	const pk::InputResult &last_input() const { return in_; }
	bool steady_pacing() const { return steady_; }
	/* "Smooth hand-over" (Speed page, default on): pictures are drawn and presented by their own thread through
	 * playerkit's mailbox (pipe.h) so the game never waits for the picture. Ignored while the platform has no such thread. */
	enum { ROW_HANDOFF = pk::ROW_HOST_BASE + 40, ROW_PALSPEED = pk::ROW_HOST_BASE + 41, ROW_LOOK = pk::ROW_HOST_BASE + 42, ROW_QUICK = pk::ROW_HOST_BASE + 43, ROW_BEZEL = pk::ROW_HOST_BASE + 50, ROW_BEZELFIT = pk::ROW_HOST_BASE + 51 };
	/* "PAL games speed" (Speed page, key pal_speed in player.ini): false = true 50 Hz (default: 5 frames in 6 refreshes), true = Fast 60 Hz
	 * (one frame per refresh, the game and its sound run 20 % fast, as before 1.4). Read by the platform each pass. */
	bool pal_fast() const { return pal_mode_ == 1; }
	/* Smooth 50 Hz (the default, key pal_speed 2): the same 5 frames in 6 refreshes, the sixth's frame run one refresh early and shown mixed with the one before (pk_palsmooth.h) */
	bool pal_smooth() const { return pal_mode_ == 2; }
	/* "Image look" (Picture page, key look_mode): 0 Auto (the governor eases the blends only when the game cannot hold 60),
	 * 1 Full (blends as set, never eased), 2 Light (blends off, never eased) */
	int look_mode() const { return look_mode_; }
	/* threads.ini wide_policy: the wide view's cost ladder for "Auto" (1 default, 0 = full margin); "On" is always the full margin */
	void set_wide_policy_ini(int p) { wide_policy_ini_ = p ? 1 : 0; }
	bool smooth_handoff() const { return handoff_; }
	bool save_failing() const { return save_failing_; }
	const std::string &save_message() const { return save_msg_; }
	void logf(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
	void log_flush(bool now);
	/* the per-second pacing figures for the log line */
	std::string pace_line();
	/* migrate old states (also called by start) */
	static int migrate_old_states(const std::string &root, const std::string &game, std::string *log);
	int multitap_wanted() const;
	/* waits for the writer (the game thread, before a load/delete; at the end) */
	void wait_writer();

	/* RetroAchievements (pk_ra): the web answers are collected once per display refresh, in game and in the menu; the twin points `server` at a
	 * fake one before start() (never set on the console: the real site). Not started in a linked game. */
	void ra_pump();
	void set_ra_server(const std::string &server) { ra_server_ = server; }
	const pk::Ra &ra() const { return ra_; }

	/* MenuHost */
	const char *state_load_refused();
	const char *cheats_refused();
	void on_change(int row_id, int value);
	void on_reset();
	bool capture_state(std::vector<uint8_t> &out);
	bool restore_state(const uint8_t *data, size_t n);
	bool current_frame(pk::Frame *f);
	int64_t play_seconds();
	void list_cheats(std::vector<pk::CheatItem> &out);
	void set_cheat(int index, bool on);
	void on_state_touched(int slot);
	void on_controls_changed(pk::WriteResult rc);
	void add_cheat();
	bool search_setup(pk_cs *cs);
	void add_cheat_code(const std::string &code, const std::string &name);
	void ask_search_value(const std::string &title);
	const char *search_refused();
	bool delete_cheat(int index);
	bool queue_state_write(pk::StateJob &job);
	void wait_state_writes() { wait_writer(); }
	void list_achievements(std::vector<pk::MenuAchievement> &out, std::string *summary);

private:
	void post(WriterJob *j);
	void poll_writer();
	void settings_load();
	void settings_queue_save();
	void apply_overrides();
	void sync_menu_values();
	void srm_watch(uint64_t now_us);
	bool srm_post();
	void srm_result(int r, const char *how, uint64_t now_us);
	void resume_post(bool sync);
	void perform_start_mode();
	void take_screenshot();
	void quick_save();
	void quick_load();
	void notice(const std::string &t, pk::NoticeKind k, bool report_to_app = false);
	std::string pic_game_ini() const;

	Platform *pf_;
	Writer writer_;
	pk::LaunchRequest req_;
	bool have_launch_ = false;
	void bezel_rows();
	void bezel_choose(int row, int v);
	std::vector<std::string> bezel_files_;
	unsigned bezel_serial_ = 0;
	std::string root_, snes_dir_, game_, rom_, srm_;
	int system_lang_ = 1;
	pk::UiPrefs ui_;               /* display.ini: Screen, Text size, High contrast */
	unsigned ui_serial_ = 0;
	pic_settings ps_;              /* what the player chose (and what the files hold) */
	pic_settings eff_;             /* ps_ with the governor's sacrifices: what is shown */
	pk::LookGovernor look_;
	bool look_on_ = false;
	std::string look_path_, look_written_;
	int look_mhz_ = 0;
	uint32_t look_gen_ = 0;
	bool look_busy_ = false;
	void look_sync_rows();
	void look_apply(const char *why);
	void look_save(bool final_);
	void look_pace_reset();
	unsigned look_drawn_ = 0, look_over_ = 0, look_over_rec_ = 0, look_over_rec_prev_ = 0;
	bool settings_dirty_ = false;
	bool steady_ = true;
	bool handoff_ = true;
	int pal_mode_ = 2;       /* pal_speed: 0 True 50 Hz, 1 Fast 60 Hz, 2 Smooth 50 Hz (default) */
	bool look_bad_ = false;               /* the last second was bad for the look governor */
	/* Speed page: fast forward 0 = 2x 1 = 3x, with sound, hold or toggle; rewind on, its length (0 = 30 s, 1 = 60 s) and memory (MB) */
	bool qsync_ = false;       /* Image quality / Video filter rows to be brought in line after the menu's own change */
	int ff_speed_ = 0, ff_sound_ = 1, ff_toggle_ = 0, rewind_on_ = 1, rewind_len_ = 1, rewind_mb_ = 12;
	/* Quick response: 0 Off (default), 1 Auto, 2 On (player.ini quick_response) */
	int quick_ = 0;
	pk::AheadGovernor ahead_;
	bool ahead_ran_ = false, ahead_hold_ = false, ahead_auto_hold_ = false;
	uint64_t ahead_st0_[3] = { 0, 0, 0 };       /* frames run ahead, ns saving, ns going back at the last census */
	void ahead_update_blocked();
	void set_quick(int mode);
	struct SpeedGlue : pk::SpeedHost {
		SnesPlayer *p;
		explicit SpeedGlue(SnesPlayer *pl) : p(pl) {}
		size_t state_size();
		bool save_state(uint8_t *buf, size_t cap);
		bool load_state(const uint8_t *buf, size_t n);
		void run_frame(bool render);
		void clear_pads();
		uint64_t now_us();
		static void wake(void *self);
	} glue_;
	pk::Speed speed_;
	bool speed_was_busy_ = false;
	pk::Ra ra_;
	std::string ra_server_;
	bool search_ask_ = false;                 /* ask_search_value: the keyboard is for a number */
	std::string search_title_;
	bool ra_blocks_ = false;               /* Hardcore is in force (or not known yet): no rewind, no cheats, no state loads */
	bool start_deferred_ = false;
	uint64_t ra_toast_until_ = 0;
	void ra_begin(const uint8_t *rom, size_t n);
	void ra_update();
	static uint32_t ra_read(void *ud, uint32_t addr, uint8_t *out, uint32_t n);
	static uint64_t ra_now(void *ud);
	static int ra_online(void *ud);
	static void ra_log(void *ud, const char *line);
	std::string chip_text_;
	uint64_t chip_at_ms_ = 0;
	pk::SpeedSettings speed_settings() const;
	void speed_start();
	int wide_policy_ini_ = 1, wide_policy_set_ = -1, wide_mode_set_ = -1, pace_half_secs_ = 0;
	int look_mode_ = 0;
	pk::Pacer pacer_;
	pk::States *states_ = 0;
	pk::SessionTracker session_;
	pk::Mapper mapper_;
	pk::Profile profile_;
	pk::ProfileStore *store_ = 0;
	pk::Menu menu_;
	pk::InputResult in_;
	pk::PadSample last_pads_[pk::MAX_PLAYERS];
	bool menu_srm_pending_ = false;
	std::string link_rom_, link_result_, link_err_name_;
	unsigned link_pad_ = 0;
	int link_err_ = 0, link_frames_ = 0, link_peer_reason_ = -1;
	/* wide view */
	bool wide_on_ = false;
	int wide_m_ = 0;
	std::string wide_path_;
	bool wide_busy_ = false;
	uint64_t wide_last_us_ = 0;
	uint64_t wide_log_us_ = 0;
	void wide_start();
	void wide_watch(uint64_t now_us);
	void wide_post(bool final_);
	/* battery RAM */
	std::vector<uint8_t> srm_buf_;
	bool srm_busy_ = false;
	bool save_failing_ = false;
	std::string save_msg_;
	uint64_t srm_retry_at_ = 0, srm_dirty_since_ = 0, srm_last_change_ = 0, srm_last_write_ = 0;
	unsigned srm_backoff_s_ = 10;
	unsigned srm_pass_ = 0;
	uint64_t srm_hash_ = 0;
	bool srm_hash_valid_ = false, srm_dirty_ = false, srm_recheck_ = true;
	int srm_writes_ = 0;
	/* resume point */
	bool resume_busy_ = false;
	uint64_t resume_after_srm_at_ = 0;
	uint64_t now_ms_ = 0, prev_frame_us_ = 0;
	/* log */
	std::string logbuf_;
	pk::SpinLock log_lk_;
	uint64_t log_flushed_us_ = 0;
	bool log_busy_ = false;
	unsigned log_lost_ = 0;
	/* menu */
	bool menu_cheats_changed_ = false;
	pk::PaceMode pace_logged_ = pk::PACE_FULL;
};

}  // namespace snesp

#endif
