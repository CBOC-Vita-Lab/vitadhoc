/* save_sync.h -- keeps a player's battery save safe and, for a save that
 * came from RetroArch, in step with RetroArch's own file.
 *
 * <data>/saves-sync.txt has one line per game save the app has met:
 *
 *   <save path> TAB <source path or "-"> TAB <source size> TAB
 *   <source mtime> TAB <source crc> TAB <our crc>
 *
 * "source" is the RetroArch file (Game.srm in RetroArch's savefiles folder,
 * or beside the game) the save was taken from; its size, time and CRC are
 * those of the bytes last written to it or read from it.  "our crc" is the
 * CRC of the game's save as the app last wrote it, or as it last found and
 * backed it up.
 *
 *  - At a game's start (save_sync_game_start): a save the app has not written
 *    itself (an import, a file put there by hand, one from before this
 *    record) gets ONE copy in <data>/backups/ before anything is saved over
 *    it.  If the source changed since it was last synced, the newer of the
 *    two is used and the other is kept in backups/.
 *  - After every complete write of the battery file (app_battery_written,
 *    called by fe_host): the same bytes go back to the source, in its size
 *    and with its own trailer -- but only if the source still is what was
 *    last synced.  Never over a file RetroArch changed.
 *
 * Without memory beyond small buffers: files are streamed. */
#ifndef SAVE_SYNC_H
#define SAVE_SYNC_H

#include <stddef.h>

void save_sync_init(const char *app_root);
void save_sync_set_enabled(int on);
int  save_sync_enabled(void);

/* RetroArch's savefiles folder (the Vita's; a folder in the data root on the
 * Linux twin, for the tests). */
const char *save_sync_ra_dir(void);

/* The app's tr(): the player's sentences in its language. */
void save_sync_set_translator(const char *(*tr_fn)(const char *key));

/* The game's save was just taken from `src` (a RetroArch Game.srm): remember
 * the pair.  Call right after the copy. */
void save_sync_link(const char *save_path, const char *src_path);

/* A game is starting with `save_path` as its battery file (after the import).
 * Fills `note` (may be empty) with a short sentence for the player. */
void save_sync_game_start(const char *save_path, char *note, size_t cap);

/* ---- 1.4: a plain copy for RetroArch and other emulators ----------------
 *
 * Every save the app has gets a plain file where RetroArch looks, once per
 * game (record flag), whether or not it ever came from RetroArch (1.0 - 1.2
 * never wrote one; 1.3 only for a save it had taken from RetroArch).  Rules
 * and the file layouts: docs/SAVES.md.  `kind`: */
enum { SS_KIND_GBA = 0, SS_KIND_GB = 1, SS_KIND_GBC = 2, SS_KIND_SNES = 3,
       SS_KIND_NES = 4, SS_KIND_WSWAN = 5,
       SS_KIND_MD = 6, SS_KIND_SMS = 7, SS_KIND_GG = 8, SS_KIND_SG = 9, SS_KIND_SCD = 10 };   /* md.bin: Game.srm, as RetroArch's Genesis Plus GX writes it */

/* Call at a game's start, after save_sync_game_start.  `note` (may be empty)
 * is the one-time sentence for the player ("Save is now also at <place>,
 * RetroArch can use it").  Returns 1 = a copy was written, 2 = RetroArch's
 * file is the same save and is now linked, 3 = both kept apart (they differ),
 * 0 = nothing to do / already done / sync off, -1 = failed or deferred (nothing
 * was overwritten; tried again at the next start).  Always logs one
 * `save_census` line. */
int save_sync_heal_game(const char *save_path, const char *rom_path, int kind,
                        char *note, size_t cap);

/* The running game, so that the first save of a NEW game (which has none at
 * its start) also gets its copy: app_battery_written does it, and the sentence
 * waits for save_sync_take_note.  Call with NULLs when the game ends. */
void save_sync_set_game(const char *save_path, const char *rom_path, int kind);
int  save_sync_take_note(char *note, size_t cap);

/* What an older version left beside the game that the game's own folder
 * (states/...) already has a copy of: moved to <data>/leftovers/ after a
 * verified copy.  Returns how many.  (psp/sidecar.h leaves such pairs alone.) */
int save_sync_tidy_beside_rom(const char *old_slot1, const char *new_slot1);

/* The menu action "Export save for other emulators". */
enum { SS_DEST_RETROARCH = 0, SS_DEST_ROM_SAV = 1 };
int save_sync_export_now(const char *save_path, const char *rom_path, int kind,
                         int dest, char *where, size_t wcap, char *note, size_t cap);

/* ---- a save from another emulator -----------------------------------------
 * Where one is looked for: <data>/import/, beside the game, then the newest of
 * RetroArch's (its configured folder too) and Emu4Vita++'s. */
enum { SS_FROM_IMPORT = 0, SS_FROM_GAMEDIR, SS_FROM_RETROARCH, SS_FROM_EMU4VITA };

/* The candidate into `out`.  1 = found (and not the same as the game's own
 * save, if it has one), 2 = only the same save was found, 0 = none.  A file
 * with nothing saved in it, or of a size the game cannot load, is not one. */
int save_sync_import_find(const char *save_path, const char *rom_path, int kind,
                          char *out, size_t cap, int *from);

/* 1 = a save that is not the game's own waits in <data>/import/. */
int save_sync_import_waiting(const char *save_path, const char *rom_path, int kind);

/* A game with no save was just given one from a place that is not RetroArch's:
 * a RetroArch file that differs is not written over (save_sync_heal_game). */
void save_sync_imported(const char *save_path);

/* "Import save": the candidate is copied aside now and takes the save's place
 * at the next start (the running game still holds the old one); a second press
 * takes that back.  1 = staged, 3 = taken back, 2 = same save, 0 = nothing
 * found, -1 = failed.  `note` = the sentence. */
int save_sync_import_stage(const char *save_path, const char *rom_path, int kind,
                           char *note, size_t cap);

/* At a game's start, before anything reads the save: put a staged import in
 * place, after a verified backup of the save, and set the game's Continue
 * point (`resume_path`, a moment of the old save) aside.  1 = done, 0 = none
 * staged, -1 = not done: the save is as it was and the import is dropped (its
 * file is still where it was found). */
int save_sync_import_apply(const char *save_path, const char *resume_path,
                           char *note, size_t cap);

/* A file taken from <data>/import/ is renamed *.imported (.imported2, ...):
 * an earlier one is never removed. */
int save_sync_import_retire(const char *path);

/* fe_host's hook: the battery file at `save_path` was just written. */
void app_battery_written(const char *save_path);

#endif
