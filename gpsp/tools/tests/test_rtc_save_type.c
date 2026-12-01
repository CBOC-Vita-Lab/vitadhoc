/* White-box tests for [rtc] the cartridge clock following the console's
 * clock, and [save-type] the per-game save type and the 128 KiB file hint.
 * Includes gba_memory.c itself, as test_rtc_protocol.c does. */
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "../../gba_memory.c"
#include "../../savestate.c"
#include "../../main.c"

RFILE *filestream_open(const char *path, unsigned mode, unsigned hints)
{ (void)path; (void)mode; (void)hints; return NULL; }
int64_t filestream_seek(RFILE *stream, int64_t offset, int seek_position)
{ (void)stream; (void)offset; (void)seek_position; return -1; }
int64_t filestream_read(RFILE *stream, void *data, int64_t len)
{ (void)stream; (void)data; (void)len; return -1; }
int filestream_close(RFILE *stream)
{ (void)stream; return 0; }

u32 reg[64];
u32 cph_bkr, cph_bkw, cph_dman;
u32 sound_freq_bits;
u16 palette_ram[512];
u16 oam_ram[512];
u16 palette_ram_converted[512];
u16 io_registers[512];
u8 vram[1024 * 96];
u8 vram_clean[VRAM_DIRTY_MAP_BYTES];
u32 vram_dirty_marks;
u8 ewram[1024 * 256 * 2];
u8 iwram[1024 * 32 * 2];
u8 *memory_map_read[8 * 1024];
s32 affine_reference_x[2], affine_reference_y[2];
u32 sound_on;
u32 sound_frequency = 32768;
u32 gbc_sound_last_cpu_ticks;
u32 gbc_sound_buffer_index;
u32 gbc_sound_wave_update;
u32 gbc_sound_master_volume_left;
u32 gbc_sound_master_volume_right;
u32 gbc_sound_master_volume;
gbc_sound_struct gbc_sound_channel[4];
direct_sound_struct direct_sound_channel[2];
int serial_mode = SERIAL_MODE_AUTO;
u32 idle_loop_target_pc;
u32 translation_gate_targets;                 /* load_game_config_over() */
u32 translation_gate_target_pc[MAX_TRANSLATION_GATES];

void render_gbc_sound(void) {}
void sound_reset_fifo(u32 channel) { (void)channel; }
void sound_timer_queue32(u32 channel, u32 value) { (void)channel; (void)value; }
u32 sound_timer(fixed8_24 frequency_step, u32 channel)
{ (void)frequency_step; (void)channel; return 0; }
bool update_serial(unsigned cycles) { (void)cycles; return false; }
u32 serial_next_event(void) { return 0xFFFFFFFFu; }
u32 serial_get_irq_cycles(void) { return 0; }
void serial_set_irq_cycles(u32 v) { (void)v; }
u32 gbp_get_state(void) { return 0; }
void gbp_set_state(u32 v) { (void)v; }
void gbp_reset(void) {}
void init_cpu(void) {}
void reset_sound(void) {}
void update_scanline(void) {}
void video_reload_counters(void) {}
void wide_vblank(void) {}
void me_capture_visible_end(void) {}
void me_capture_visible_resume(void) {}
void process_cheats(void) {}
u32 check_and_raise_interrupts(void) { return 0; }
cpu_alert_type flag_interrupt(irq_type irq) { (void)irq; return CPU_ALERT_NONE; }
cpu_alert_type check_interrupt(void) { return CPU_ALERT_NONE; }
cpu_alert_type write_siocnt(u16 value) { (void)value; return CPU_ALERT_NONE; }
cpu_alert_type write_rcnt(u16 value) { (void)value; return CPU_ALERT_NONE; }


static time_t fake_now;                 /* the tests' hook: the Vita's clock */
static time_t fake_clock(void) { return fake_now; }

#define T0 ((s64)1791504000)            /* 2026-10-09 00:00:00 */
#define DAY ((s64)86400)

static void reset_session(void)
{
  rtc_last_shown = 0;
  gpsp_rtc_frames_only = 0;
  gpsp_rtc_wall = 0;
  frame_counter = 0;
  rtc_base_time = 0;
}

static void test_clock(void)
{
  /* Before: no wall clock published = base + frames, bit for bit. */
  reset_session();
  gpsp_wallclock = fake_clock;
  fake_now = T0;
  rtc_init_base_time();
  frame_counter = 60 * 600;                       /* ten minutes of play */
  assert(rtc_current_time() ==
         (time_t)(T0 + (s64)((double)frame_counter * GBA_FRAME_SECONDS)));

  /* Save & Quit, three days away, Continue: a new load, the old base and
   * frame counter come back from the resume state. */
  {
    s64 saved_base = rtc_base_time;
    u32 saved_frames = frame_counter;
    reset_session();
    fake_now = T0 + 3 * DAY;
    rtc_init_base_time();
    gpsp_rtc_wall = fake_now;                     /* fe_host publishes */
    rtc_base_time = saved_base;                   /* state load */
    frame_counter = saved_frames;
    assert(rtc_current_time() == fake_now);       /* the real time, not +600s */
  }

  /* An old state (base written long ago, any frame count) loads and the
   * game sees the console's time. */
  reset_session();
  fake_now = T0 + 10 * DAY;
  gpsp_rtc_wall = fake_now;
  rtc_base_time = T0 - 400 * DAY;
  frame_counter = 123456;
  assert(rtc_current_time() == fake_now);
  /* ... and a state saved now continues from now. */
  assert(rtc_base_time + (s64)((double)frame_counter * GBA_FRAME_SECONDS)
         == (s64)fake_now);

  /* The clock moves with the console, never backwards. */
  fake_now += 60; gpsp_rtc_wall = fake_now;
  assert(rtc_current_time() == fake_now);
  gpsp_rtc_wall = fake_now - 30;                  /* a late reading */
  assert(rtc_current_time() == fake_now);         /* holds still */

  /* Fast-forward (frames far ahead of the clock) cannot run it ahead. */
  frame_counter += 60 * 3600;
  gpsp_rtc_wall = fake_now + 5;
  assert(rtc_current_time() == fake_now + 5);

  /* A link session forces the frame clock on both machines. */
  reset_session();
  rtc_base_time = T0;
  frame_counter = 0;
  gpsp_rtc_wall = T0 + 9 * DAY;
  gpsp_rtc_frames_only = 1;
  assert(rtc_current_time() == (time_t)T0);
  gpsp_rtc_frames_only = 0;

  /* The 1970 base of an uptime clock is replaced by the console's. */
  reset_session();
  fake_now = T0;
  gpsp_rtc_wall = T0;
  rtc_base_time = 5000;
  assert(rtc_current_time() == (time_t)T0);
}

static void fresh_cart(u32 type, u32 banks)
{
  backup_type_reset = type;
  flash_bank_cnt = banks;
  flash_device_id = banks == FLASH_SIZE_128KB ? FLASH_DEVICE_SANYO_128KB
                                              : FLASH_DEVICE_MACRONIX_64KB;
  backup_type_eeprom_guessed = 0;
  detected_rom_sigs = 0;
  is_known_game = false;
  gpsp_force_save_type = GPSP_SAVE_AUTO;
  gpsp_save_size_hint = 0;
}

static void test_save_type(void)
{
  /* Auto, no file: detection is left alone. */
  fresh_cart(BACKUP_FLASH, FLASH_SIZE_64KB);
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_FLASH && flash_bank_cnt == FLASH_SIZE_64KB);

  /* Auto, 131072-byte save, hack says 64 KB flash: 128 KB (gpsp#246). */
  gpsp_save_size_hint = 131072;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_FLASH && flash_bank_cnt == FLASH_SIZE_128KB);
  assert(flash_device_id == FLASH_DEVICE_SANYO_128KB);
  assert(!strcmp(gpsp_backup_name(), "flash128"));

  /* ... with the 16-byte trailer too, and from "nothing found". */
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  gpsp_save_size_hint = 131072 + 16;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_FLASH && flash_bank_cnt == FLASH_SIZE_128KB);

  /* A ROM naming EEPROM and FLASH1M with a 128 KiB file is flash. */
  fresh_cart(BACKUP_EEPROM, FLASH_SIZE_64KB);
  detected_rom_sigs = ROM_SIG_EEPROM | ROM_SIG_FLASH1M;
  gpsp_save_size_hint = 131072;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_FLASH && flash_bank_cnt == FLASH_SIZE_128KB);

  /* Not for a plain EEPROM game, an explicit SRAM game, or a known game. */
  fresh_cart(BACKUP_EEPROM, FLASH_SIZE_64KB);
  detected_rom_sigs = ROM_SIG_EEPROM;
  gpsp_save_size_hint = 131072;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_EEPROM);
  fresh_cart(BACKUP_SRAM, FLASH_SIZE_64KB);
  gpsp_save_size_hint = 131072;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_SRAM);
  fresh_cart(BACKUP_FLASH, FLASH_SIZE_64KB);
  is_known_game = true;
  gpsp_save_size_hint = 131072;
  apply_save_type_choice();
  assert(flash_bank_cnt == FLASH_SIZE_64KB);

  /* A 64 KiB file or a missing file changes nothing. */
  fresh_cart(BACKUP_FLASH, FLASH_SIZE_64KB);
  gpsp_save_size_hint = 65536;
  apply_save_type_choice();
  assert(flash_bank_cnt == FLASH_SIZE_64KB);

  /* The player's choice wins over detection and over the hint. */
  fresh_cart(BACKUP_FLASH, FLASH_SIZE_128KB);
  gpsp_force_save_type = GPSP_SAVE_SRAM;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_SRAM);
  gpsp_force_save_type = GPSP_SAVE_FLASH64;
  gpsp_save_size_hint = 131072;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_FLASH && flash_bank_cnt == FLASH_SIZE_64KB);
  assert(flash_device_id == FLASH_DEVICE_MACRONIX_64KB);
  gpsp_force_save_type = GPSP_SAVE_FLASH128;
  apply_save_type_choice();
  assert(flash_bank_cnt == FLASH_SIZE_128KB);
  gpsp_force_save_type = GPSP_SAVE_EEPROM8K;
  backup_type_eeprom_guessed = 1;
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_EEPROM && !backup_type_eeprom_guessed);
  assert(eeprom_size_forced == EEPROM_8_KBYTE);
  assert(!strcmp(gpsp_backup_name(), "eeprom8k"));
  gpsp_force_save_type = GPSP_SAVE_EEPROM512;
  apply_save_type_choice();
  assert(eeprom_size_forced == EEPROM_512_BYTE);
  /* Back to Auto drops the forced EEPROM size. */
  gpsp_force_save_type = GPSP_SAVE_AUTO;
  apply_save_type_choice();
  assert(eeprom_size_forced == 0);
}

/* A cartridge with no backup chip (gba_over.h FLAGS_NO_BACKUP: Top Gun -
 * Combat Zones): the SRAM/flash region reads 0xFF whatever was written, an
 * EEPROM write does not turn the cart into EEPROM, and nothing else is
 * affected. */
static void test_no_backup(void)
{
  u32 i;
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  load_game_config_over("A2YE");
  assert(backup_type_reset == BACKUP_NONE);
  apply_save_type_choice();
  assert(backup_type_reset == BACKUP_NONE);
  assert(!strcmp(gpsp_backup_name(), "none"));

  backup_type = backup_type_reset;
  memset(gamepak_backup, 0x11, 32 * 1024);
  /* Titus's copy check: a string into SRAM, read back; then a flash ID
   * probe (AA to 5555, 55 to 2AAA, 90 to 5555, read 0 and 1). */
  for (i = 0; i < 8; i++)
    write_backup(i, "TiTus In"[i]);
  for (i = 0; i < 8; i++)
    assert(read_backup(i) == 0xFF);
  write_backup(0x5555, 0xAA);
  write_backup(0x2AAA, 0x55);
  write_backup(0x5555, 0x90);
  assert(read_backup(0) == 0xFF && read_backup(1) == 0xFF);
  write_eeprom(0, 1);
  write_eeprom(0, 1);
  assert(backup_type == BACKUP_NONE);
  assert(gamepak_backup[0] == 0x11);     /* the store never saw a write */

  /* Any other game: a chip, found the usual way. */
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  load_game_config_over("AXVE");
  assert(backup_type_reset != BACKUP_NONE);
}

/* Decompilation / expanded ROM hacks (e.g. 32 MiB pokeemerald-expansion with
 * game code "BPEE") must not inherit hardcoded vanilla idle_loop_target_pc or
 * translation_gate_targets from gba_over.h, while vanilla carts keep them. */
static void test_hack_clears_vanilla_idle_loop(void)
{
  static u8 hdr[0x200];
  gamepak_buffers[0] = hdr;

  /* 1. Vanilla 16 MiB Pokemon Emerald (U): keeps idle_loop_target_pc. */
  memset(hdr, 0, sizeof(hdr));
  hdr[3] = 0xEA; hdr[0xB2] = 0x96;
  memcpy(&hdr[0xA0], "POKEMON EMER", 12);
  memcpy(&hdr[0xAC], "BPEE", 4);
  gamepak_header_nonstandard = false;
  gamepak_size = 16u * 1024u * 1024u;
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  idle_loop_target_pc = 0xFFFFFFFF;
  translation_gate_targets = 0;
  load_game_config_over("BPEE");
  assert(idle_loop_target_pc == 0x80008ce);
  apply_rom_hack_policy("BPEE", SERIAL_MODE_AUTO);
  assert(idle_loop_target_pc == 0x80008ce);
  assert(!require_m1_hle_bios);

  /* 2. Expanded 32 MiB pokeemerald-expansion hack keeping "POKEMON EMER": clears it. */
  gamepak_size = 32u * 1024u * 1024u;
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  idle_loop_target_pc = 0xFFFFFFFF;
  translation_gate_targets = 2;
  load_game_config_over("BPEE");
  assert(idle_loop_target_pc == 0x80008ce);
  apply_rom_hack_policy("BPEE", SERIAL_MODE_AUTO);
  assert(idle_loop_target_pc == 0xFFFFFFFF);
  assert(translation_gate_targets == 0);
  assert(backup_type_reset == BACKUP_FLASH && flash_bank_cnt == FLASH_SIZE_128KB);
  assert(rtc_enabled && require_m1_hle_bios);

  /* 3. Retitled 16 MiB Pokemon Emerald hack: clears it too. */
  gamepak_size = 16u * 1024u * 1024u;
  memcpy(&hdr[0xA0], "POKE MONOMYT", 12);
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  idle_loop_target_pc = 0xFFFFFFFF;
  translation_gate_targets = 1;
  load_game_config_over("BPEE");
  apply_rom_hack_policy("BPEE", SERIAL_MODE_AUTO);
  assert(idle_loop_target_pc == 0xFFFFFFFF);
  assert(translation_gate_targets == 0);

  /* 4. Non-standard header FireRed hack: clears 0x80008b2. */
  memcpy(&hdr[0xA0], "POKEMON FIRE", 12);
  memcpy(&hdr[0xAC], "BPRE", 4);
  gamepak_header_nonstandard = true;
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  idle_loop_target_pc = 0xFFFFFFFF;
  load_game_config_over("BPRE");
  assert(idle_loop_target_pc == 0x80008b2);
  apply_rom_hack_policy("BPRE", SERIAL_MODE_AUTO);
  assert(idle_loop_target_pc == 0xFFFFFFFF);

  gamepak_buffers[0] = NULL;
}

static void init_test_hw(void)
{
  init_memory();
  init_main();
  sound_on = 0;
  reg[CPU_HALT_STATE] = CPU_ACTIVE;
  reg[REG_SLEEP_CYCLES] = 0;
  reg[REG_PC] = 0x08000000;
}

static void put32_le(u8 *p, u32 x)
{
  p[0] = (u8)x;
  p[1] = (u8)(x >> 8);
  p[2] = (u8)(x >> 16);
  p[3] = (u8)(x >> 24);
}

static void test_reg_imc(void)
{
  static u8 st[GBA_STATE_MEM_SIZE];
  u32 n;
  init_test_hw();
  assert(io_read_requires_handler(0x04000800));
  assert(io_read_requires_handler(0x04010800));
  assert(read_memory32(0x04000800) == 0x0D000020u);
  assert(read_memory32(0x04010800) == 0x0D000020u);
  assert(read_memory32(0x04FF0800) == 0x0D000020u);
  assert(read_memory16(0x04000800) == 0x0020u);
  assert(read_memory16(0x04000802) == 0x0D00u);
  assert(read_memory8(0x04000803) == 0x0Du);

  write_memory32(0x04000800, 0x0E000020u);
  assert(read_memory32(0x04000800) == 0x0E000020u);
  assert(read_memory32(0x04020800) == 0x0E000020u);

  /* reg_imc savestate round-trip + I/O mask parity on load. */
  write_ioreg(REG_BG0CNT, 0xFFFFu);
  write_ioreg(REG_BG1CNT, 0xFFFFu);
  write_ioreg(REG_P1CNT, 0xFFFFu);
  n = memory_write_savestate(st + 4) + 5;
  assert(n <= sizeof(st));
  st[n - 1] = 0;
  put32_le(st, n);
  assert(bson_validate_document(st, n, 0, false));
  assert(memory_check_savestate(st));
  write_memory32(0x04000800, 0x0D000020u);
  assert(read_memory32(0x04000800) == 0x0D000020u);
  assert(memory_read_savestate(st));
  assert(read_memory32(0x04000800) == 0x0E000020u);
  assert(read_ioreg(REG_BG0CNT) == 0xDFFFu);
  assert(read_ioreg(REG_BG1CNT) == 0xDFFFu);
  assert(read_ioreg(REG_P1CNT) == 0xC3FFu);

  write_memory8(0x04000803, 0x0Du);
  assert(read_memory32(0x04000800) == 0x0D000020u);

  /* Reset restores 0x0D000020u. */
  write_memory32(0x04000800, 0x0E000020u);
  init_memory();
  assert(read_memory32(0x04000800) == 0x0D000020u);
}

static void test_keycnt_and_sound_regs(void)
{
  static const u32 masked_offs[] = {
    0x008, 0x00A, 0x048, 0x04A, 0x050, 0x052, 0x060, 0x070, 0x07C,
    0x080, 0x082, 0x100, 0x104, 0x108, 0x10C, 0x132
  };
  static const u32 fast_timer_offs[] = { 0x102, 0x106, 0x10A, 0x10E };
  u32 i;
  init_test_hw();

  for (i = 0; i < sizeof(masked_offs) / sizeof(masked_offs[0]); i++)
    assert(io_read_requires_handler(0x04000000u + masked_offs[i]));
  for (i = 0; i < sizeof(fast_timer_offs) / sizeof(fast_timer_offs[0]); i++)
    assert(!io_read_requires_handler(0x04000000u + fast_timer_offs[i]));

  /* KEYCNT (0x04000132): bits 10-13 read 0 on both handler and raw store. */
  write_memory16(0x04000132, 0xFFFFu);
  assert(read_memory16(0x04000132) == 0xC3FFu);
  assert(read_ioreg(REG_P1CNT) == 0xC3FFu);

  /* SOUNDCNT_L ignored while master sound is disabled. */
  write_memory16(0x04000084, 0x0000u);
  write_memory16(0x04000080, 0xFFFFu);
  assert(read_memory16(0x04000080) == 0x0000u);

  /* Enable master sound, then verify SOUNDCNT_L / SOUNDCNT_H masks. */
  write_memory16(0x04000084, 0x0080u);
  write_memory16(0x04000080, 0xFFFFu);
  write_memory16(0x04000082, 0xFFFFu);
  assert(read_memory16(0x04000080) == 0xFF77u);
  assert(read_memory16(0x04000082) == 0x770Fu);
  for (i = 0; i < 4; i++)
    gbc_sound_channel[i].status = GBC_SOUND_LEFTRIGHT;

  /* Disabling master sound clears SOUNDCNT_L and marks all PSG channels inactive. */
  write_memory16(0x04000084, 0x0000u);
  assert(read_memory16(0x04000080) == 0x0000u);
  for (i = 0; i < 4; i++)
    assert(gbc_sound_channel[i].status == GBC_SOUND_INACTIVE);
}

static void test_timer_cascade_immediate(void)
{
  irq_type irq = IRQ_NONE;

  /* 1. Fast prescale+cascade pair (TM2 -> TM3, period 1) halts CPU via CPU_DMA
   * and advances through update_gba(0) without read-time mutation. */
  init_test_hw();
  write_memory16(0x0400010A, 0x0000u);
  write_memory16(0x0400010E, 0x0000u);
  write_memory16(0x04000108, 0xFFFFu);
  write_memory16(0x0400010C, 0x0000u);
  assert(write_io_register16(0x0400010E, 0x0084u) == CPU_ALERT_NONE);
  assert(write_io_register16(0x0400010A, 0x0080u) == CPU_ALERT_HALT);
  assert(reg[CPU_HALT_STATE] == CPU_DMA);
  assert(reg[REG_SLEEP_CYCLES] == (0x80000000u | 1u));
  assert(read_memory16(0x0400010C) == 0u);
  update_gba(0);
  assert(reg[CPU_HALT_STATE] == CPU_ACTIVE);
  assert(read_memory16(0x0400010C) >= 1u);
  assert(read_ioreg(REG_TM3D) == (u16)(-timer[3].count));

  /* 2. TM0 -> TM1 cascade works at default SOUNDCNT_H == 0 (where init_main sets
   * timer[0].direct_sound_channels == TIMER_DS_CHANNEL_BOTH), including multi-overflow. */
  init_test_hw();
  assert(timer[0].direct_sound_channels == TIMER_DS_CHANNEL_BOTH);
  write_memory16(0x04000100, 0xFFFFu); /* TM0 period 1 */
  write_memory16(0x04000104, 0x0000u); /* TM1 reload 0x10000 */
  assert(write_io_register16(0x04000106, 0x0084u) == CPU_ALERT_NONE);
  assert(write_io_register16(0x04000102, 0x0080u) == CPU_ALERT_HALT);
  update_gba(0);
  assert(read_memory16(0x04000104) >= 1u);
  assert(read_ioreg(REG_TM1D) == (u16)(-timer[1].count));
  /* Multi-overflow catch-up: 10 additional cycles -> 10 more TM0 overflows. */
  update_timers(&irq, 10);
  assert(read_memory16(0x04000104) >= 11u);
  assert(read_ioreg(REG_TM1D) == (u16)(-timer[1].count));

  /* 3. 3-stage TM1 -> TM2 -> TM3 multi-overflow catch-up. */
  init_test_hw();
  write_memory16(0x04000104, 0xFFFEu); /* TM1 period = 2 */
  write_memory16(0x04000108, 0xFFFEu); /* TM2 reload = 2 */
  write_memory16(0x0400010C, 0x0000u); /* TM3 reload = 0x10000 */
  assert(write_io_register16(0x0400010E, 0x0084u) == CPU_ALERT_NONE);
  assert(write_io_register16(0x0400010A, 0x0084u) == CPU_ALERT_NONE);
  assert(write_io_register16(0x04000106, 0x0080u) == CPU_ALERT_HALT);
  update_gba(0);
  /* execute_cycles stayed at 960 (not shrunk by TIMER_CASCADE), so update_gba(0)
   * ran 960 + 2 = 962 cycles = 481 TM1 ticks -> TM2 has count=1.
   * First 10 cycles = 5 TM1 overflows -> TM2 (count=1, reload=2) overflows 3 times
   * (leaving count=2) -> TM3 increments by 3.
   * Second 10 cycles = 5 TM1 overflows -> TM2 (count=2, reload=2) overflows 2 times
   * (leaving count=1) -> TM3 increments by 2. */
  u16 tm3_before = read_memory16(0x0400010C);
  assert(timer[1].count == 2 && timer[2].count == 1);
  update_timers(&irq, 10);
  assert(read_memory16(0x0400010C) == (u16)(tm3_before + 3u));
  assert(timer[1].count == 2 && timer[2].count == 2);
  update_timers(&irq, 10);
  assert(read_memory16(0x0400010C) == (u16)(tm3_before + 5u));
  assert(timer[1].count == 2 && timer[2].count == 1);
  assert(read_ioreg(REG_TM1D) == (u16)(-timer[1].count));
  assert(read_ioreg(REG_TM2D) == (u16)(-timer[2].count));
  assert(read_ioreg(REG_TM3D) == (u16)(-timer[3].count));

  /* 4. Starting a short prescale timer mid-slice requests CPU_ALERT_HALT (while
   * keeping CPU_ACTIVE) without mutating execute_cycles; startup+1 clamps cleanly
   * to reload (never 0xFFFF); mid-run reload writes don't corrupt live reads; and
   * stopping a timer latches its live counter into REG_TMXD. */
  init_test_hw();
  execute_cycles = 960;
  reg[REG_IO_CYC] = 860; /* elapsed = 100 */
  write_memory16(0x04000100, 0xFF00u); /* TM0 reload = 0x100 (256 < 960) */
  assert(write_io_register16(0x04000102, 0x0080u) == CPU_ALERT_HALT);
  assert(reg[CPU_HALT_STATE] == CPU_ACTIVE);
  assert(execute_cycles == 960); /* never shrunk mid-slice */
  assert(read_memory16(0x04000100) == 0xFF00u); /* startup=1 clamped to active_period */

  /* Mid-run reload change must not clamp live counter reads; stop latches value. */
  init_test_hw();
  execute_cycles = 960;
  reg[REG_IO_CYC] = 960; /* elapsed = 0 */
  write_memory16(0x04000100, 0x0000u); /* TM0 reload = 0x10000, prescale 1 */
  assert(write_io_register16(0x04000102, 0x0080u) == CPU_ALERT_NONE);
  assert(read_memory16(0x04000100) == 0x0000u); /* never 0xFFFF */
  reg[REG_IO_CYC] = 659; /* elapsed = 301 -> 300 ticks after 1-cycle startup */
  write_memory16(0x04000100, 0xFF00u); /* change reload latch mid-run */
  assert(read_memory16(0x04000100) == 300u); /* unaffected by new reload latch */
  assert(write_io_register16(0x04000102, 0x0000u) == CPU_ALERT_NONE); /* stop */
  assert(read_memory16(0x04000100) == 300u); /* latched on stop */
}

static void test_oam_and_obj_vram_8bit_ignore(void)
{
  init_test_hw();

  /* Modes 0-2: 8-bit OBJ VRAM (>= 0x10000) ignored, BG VRAM (< 0x10000) duplicated. */
  write_memory16(0x04000000, 0x0000u);
  write_memory8(0x06000000, 0x5Au);
  assert(read_memory16(0x06000000) == 0x5A5Au);
  write_memory8(0x06010000, 0xA5u);
  assert(read_memory16(0x06010000) == 0x0000u);
  write_memory8(0x06018000, 0xA5u);
  assert(read_memory16(0x06010000) == 0x0000u);

  /* Bitmap modes 3-5: 8-bit writes allowed < 0x14000, ignored >= 0x14000. */
  write_memory16(0x04000000, 0x0003u);
  write_memory8(0x06010000, 0x3Cu);
  assert(read_memory16(0x06010000) == 0x3C3Cu);
  write_memory8(0x06014000, 0x7Eu);
  assert(read_memory16(0x06014000) == 0x0000u);

  /* 8-bit OAM writes ignored; 16-bit OAM writes succeed. */
  write_memory8(0x07000000, 0x12u);
  assert(read_memory16(0x07000000) == 0x0000u);
  write_memory16(0x07000000, 0x1234u);
  assert(read_memory16(0x07000000) == 0x1234u);
}

static void test_flash_and_unaligned_scan(void)
{
  static u8 buf0[0x1000];
  static u8 buf1[0x1000];

  /* Single-byte 0xF0 exit from FLASH_ID_MODE + mirrored ID reads. */
  init_test_hw();
  backup_type = BACKUP_FLASH;
  flash_bank_cnt = FLASH_SIZE_128KB;
  flash_device_id = FLASH_DEVICE_SANYO_128KB;
  flash_mode = FLASH_BASE_MODE;
  flash_command_position = 0;

  write_backup(0x5555, 0xAA);
  write_backup(0x2AAA, 0x55);
  write_backup(0x5555, 0x90);
  assert(flash_mode == FLASH_ID_MODE);
  assert(read_backup(0x0000) == FLASH_MANUFACTURER_SANYO);
  assert(read_backup(0x0001) == FLASH_DEVICE_SANYO_128KB);
  assert(read_backup(0x0002) == FLASH_MANUFACTURER_SANYO);
  assert(read_backup(0x0003) == FLASH_DEVICE_SANYO_128KB);
  write_backup(0x0000, 0xF0);
  assert(flash_mode == FLASH_BASE_MODE);
  assert(flash_command_position == 0);

  /* Signature without 3 trailing digits is ignored; with 3 digits matches. */
  memset(buf0, 0xFF, sizeof(buf0));
  memcpy(&buf0[0x100], "FLASH1M_V", 9);
  assert(rom_scan_signatures(buf0, sizeof(buf0)) == 0);
  memcpy(&buf0[0x100], "FLASH1M_V103", 12);
  assert(rom_scan_signatures(buf0, sizeof(buf0)) == ROM_SIG_FLASH1M);

  /* 1. Unaligned FLASH1M_V103 in buffer 1 beats weak EEPROM_V124 in buffer 0
   * for Pokemon-family ROMs even when <= 16 MiB. */
  memset(buf0, 0xFF, sizeof(buf0));
  memset(buf1, 0xFF, sizeof(buf1));
  memcpy(&buf0[0xA0], "POKEMON", 7);
  memcpy(&buf0[0x100], "EEPROM_V124", 11);
  memcpy(&buf1[0x101], "FLASH1M_V103", 12); /* unaligned (+1) */
  gamepak_buffers[0] = buf0;
  gamepak_buffers[1] = buf1;
  gamepak_buffer_count = 2;
  gamepak_size = gamepak_buffer_blocksize + sizeof(buf1);
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  detect_backup_subcircuit(buf0, sizeof(buf0));
  assert(backup_type_reset == BACKUP_FLASH);
  assert(flash_bank_cnt == FLASH_SIZE_128KB);

  /* 2. Commercial <=16 MiB non-Pokemon EEPROM ROM skips multi-block scan. */
  memset(&buf0[0xA0], 0xFF, 7);
  fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
  detect_backup_subcircuit(buf0, sizeof(buf0));
  assert(backup_type_reset == BACKUP_EEPROM);

  /* 3. Expanded >16 MiB non-Pokemon ROM scans later blocks for FLASH1M_V. */
  {
    u8 *buf1_big = malloc(gamepak_buffer_blocksize);
    assert(buf1_big != NULL);
    memset(buf1_big, 0xFF, gamepak_buffer_blocksize);
    memcpy(&buf1_big[0x101], "FLASH1M_V103", 12);
    gamepak_buffers[1] = buf1_big;
    gamepak_size = 32u * 1024u * 1024u;
    fresh_cart(BACKUP_UNKN, FLASH_SIZE_64KB);
    detect_backup_subcircuit(buf0, sizeof(buf0));
    assert(backup_type_reset == BACKUP_FLASH);
    assert(flash_bank_cnt == FLASH_SIZE_128KB);
    free(buf1_big);
  }
  gamepak_buffers[0] = NULL;
  gamepak_buffers[1] = NULL;
  gamepak_buffer_count = 0;
  gamepak_size = 0;
}

int main(void)
{
  test_clock();
  test_save_type();
  test_no_backup();
  test_hack_clears_vanilla_idle_loop();
  test_reg_imc();
  test_keycnt_and_sound_regs();
  test_timer_cascade_immediate();
  test_oam_and_obj_vram_8bit_ignore();
  test_flash_and_unaligned_scan();
  puts("ok");
  return 0;
}
