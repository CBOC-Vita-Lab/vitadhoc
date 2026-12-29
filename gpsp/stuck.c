/* stuck.c -- one log block when the game has stopped (GPL-2.0-or-later, as gpSP).
 *
 * A guest that ran wild or locked up looks the same to a player whatever the
 * cause: a frozen picture and a looping sound.  After three seconds of one of
 * these the frontend writes what the machine looks like, so that a log settles
 * what a description cannot:
 *
 *   irq_blocked  an enabled interrupt is pending and the CPU does not take it
 *                (IME off or the CPSR's I bit): the game's vertical blank
 *                handler no longer runs
 *   dead_loop    no interrupt can come at all and the CPU stays in one place
 *   smc_storm    more than 1000 code writes a frame: the recompiler does
 *                nothing else and the game crawls
 *
 * gpsp_stuck_frame() after every emulated frame: a few compares.  A report is
 * only text: nothing is changed, and a game that means to sit still (an error
 * screen) costs at most STUCK_REPORTS of them. */
#include "common.h"

#define STUCK_FRAMES  180
#define STUCK_REPORTS 3
#define STUCK_STORM   1000

extern timer_type timer[4];
extern u32 gpsp_jit_counters(u32 *out, u32 n) __attribute__((weak));
extern u32 gpsp_xlat_trail(u32 *pc, u32 *frame, u32 n) __attribute__((weak));
extern u32 ram_alias_blocks __attribute__((weak));
extern u32 ram_alias_peak __attribute__((weak));
extern u32 ram_alias_full __attribute__((weak));
extern u32 badjump_recoveries __attribute__((weak));
extern u32 badjump_last_pc __attribute__((weak));

static struct
{
  u32 blocked, dead, storm;    /* frames in a row */
  u32 pc, smc, frame, reports, told;
} stuck;

/* A new game (libretro.c).  This call is also what links the file: the
 * frontend's references are weak and take nothing out of an archive. */
void gpsp_stuck_reset(void)
{
  memset(&stuck, 0, sizeof(stuck));
}

/* 0, or the reason (1 irq_blocked, 2 dead_loop, 3 smc_storm) once per stop. */
u32 gpsp_stuck_frame(void)
{
  u32 ie = read_ioreg(REG_IE) & 0x3FFF;
  u32 pending = ie & read_ioreg(REG_IF);
  u32 masked = !(read_ioreg(REG_IME) & 1) || (reg[REG_CPSR] & 0x80);
  u32 smc = flush_ram_smc;
  u32 why = 0;

  if (frame_counter < stuck.frame)     /* a reset, a rewind */
    gpsp_stuck_reset();
  stuck.frame = frame_counter;
  stuck.blocked = (pending && masked) ? stuck.blocked + 1 : 0;
  stuck.dead = (masked && !pending && (reg[REG_PC] >> 6) == (stuck.pc >> 6) &&
                reg[CPU_HALT_STATE] == CPU_ACTIVE) ? stuck.dead + 1 : 0;
  stuck.storm = (smc - stuck.smc > STUCK_STORM) ? stuck.storm + 1 : 0;
  stuck.pc = reg[REG_PC];
  stuck.smc = smc;

  if (stuck.blocked >= STUCK_FRAMES)
    why = 1;
  else if (stuck.dead >= STUCK_FRAMES)
    why = 2;
  else if (stuck.storm >= STUCK_FRAMES)
    why = 3;
  if (!why)
    stuck.told = 0;
  else if (stuck.told || stuck.reports >= STUCK_REPORTS)
    return 0;
  else {
    stuck.told = 1;
    stuck.reports++;
  }
  return why;
}

static u32 stuck_word(u32 a)
{
  const u8 *page = memory_map_read[(a & 0x0FFFFFFF) >> 15];
  return page ? readaddress32(page, a & 0x7FFC) : 0xFFFFFFFFu;
}

/* The report, one line a call (line 0, 1, ...); 0 when there is no more. */
u32 gpsp_stuck_line(u32 why, u32 line, char *buf, u32 cap)
{
  static const char *const name[4] = { "?", "irq_blocked", "dead_loop", "smc_storm" };
  u32 pc = reg[REG_PC], i;
  int n = 0;

  switch (line)
  {
    case 0:
      return snprintf(buf, cap, "gba_stuck why=%s frame=%u pc=%08x lr=%08x "
       "sp=%08x cpsr=%08x mode=%x halt=%u ie=%04x if=%04x ime=%x dispcnt=%04x "
       "dispstat=%04x vcount=%u bios=%s", name[why & 3], (unsigned)frame_counter,
       (unsigned)pc, (unsigned)reg[REG_LR], (unsigned)reg[REG_SP],
       (unsigned)reg[REG_CPSR], (unsigned)reg[CPU_MODE],
       (unsigned)reg[CPU_HALT_STATE], read_ioreg(REG_IE), read_ioreg(REG_IF),
       read_ioreg(REG_IME), read_ioreg(REG_DISPCNT), read_ioreg(REG_DISPSTAT),
       read_ioreg(REG_VCOUNT),
       memcmp(bios_rom, open_gba_bios_rom, 64) ? "own" : "open") > 0;
    case 1:
      n = snprintf(buf, cap, "gba_stuck_regs");
      for (i = 0; i < 13 && n > 0 && n < (int)cap; i++)
        n += snprintf(buf + n, cap - n, " %08x", (unsigned)reg[i]);
      if (n > 0 && n < (int)cap)
        n += snprintf(buf + n, cap - n, " code@pc=");
      for (i = 0; i < 4 && n > 0 && n < (int)cap; i++)
        n += snprintf(buf + n, cap - n, "%s%08x", i ? "," : "",
                      (unsigned)stuck_word((pc & ~3u) + 4 * i));
      return n > 0;
    case 2:
      n = snprintf(buf, cap, "gba_stuck_dma");
      for (i = 0; i < DMA_CHAN_CNT && n > 0 && n < (int)cap; i++)
        n += snprintf(buf + n, cap - n, " %u:%04x,%u,%08x>%08x+%x", (unsigned)i,
                      read_ioreg(REG_DMA0CNT_H + i * 6),
                      (unsigned)dma[i].start_type,
                      (unsigned)dma[i].source_address,
                      (unsigned)dma[i].dest_address, (unsigned)dma[i].length);
      return n > 0;
    case 3:
      return snprintf(buf, cap, "gba_stuck_sound on=%u cnt_h=%04x "
       "fifo_a=%u,%u fifo_b=%u,%u tm0=%u,%d,%u tm1=%u,%d,%u",
       (unsigned)sound_on, read_ioreg(REG_SOUNDCNT_H),
       (unsigned)direct_sound_channel[0].status,
       (unsigned)((direct_sound_channel[0].fifo_top -
                   direct_sound_channel[0].fifo_base) & 31),
       (unsigned)direct_sound_channel[1].status,
       (unsigned)((direct_sound_channel[1].fifo_top -
                   direct_sound_channel[1].fifo_base) & 31),
       (unsigned)timer[0].status, (int)timer[0].count, (unsigned)timer[0].reload,
       (unsigned)timer[1].status, (int)timer[1].count,
       (unsigned)timer[1].reload) > 0;
    case 4:
    {
      u32 c[16] = { 0 };
      if (gpsp_jit_counters)
        gpsp_jit_counters(c, 16);
      return snprintf(buf, cap, "gba_stuck_jit blocks=%u ram_flush=%u "
       "rom_flush=%u smc=%u revived=%u reclaims=%u mirror=%u/%u/%u "
       "bad_jumps=%u last_bad=%08x", (unsigned)(c[0] + c[1]), (unsigned)c[4],
       (unsigned)c[5], (unsigned)c[6], (unsigned)c[8], (unsigned)c[13],
       &ram_alias_blocks ? (unsigned)ram_alias_blocks : 0,
       &ram_alias_peak ? (unsigned)ram_alias_peak : 0,
       &ram_alias_full ? (unsigned)ram_alias_full : 0,
       &badjump_recoveries ? (unsigned)badjump_recoveries : 0,
       &badjump_last_pc ? (unsigned)badjump_last_pc : 0) > 0;
    }
    case 5:
    {
      /* The code reached for the first time last: the way into the trouble. */
      u32 tpc[16], tf[16], k = 0;
      if (gpsp_xlat_trail)
        k = gpsp_xlat_trail(tpc, tf, 16);
      if (!k)
        return 0;
      n = snprintf(buf, cap, "gba_stuck_trail");
      for (i = 0; i < k && n > 0 && n < (int)cap; i++)
        n += snprintf(buf + n, cap - n, " %u:%08x", (unsigned)tf[i],
                      (unsigned)tpc[i]);
      return n > 0;
    }
    default:
      return 0;
  }
}
