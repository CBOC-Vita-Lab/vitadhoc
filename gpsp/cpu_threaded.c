/* gameplaySP
 *
 * Copyright (C) 2006 Exophase <exophase@gmail.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

// Not-so-important todo:
// - stm reglist writeback when base is in the list needs adjustment
// - block memory needs psr swapping and user mode reg swapping

#include "common.h"
#include "drprof.h"   /* DRPROF_TWIN hooks; no-ops otherwise */
#ifdef SMC_RETIRE_WINDOW
static u32 smc_max_extent[2];   /* see ramtag_note_extent */
/* The short window is exact only if EVERY live RAM block had its extent
 * noted (ramtag_note_extent) since the last full RAM flush.  Extents are only
 * noted while smc_partial_active, so the window is ARMED by a full RAM flush
 * taken while partial retirement is active (activation always takes one) and
 * disarmed whenever partial retirement is switched off.  Disarmed = the
 * original MAX_BLOCK_SIZE*4 walk. */
static u32 smc_window_armed;
/* Blocks found live and overlapping the write in [lo-4KiB, lo-span): must
 * stay 0.  Counted by the SMC_RETIRE_WINDOW_CHECK build (and the twin). */
u32 smc_window_violations;
#endif
#include "gpsp_profile.h"   /* named build profiles + illegal-flag rejection */
#if defined(VITA)
#include <psp2/kernel/sysmem.h>
#ifdef __vita__
#include <psp2/kernel/processmgr.h>   /* sceKernelGetProcessTimeLow (jd_*) */
#endif
#include <stdio.h>
#elif defined(PS2)
#include <kernel.h>
#endif
#if defined(RUNTIME_JIT_CACHE)
#include <malloc.h>   /* memalign */
#include <stdint.h>   /* uintptr_t */
#endif

u8 *last_rom_translation_ptr = NULL;
u8 *last_ram_translation_ptr = NULL;

#if defined(MMAP_JIT_CACHE)
u8* rom_translation_cache;
u8* ram_translation_cache;
u8 *rom_translation_ptr;
u8 *ram_translation_ptr;
#elif defined(VITA)
u8* rom_translation_cache;
u8* ram_translation_cache;
u8 *rom_translation_ptr;
u8 *ram_translation_ptr;
int sceBlock;
#elif defined(_3DS) 
u8* rom_translation_cache_ptr;
u8* ram_translation_cache_ptr;
u8 *rom_translation_ptr = rom_translation_cache;
u8 *ram_translation_ptr = ram_translation_cache;
#elif defined(RUNTIME_JIT_CACHE)
/* The SMALL tier lives in the stub file's .bss exactly where the fixed-size
 * arrays used to; these pointers start there and move only if startup
 * allocates the LARGE tier (dynarec_select_translation_caches, below). */
extern u8 rom_translation_cache_static[ROM_TRANSLATION_CACHE_SIZE];
extern u8 ram_translation_cache_static[RAM_TRANSLATION_CACHE_SIZE];
u8 *rom_translation_cache = rom_translation_cache_static;
u8 *ram_translation_cache = ram_translation_cache_static;
u32 rom_translation_cache_size = ROM_TRANSLATION_CACHE_SIZE;
u32 ram_translation_cache_size = RAM_TRANSLATION_CACHE_SIZE;
u8 *rom_translation_ptr = rom_translation_cache_static;
u8 *ram_translation_ptr = ram_translation_cache_static;
#else
u8 *rom_translation_ptr = rom_translation_cache;
u8 *ram_translation_ptr = ram_translation_cache;
#endif
/* Note, see stub files for more cache definitions */

u32 iwram_code_min = ~0U;
u32 iwram_code_max =  0U;
u32 ewram_code_min = ~0U;
u32 ewram_code_max =  0U;

#define INITIAL_ROM_WATERMARK   16   // To avoid NULL aliasing
u32 rom_cache_watermark = INITIAL_ROM_WATERMARK;
#ifdef IRQ_IO_FAST
/* IRQ_IO_FAST=1 (build) + irq_io_fast (run time, read when the emitter
 * builds its stubs: set it before the game loads; harness `irq_io_fast = 1`).
 * mips/mips_emit.h, the region-4 store stub.  Default 0: the stub is byte
 * for byte the one it always was. */
#ifndef IRQ_IO_FAST_DEFAULT
#define IRQ_IO_FAST_DEFAULT 0
#endif
u32 irq_io_fast = IRQ_IO_FAST_DEFAULT;
#endif

u8 *bios_swi_entrypoint = NULL;

// Contains an offset table to rom_translation cache area
// It features a chaining linked list for collisions
// The rom area has a small header section that contains:
//  - PC value for the entry
//  - Offset to the next entry (if any)
typedef struct
{
  u32 pc_value;
  u32 next_entry;
} hashhdr_type;

u32 rom_branch_hash[ROM_BRANCH_HASH_SIZE];

typedef struct
{
  u8 *block_offset;
  u16 flag_data;
  u8 condition;
  u8 update_cycles;
} block_data_type;

typedef struct
{
  u32 branch_target;
  u8 *branch_source;
} block_exit_type;

// Div (6) and DivArm (7)
#define is_div_swi(swinum) (((swinum) & 0xFE) == 0x06)

#define arm_decode_data_proc_reg(opcode)                                      \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 rm = opcode & 0x0F                                                      \

#define arm_decode_data_proc_imm(opcode)                                      \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 imm = opcode & 0xFF;                                                    \
  u32 imm_ror = ((opcode >> 8) & 0x0F) * 2                                    \

#define arm_decode_psr_reg(opcode)                                            \
  u32 psr_pfield = ((opcode >> 16) & 1) | ((opcode >> 18) & 2);               \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 rm = opcode & 0x0F                                                      \

#define arm_decode_psr_imm(opcode)                                            \
  u32 psr_pfield = ((opcode >> 16) & 1) | ((opcode >> 18) & 2);               \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 imm = opcode & 0xFF;                                                    \
  u32 imm_ror = ((opcode >> 8) & 0x0F) * 2                                    \

#define arm_decode_branchx(opcode)                                            \
  u32 rn = opcode & 0x0F                                                      \

#define arm_decode_multiply()                                                 \
  u32 rd = (opcode >> 16) & 0x0F;                                             \
  u32 rn = (opcode >> 12) & 0x0F;                                             \
  u32 rs = (opcode >> 8) & 0x0F;                                              \
  u32 rm = opcode & 0x0F                                                      \

#define arm_decode_multiply_long()                                            \
  u32 rdhi = (opcode >> 16) & 0x0F;                                           \
  u32 rdlo = (opcode >> 12) & 0x0F;                                           \
  u32 rs = (opcode >> 8) & 0x0F;                                              \
  u32 rm = opcode & 0x0F                                                      \

#define arm_decode_swap()                                                     \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 rm = opcode & 0x0F                                                      \

#define arm_decode_half_trans_r()                                             \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 rm = opcode & 0x0F                                                      \

#define arm_decode_half_trans_of()                                            \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 offset = ((opcode >> 4) & 0xF0) | (opcode & 0x0F)                       \

#define arm_decode_data_trans_imm()                                           \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 offset = opcode & 0x0FFF                                                \

#define arm_decode_data_trans_reg()                                           \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 rd = (opcode >> 12) & 0x0F;                                             \
  u32 rm = opcode & 0x0F                                                      \

#define arm_decode_block_trans()                                              \
  u32 rn = (opcode >> 16) & 0x0F;                                             \
  u32 reg_list = opcode & 0xFFFF                                              \

#define arm_decode_branch()                                                   \
  s32 offset = ((s32)((u32)(opcode << 8))) >> 6                               \

#define thumb_decode_shift()                                                  \
  u32 imm = (opcode >> 6) & 0x1F;                                             \
  u32 rs = (opcode >> 3) & 0x07;                                              \
  u32 rd = opcode & 0x07                                                      \

#define thumb_decode_add_sub()                                                \
  u32 rn = (opcode >> 6) & 0x07;                                              \
  u32 rs = (opcode >> 3) & 0x07;                                              \
  u32 rd = opcode & 0x07                                                      \

#define thumb_decode_add_sub_imm()                                            \
  u32 imm = (opcode >> 6) & 0x07;                                             \
  u32 rs = (opcode >> 3) & 0x07;                                              \
  u32 rd = opcode & 0x07                                                      \

#define thumb_decode_imm()                                                    \
  u32 imm = opcode & 0xFF                                                     \

#define thumb_decode_alu_op()                                                 \
  u32 rs = (opcode >> 3) & 0x07;                                              \
  u32 rd = opcode & 0x07                                                      \

#define thumb_decode_hireg_op()                                               \
  u32 rs = (opcode >> 3) & 0x0F;                                              \
  u32 rd = ((opcode >> 4) & 0x08) | (opcode & 0x07)                           \

#define thumb_decode_mem_reg()                                                \
  u32 ro = (opcode >> 6) & 0x07;                                              \
  u32 rb = (opcode >> 3) & 0x07;                                              \
  u32 rd = opcode & 0x07                                                      \

#define thumb_decode_mem_imm()                                                \
  u32 imm = (opcode >> 6) & 0x1F;                                             \
  u32 rb = (opcode >> 3) & 0x07;                                              \
  u32 rd = opcode & 0x07                                                      \

#define thumb_decode_add_sp()                                                 \
  u32 imm = opcode & 0x7F                                                     \

#define thumb_decode_rlist()                                                  \
  u32 reg_list = opcode & 0xFF                                                \

#define thumb_decode_branch_cond()                                            \
  s32 offset = (s8)(opcode & 0xFF)                                            \

#define thumb_decode_branch()                                                 \
  u32 offset = opcode & 0x07FF                                                \

#if defined(ARM_ARCH)
/* Per-cache sorted side tables mapping host LR (return address after memory
 * load/store BLX) to guest PC, eliminating inline PC literals so all fast
 * load/store stubs return via plain `bx lr` without Cortex-A9 RAS mispredicts. */
static void arm_mem_pc_record(const u8 *lr_ptr, u32 guest_pc, bool ram_region);
static void arm_mem_pc_reset_rom(void);
static void arm_mem_pc_truncate_rom(u32 watermark);
static void arm_mem_pc_reset_ram(void);
#if defined(SMC_RANGE) && SMC_RANGE
static u32  arm_mem_pc_mark_ram(void);
static void arm_mem_pc_rewind_ram(u32 mark);
#endif
static bool arm_rom_mem_pc_near_full(void);
u32 function_cc arm_lookup_mem_pc(u32 host_lr);

#define ARM_MEM_PC_RESET_ROM()         arm_mem_pc_reset_rom()
#define ARM_MEM_PC_TRUNCATE_ROM(wm)    arm_mem_pc_truncate_rom((wm))
#define ARM_MEM_PC_RESET_RAM()         arm_mem_pc_reset_ram()
#define ARM_MEM_PC_MARK_RAM()          arm_mem_pc_mark_ram()
#define ARM_MEM_PC_REWIND_RAM(m)       arm_mem_pc_rewind_ram((m))
#define ARM_ROM_MEM_PC_NEAR_FULL()     arm_rom_mem_pc_near_full()
#else
#define ARM_MEM_PC_RESET_ROM()         do { } while (0)
#define ARM_MEM_PC_TRUNCATE_ROM(wm)    do { (void)(wm); } while (0)
#define ARM_MEM_PC_RESET_RAM()         do { } while (0)
#define ARM_MEM_PC_MARK_RAM()          (0u)
#define ARM_MEM_PC_REWIND_RAM(m)       do { (void)(m); } while (0)
#define ARM_ROM_MEM_PC_NEAR_FULL()     (0)
#endif

/* Include the right emitter headers */
#if defined(MIPS_ARCH)
  #include "mips/mips_emit.h"
#elif defined(ARM_ARCH)
  #include "arm/arm_emit.h"
#elif defined(ARM64_ARCH)
  #include "arm/arm64_emit.h"
#else
  #include "x86/x86_emit.h"
#endif

/* JIT_CODE_DISCIPLINE (docs/JIT-CODE-DISCIPLINE.md): zones, one writer API,
 * one publish point.  Every macro it adds expands to the original code when
 * the switch is off. */
#include "jit_code.h"

/* Only the MIPS emitter needs a larger private entry for SMC retirement.
 * Other emitters use the ordinary block prologue for RAM and ROM blocks. */
#ifndef ram_block_prologue_size
#define ram_block_prologue_size block_prologue_size
#endif

/* WP0: per-frame tail instrumentation.  Always-on monotonic counters (a few
 * increments per translated block or per flush, never on an execution path);
 * the frontend reads them through gpsp_jit_counters() and logs the delta per
 * frame.  [0] blocks translated (ARM), [1] blocks translated (Thumb),
 * [2] icache/VM-domain sync calls, [3] bytes those syncs covered,
 * [4] RAM cache flushes, [5] ROM cache flushes, [6] RAM flushes caused by a
 * code write (SMC). */
/* SMC_RANGE (docs/TECHNICAL.md "Version 1.4: SMC without whole-cache
 * flushes") adds slots 7..15; the first seven keep their meaning, except that
 * with smc_partial on [4] counts only the flushes that DISCARD RAM code (the
 * tag-only flushes that replace the others are [7]):
 * [7] tag-only RAM flushes (the full-flush build's RAM flushes, re-enacted on
 *     the tags while the code is kept), [8] blocks revived (a translation the
 *     full-flush build would have made, served from kept code), [9] RAM block
 *     translations the full-flush build would have made (= the full-flush
 *     build's RAM part of [0]+[1]: identical in both modes), [10] kept blocks
 *     whose links were re-pointed, [11] VM-domain syncs of re-pointed links
 *     (also counted in [2]), [12] kept translations dropped because their
 *     guest source changed, [13] RAM code reclaims (kept code thrown away for
 *     room), [14] dispatch-cache hits (lookups avoided), [15] dispatch-cache
 *     fills (lookups through the C dispatcher that could be cached). */
#define JCTR_N 16
static u32 jctr[JCTR_N];
#define JCTR(i) (jctr[i]++)
#define JCTR_SYNC(b, e) do { jctr[2]++; jctr[3] += (u32)((char *)(e) - (char *)(b)); } while (0)
u32 gpsp_jit_counters(u32 *out, u32 n)
{
  u32 i;
  for (i = 0; i < n && i < JCTR_N; i++)
    out[i] = jctr[i];
#if defined(GPSP_DCACHE) && GPSP_DCACHE
  {
    extern u32 adc_hits;   /* incremented by arm_stub.S */
    if (n > 14)
      out[14] = adc_hits;
  }
#endif
  return JCTR_N;
}

/* WORST-FRAME DIAGNOSTIC (vita_jit_worst EVT line, gpsp_jit_worst_line).
 * Per GBA frame: blocks translated because the guest asked for them (demand,
 * translate_depth 1) vs because a block's exit pointed at them (speculative,
 * depth >= 2), publish syncs and the microseconds in them, the microseconds
 * the outermost translations took, and the ROM pages the translations pulled
 * in.  Everything is touched only on the translating path (a few adds per
 * block, two clock reads per top-level translation and per sync), never on an
 * execution path or in a lookup that hits, so an idle game pays nothing.  A
 * frame is closed when the first event of the next one arrives; the window
 * keeps the frame with the most time (translation + sync), its own totals,
 * and is emptied when the frontend reads it. */
#if defined(VITA) && defined(__vita__)
#define JD_NOW_US() ((u32)sceKernelGetProcessTimeLow())
#elif defined(PSP)
#define JD_NOW_US() ((u32)sceKernelGetSystemTimeLow())
#else
#include <time.h>
static u32 jd_now_us(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (u32)(ts.tv_sec * 1000000u + ts.tv_nsec / 1000u);
}
#define JD_NOW_US() jd_now_us()
#endif
/* Lazy exits (below, GPSP_LAZY_EXITS): the switches and the window's counts
 * live here so every build has them. */
u32 jit_lazy_exits = 0;          /* default OFF: see docs/TECHNICAL.md; the frontend sets it before load */
u32 jit_lazy_budget = 0;         /* speculative translations per outermost lookup */
u32 lz_islands, lz_resolved;     /* islands made / exits taken the first time */
static u32 jd_lz_i0, jd_lz_r0;
void gpsp_jit_lazy_set(u32 on, u32 budget)
{
  jit_lazy_exits = on ? 1 : 0;
  jit_lazy_budget = budget;
}
typedef struct {
  u32 frame, demand, spec, syncs, sync_us, sync_bytes, xlat_us, pages, tops;
} jd_frame_t;
static jd_frame_t jd_cur, jd_worst;
static u32 jd_win_demand, jd_win_spec, jd_win_syncs, jd_win_sync_us,
           jd_win_xlat_us, jd_win_pages, jd_win_frames;
static u32 jd_cap_told;
static u32 jd_xlat_t0, jd_pages0;
static inline void jd_close(void)
{
  u32 cost = jd_cur.xlat_us + jd_cur.sync_us;
  if (!jd_cur.demand && !jd_cur.spec && !jd_cur.syncs)
    return;
  jd_win_frames++;
  jd_win_demand += jd_cur.demand;  jd_win_spec += jd_cur.spec;
  jd_win_syncs += jd_cur.syncs;    jd_win_sync_us += jd_cur.sync_us;
  jd_win_xlat_us += jd_cur.xlat_us; jd_win_pages += jd_cur.pages;
  if (cost >= jd_worst.xlat_us + jd_worst.sync_us)
    jd_worst = jd_cur;
}
static inline jd_frame_t *jd_frame(void)
{
  if (jd_cur.frame != frame_counter) {
    jd_close();
    memset(&jd_cur, 0, sizeof(jd_cur));
    jd_cur.frame = frame_counter;
  }
  return &jd_cur;
}
#define JD_BLOCK(depth) do { jd_frame_t *f_ = jd_frame();                     \
  if ((depth) <= 1) f_->demand++; else f_->spec++; } while (0)
#define JD_SYNC_BEGIN() u32 jd_t0_ = JD_NOW_US()
#define JD_SYNC_END(b, e) do { jd_frame_t *f_ = jd_frame(); f_->syncs++;      \
  f_->sync_bytes += (u32)((char *)(e) - (char *)(b));                         \
  f_->sync_us += JD_NOW_US() - jd_t0_; } while (0)
/* Fills buf with one EVT body for the window just ended and starts the next
 * (the frontend calls it once per window; main_vita.c).  Returns its length,
 * 0 when nothing was translated this window. */
extern u32 gamepak_page_loads;
extern const char *gamepak_cap_reason;
u32 gpsp_jit_worst_line(char *buf, u32 cap)
{
  int n;
  jd_close();
  memset(&jd_cur, 0, sizeof(jd_cur));
  jd_cur.frame = ~0u;
  if (!jd_win_frames) {
    memset(&jd_worst, 0, sizeof(jd_worst));
    return 0;
  }
  n = snprintf(buf, cap,
    "vita_jit_worst frame=%u demand=%u spec=%u syncs=%u sync_us=%u "
    "sync_kb=%u xlat_us=%u xlat_pages=%u | win frames=%u demand=%u spec=%u "
    "syncs=%u sync_us=%u xlat_us=%u xlat_pages=%u pages_total=%u lazy=%u "
    "islands=%u resolved=%u%s%s",
    jd_worst.frame, jd_worst.demand, jd_worst.spec, jd_worst.syncs,
    jd_worst.sync_us, jd_worst.sync_bytes >> 10, jd_worst.xlat_us,
    jd_worst.pages, jd_win_frames, jd_win_demand, jd_win_spec, jd_win_syncs,
    jd_win_sync_us, jd_win_xlat_us, jd_win_pages, gamepak_page_loads,
    jit_lazy_exits, lz_islands - jd_lz_i0, lz_resolved - jd_lz_r0,
    jd_cap_told ? "" : " cap=", jd_cap_told ? "" : gamepak_cap_reason);
  jd_cap_told = 1;
  jd_lz_i0 = lz_islands; jd_lz_r0 = lz_resolved;
  memset(&jd_worst, 0, sizeof(jd_worst));
  jd_win_demand = jd_win_spec = jd_win_syncs = jd_win_sync_us =
    jd_win_xlat_us = jd_win_pages = jd_win_frames = 0;
  return n > 0 ? (u32)n : 0;
}

/* Twin diagnostic: GPSP_LAZY_STATS=1 prints the lazy-exit and translation
 * totals to stderr at exit (instance A only: instance B has no frames). */
static void __attribute__((destructor)) lz_stats_dump(void)
{
  if (getenv("GPSP_LAZY_STATS") && (lz_islands || jctr[0] || jctr[1]))
    fprintf(stderr, "lazy_stats: lazy=%u budget=%u islands=%u resolved=%u "
            "blocks=%u syncs=%u\n", (unsigned)jit_lazy_exits,
            (unsigned)jit_lazy_budget, (unsigned)lz_islands,
            (unsigned)lz_resolved, (unsigned)(jctr[0] + jctr[1]),
            (unsigned)jctr[2]);
}

#ifdef JCTR_DUMP   /* twin diagnostic: totals at exit, to stderr */
#include <stdio.h>
static void __attribute__((destructor)) jctr_dump(void)
{
  u32 c[JCTR_N];
  gpsp_jit_counters(c, JCTR_N);
  fprintf(stderr, "jctr: arm_blocks=%u thumb_blocks=%u syncs=%u sync_bytes=%u "
          "ram_flush=%u rom_flush=%u smc_flush=%u tag_flush=%u revived=%u "
          "fw_xlat=%u relinked=%u link_syncs=%u src_changed=%u reclaims=%u "
          "dc_hit=%u dc_put=%u\n", c[0], c[1], c[2],
          c[3], c[4], c[5], c[6], c[7], c[8], c[9],
          c[10], c[11], c[12], c[13], c[14], c[15]);
}
#endif

#if defined(SMC_RANGE) && SMC_RANGE
/* State the translator and the link patcher test (the rest is with
 * smcr_lookup, below the deferred-exit queue). */
static u32 smcr_on;          /* smc_partial in effect for the caches now     */
static u32 smcr_xlat_real;   /* translate_block_* is emitting for smcr: no
                              * tags, no code_min/max, exits recorded        */
static u32 smcr_fw_xlat;     /* RAM translations of the full-flush build      */
static void smcr_patch_note(u8 *src, const u32 *before);
static void smcr_patch_sync(void);
#define SMCR_REAL()   (smcr_xlat_real)
#define SMCR_PATCH_SYNC() do { if (smcr_on) smcr_patch_sync(); } while (0)
#else
#define SMCR_REAL()   (0)
#define SMCR_PATCH_SYNC() do { } while (0)
#endif

/* GPSP_DCACHE (WP3; ARM back end): a direct-mapped table pc -> translated
 * entry that arm_stub.S's indirect-branch stubs probe before calling
 * block_lookup_address_* (a bx lr, pop {pc} or ldr pc that lands where it
 * has landed before costs ~12 instructions instead of a C lookup).  Only
 * lookups WITHOUT side effects are entered: a ROM/BIOS block found in the
 * hash, or a RAM block whose tag entry already holds its offset (the
 * full-flush build's first block after a flush, at offset 0, is translated
 * again at every lookup, and smc_partial re-enacts that: never cached).  The
 * table is emptied with every flush of either cache, tag-only ones included,
 * so a hit always returns what the lookup would.  Run-time switch
 * dispatch_cache (gpsp_dispatch_cache_set; twins: GPSP_DISPATCH_CACHE). */
#if defined(GPSP_DCACHE) && GPSP_DCACHE
#define ADC_BITS 10
#define ADC_SIZE (1u << ADC_BITS)
#define ADC_RAM_TRACK_MAX 256
uintptr_t adc_table_arm[ADC_SIZE * 2];     /* {key, entry} pairs (arm_stub.S) */
uintptr_t adc_table_thumb[ADC_SIZE * 2];
u32 adc_hits;                              /* counted by the stub */
u32 dispatch_cache_on = 1;
static u16 adc_ram_idx[2][ADC_RAM_TRACK_MAX];
static u16 adc_ram_n[2];
static u8  adc_ram_over[2];
static void adc_clear(void)
{
  memset(adc_table_arm, 0xFF, sizeof(adc_table_arm));
  memset(adc_table_thumb, 0xFF, sizeof(adc_table_thumb));
  adc_ram_n[0] = adc_ram_n[1] = 0;
  adc_ram_over[0] = adc_ram_over[1] = 0;
}
/* Invalidate only RAM (EWRAM/IWRAM) entries on RAM-only / SMC flushes so hot
 * ROM bx lr / pop {pc} targets survive SMC storms without full 16 KiB wipes. */
static void adc_clear_ram(void)
{
  u32 m;
  for (m = 0; m < 2; m++) {
    uintptr_t *tbl = m ? adc_table_thumb : adc_table_arm;
    if (adc_ram_over[m]) {
      u32 i;
      for (i = 0; i < ADC_SIZE; i++) {
        u32 r = (u32)(tbl[i * 2] >> 24);
        if (r == 2 || r == 3) {
          tbl[i * 2]     = ~(uintptr_t)0;
          tbl[i * 2 + 1] = ~(uintptr_t)0;
        }
      }
    } else {
      u32 k, n = adc_ram_n[m];
      for (k = 0; k < n; k++) {
        u32 idx = adc_ram_idx[m][k];
        u32 r = (u32)(tbl[idx * 2] >> 24);
        if (r == 2 || r == 3) {
          tbl[idx * 2]     = ~(uintptr_t)0;
          tbl[idx * 2 + 1] = ~(uintptr_t)0;
        }
      }
    }
    adc_ram_n[m] = 0;
    adc_ram_over[m] = 0;
  }
}
void gpsp_dispatch_cache_set(u32 on)
{
  dispatch_cache_on = on ? 1 : 0;
  adc_clear();
}
#define ADC_CLEAR()     adc_clear()
#define ADC_CLEAR_RAM() adc_clear_ram()
#else
#define ADC_CLEAR()     do { } while (0)
#define ADC_CLEAR_RAM() do { } while (0)
#endif

#if defined(GPSP_LAZY_EXITS)
#define RAM_ISLAND_CARVE (64u * 1024u)
static u8 *ram_island_base, *ram_island_end;
static u8 *ram_island_ptr, *ram_island_sync_ptr;
static u32 ram_code_gen;
static void ram_island_sync(void);
#define RAM_ISLAND_SYNC() ram_island_sync()
#else
#define RAM_ISLAND_SYNC() do { } while (0)
#endif

/* Cache invalidation */

#ifdef JIT_SYNC_STATS
/* Twin measurement of the ORIGINAL sync path (docs/JIT-CODE-DISCIPLINE.md):
 * how often each kind of sync runs.  rom_pub is also the count of whole
 * I-cache invalidates the 8b48b48 fix performs on a PSP. */
struct { u32 rom_pub, ram_pub, calls, lines; } jit_legacy_stats;
#define JIT_LEGACY_SYNC_NOTE(b, e) do {                                        \
  jit_legacy_stats.calls++;                                                   \
  jit_legacy_stats.lines += (u32)((((uintptr_t)(e) + 63) & ~(uintptr_t)63) -  \
                                  ((uintptr_t)(b) & ~(uintptr_t)63)) >> 6;    \
} while (0)
#else
#define JIT_LEGACY_SYNC_NOTE(b, e) do { } while (0)
#endif

#if defined(JITCOH_PSP_CACHE)
  /* DRPROF TWIN ONLY (tools/jitcoh, docs/JIT-COHERENCY.md).  The twin compiles
   * the PSP's cache maintenance below UNCHANGED, against four out-of-line
   * functions that carry the PSP kernel's names and arguments
   * (tools/drprof/dr_host.c).  qemu is coherent and needs none of them; each
   * posts its call to a mailbox that the coherency checker plugin watches,
   * and the plugin applies the Allegrex semantics to its cache model -- so
   * every maintenance call the PSP makes is seen one-to-one, with the same
   * arguments, in the same order.  Never defined in a PSP build. */
  void sceKernelDcacheWritebackRange(const void *p, unsigned int size);
  void sceKernelIcacheInvalidateRange(const void *p, unsigned int size);
  void sceKernelDcacheWritebackInvalidateAll(void);
  void sceKernelIcacheInvalidateAll(void);
#endif

#if defined(PSP) || defined(JITCOH_PSP_CACHE)
  /* DIAGNOSTIC (harness `cache_paranoid = 1`): every sync writes back and
   * invalidates the WHOLE data cache and invalidates the WHOLE instruction
   * cache, instead of the range.  It removes every way a ranged sync can
   * miss a line (unaligned ends, a patch outside the synced range), so a
   * hardware-only divergence that goes away with it is a coherency hole.
   * Emulation is unchanged; only host time is spent. */
  u32 platform_cache_paranoid;
#ifdef GBA_LINK
  /* GBA link mirror hang study (docs/GBA-LINK-MIRROR.md section 13): how
   * often this core hands the kernel a range that takes the firmware's
   * large-range path (docs/JIT-COHERENCY.md section 4: an I invalidate of
   * 16 KiB or more walks the tag RAM instead of the exact line loop; a D
   * writeback switches at 64 KiB).  Counters only; nothing changes what is
   * synced.  Each core instance has its own copy (gbab_* in instance B). */
  u32 jit_big_i_calls, jit_big_i_max, jit_big_d_calls, jit_big_d_max;
  static inline void jit_big_note(u32 n, int dside)
  {
    if (dside) {
      if (n >= 65536u) { jit_big_d_calls++; if (n > jit_big_d_max) jit_big_d_max = n; }
    } else if (n >= 16384u) {
      jit_big_i_calls++;
      if (n > jit_big_i_max) jit_big_i_max = n;
    }
  }
#define JIT_BIG_NOTE(n, d) jit_big_note((u32)(n), (d))
#else
#define JIT_BIG_NOTE(n, d) do { } while (0)
#endif
  void platform_cache_sync(void *baseaddr, void *endptr) {
    if (platform_cache_paranoid) {
      sceKernelDcacheWritebackInvalidateAll();
      sceKernelIcacheInvalidateAll();
      return;
    }
    JIT_BIG_NOTE(((char*)endptr) - ((char*)baseaddr), 1);
    JIT_BIG_NOTE(((char*)endptr) - ((char*)baseaddr), 0);
    sceKernelDcacheWritebackRange(baseaddr, ((char*)endptr) - ((char*)baseaddr));
    sceKernelIcacheInvalidateRange(baseaddr, ((char*)endptr) - ((char*)baseaddr));
  }
#endif

#if defined(PSP)
  /* DIAGNOSTIC (harness `jit_coherency_scan = N`): count the words of live
   * RAM-cache code whose CACHED view differs from main memory.  The CPU fetches
   * instructions from memory (through the I-cache), never from the D-cache, so
   * a word that differs here is code the emitter wrote that instruction fetch
   * cannot see yet -- a missing writeback.  The RAM cache holds only code
   * below ram_translation_ptr (its tag table is at the far end), so between
   * frames every mismatch is a real hole.  Reads through the uncached alias;
   * never writes.  `first` receives the first mismatching host address. */
  u32 jit_coherency_scan(u32 *first)
  {
    const u32 *p   = (const u32 *)ram_translation_cache;
    const u32 *end = (const u32 *)ram_translation_ptr;
    u32 n = 0;
    for (; p < end; p++) {
      const volatile u32 *mem =
        (const volatile u32 *)(0x40000000u | (u32)p);
      if (*mem != *p) {
        if (!n && first)
          *first = (u32)p;
        n++;
      }
    }
    return n;
  }
#elif defined(JITCOH_PSP_CACHE)
  /* platform_cache_sync is the PSP one, above */
#elif defined(PS2)
  void platform_cache_sync(void *baseaddr, void *endptr) {
    FlushCache(0);   // Dcache flush
    FlushCache(2);   // Icache invalidate
  }
#elif defined(VITA)
  void platform_cache_sync(void *baseaddr, void *endptr) {
    JD_SYNC_BEGIN();
    sceKernelSyncVMDomain(sceBlock, baseaddr, ((char*)endptr) - ((char*)baseaddr) + 64);
    JD_SYNC_END(baseaddr, endptr);
  }
#elif defined(_3DS)
  #include "3ds/3ds_utils.h"
  void platform_cache_sync(void *baseaddr, void *endptr) {
    ctr_flush_invalidate_cache();
  }
#elif defined(ARM_ARCH) || defined(ARM64_ARCH)
  void platform_cache_sync(void *baseaddr, void *endptr) {
    JD_SYNC_BEGIN();
    __clear_cache(baseaddr, endptr);
    JD_SYNC_END(baseaddr, endptr);
  }
#elif defined(MIPS_ARCH)
  void platform_cache_sync(void *baseaddr, void *endptr) {
    JIT_LEGACY_SYNC_NOTE(baseaddr, endptr);
    __builtin___clear_cache(baseaddr, endptr);
  }
#else
  /* x86 CPUs have icache consistency checks */
  void platform_cache_sync(void *baseaddr, void *endptr) {
    JD_SYNC_BEGIN();
    JD_SYNC_END(baseaddr, endptr);   /* counts only: the twin's sync count */
  }
#endif

#if defined(GPSP_LAZY_EXITS)
static void ram_island_sync(void)
{
    if (ram_island_sync_ptr < ram_island_ptr) {
        JCTR_SYNC(ram_island_sync_ptr, ram_island_ptr);
        platform_cache_sync(ram_island_sync_ptr, ram_island_ptr);
        ram_island_sync_ptr = ram_island_ptr;
    }
}
#endif

#ifndef JIT_CODE_DISCIPLINE
/* The ARM lookup's normal success path keeps the RANGED sync.  The bisection
 * (docs/RESIDENT-ICACHE-FIX.md) cured the derail with a whole I-cache
 * invalidate at the OUT-OF-LINE copy only -- the Thumb/dual lookups,
 * init_bios_hooks and badjump_recover -- while the copy inlined into this path
 * (site E) did not matter; and a whole invalidate on every ARM publish costs
 * 18% on AW2 in the candidate.  So this path keeps the old behaviour.
 * (Under JIT_CODE_DISCIPLINE the publish point owns this decision.) */
static void translate_icache_sync_ranged(void) {
    if (last_rom_translation_ptr < rom_translation_ptr) {
        JCTR_SYNC(last_rom_translation_ptr, rom_translation_ptr);
        platform_cache_sync(last_rom_translation_ptr, rom_translation_ptr);
        last_rom_translation_ptr = rom_translation_ptr;
    }
#if defined(VITA)
    /* The same hole translate_icache_sync() closes below for GBA_LINK: the
     * first publish comes before any RAM flush (the BIOS hooks are
     * translated inside retro_load_game), last_ram_translation_ptr is still
     * NULL, and this would publish [0, ram_translation_ptr).  On a Vita
     * that is sceKernelSyncVMDomain with a range outside the VM block --
     * found by the VITASIM twin (vita/hostcore/vitasim.c), where it is
     * fatal on purpose.  This copy of the sync serves the ARM lookup
     * whenever JIT_CODE_DISCIPLINE is off, i.e. on every non-MIPS build;
     * the other platforms' cache calls shrug the range off, so only the
     * Vita is changed here. */
    if (!last_ram_translation_ptr)
        last_ram_translation_ptr = ram_translation_cache;
#endif
    if (last_ram_translation_ptr < ram_translation_ptr) {
        JCTR_SYNC(last_ram_translation_ptr, ram_translation_ptr);
        platform_cache_sync(last_ram_translation_ptr, ram_translation_ptr);
        last_ram_translation_ptr = ram_translation_ptr;
    }
    RAM_ISLAND_SYNC();
    SMCR_PATCH_SYNC();
}
#endif

#if defined(JIT_CODE_DISCIPLINE) && defined(JIT_CODE_AB)
/* JIT_CODE_AB legacy modes: the original translate_icache_sync, verbatim
 * apart from the mode test (and counted, so the rig can compare). */
static void jit_legacy_icache_sync(void)
{
    if (last_rom_translation_ptr < rom_translation_ptr) {
        jit_code_stats.publishes++;
#if defined(PSP) || defined(JITCOH_PSP_CACHE)
        if (jit_code_mode == JCM_ROMWHOLE) {
            /* 8b48b48, docs/RESIDENT-ICACHE-FIX.md */
            sceKernelDcacheWritebackRange(last_rom_translation_ptr,
              (char *)rom_translation_ptr - (char *)last_rom_translation_ptr);
            sceKernelIcacheInvalidateAll();
            jit_code_stats.whole_i++;
        } else
#endif
        JCTR_SYNC(last_rom_translation_ptr, rom_translation_ptr);
        platform_cache_sync(last_rom_translation_ptr, rom_translation_ptr);
        last_rom_translation_ptr = rom_translation_ptr;
    }
    if (last_ram_translation_ptr < ram_translation_ptr) {
        jit_code_stats.publishes++;
        JCTR_SYNC(last_ram_translation_ptr, ram_translation_ptr);
        platform_cache_sync(last_ram_translation_ptr, ram_translation_ptr);
        last_ram_translation_ptr = ram_translation_ptr;
    }
}
#endif

void translate_icache_sync() {
#ifdef JIT_CODE_DISCIPLINE
#ifdef JIT_CODE_AB
    if (jit_code_mode < JCM_DISCIPLINE) {
      jit_legacy_icache_sync();
      return;
    }
#endif
    /* The one publish point: every recorded write, ROM and RAM zone alike,
     * plus a whole I-cache invalidate if code memory changed owner. */
    jit_code_publish();
#else
#ifdef JIT_SYNC_STATS
    if (last_rom_translation_ptr < rom_translation_ptr) jit_legacy_stats.rom_pub++;
    if (last_ram_translation_ptr < ram_translation_ptr) jit_legacy_stats.ram_pub++;
#endif
    // Cache emitted code can only grow
    if (last_rom_translation_ptr < rom_translation_ptr) {
#if defined(PSP) || defined(JITCOH_PSP_CACHE)
        /* NEW ROM CODE INVALIDATES THE WHOLE I-CACHE, not just its own range.
         *
         * The resident-ROM crash (Heart & Soul dies the frame after a state
         * load; BADJUMP_SAFE catches the derail and soft-resets the GBA) was
         * bisected on the EXACT failing binary by one-instruction patches of
         * its nine inlined sync sites, so the layout the bug needs never moved
         * (docs/RESIDENT-ICACHE-FIX.md, 2026-10-01, PSP Go + PSP-3000):
         *   - whole D+I at this site (ROM publish, out-of-line copy): fixed;
         *     every other single site: still dies;
         *   - this site's ranged D writeback + WHOLE I invalidate: fixed;
         *     ranged I invalidate + WHOLE D writeback: dies;
         *   - the same ranges rounded out to whole 64-byte lines: dies.
         * So instruction fetch runs stale I-cache lines that lie OUTSIDE the
         * range just written, and nothing data-side is missing.  The ranged
         * invalidate cannot reach them; a whole invalidate (256 line ops, a
         * few microseconds) can, and ROM publishes are rare once a game is
         * warm.  The D side stays ranged: the new bytes are all that need to
         * reach memory. */
        JIT_BIG_NOTE((char *)rom_translation_ptr - (char *)last_rom_translation_ptr, 1);
        sceKernelDcacheWritebackRange(last_rom_translation_ptr,
          (char *)rom_translation_ptr - (char *)last_rom_translation_ptr);
        sceKernelIcacheInvalidateAll();
#else
        JCTR_SYNC(last_rom_translation_ptr, rom_translation_ptr);
        platform_cache_sync(last_rom_translation_ptr, rom_translation_ptr);
#endif
        last_rom_translation_ptr = rom_translation_ptr;
    }
#ifdef GBA_LINK
    /* The first publish can come before any RAM flush set this (the BIOS
     * hooks are translated when the dynarec is enabled, inside
     * retro_load_game).  On the SMALL tier nothing else sets it, so the RAM
     * half used to hand the kernel [0, ram_translation_ptr): measured in the
     * mirror's instance B (forced SMALL), one 151,144,832-byte I invalidate
     * and D writeback at boot (docs/GBA-LINK-MIRROR.md section 13,
     * docs/JIT-COHERENCY.md section 6).  The cache's own start is the
     * correct low end.  Link builds only; release is the owner's call. */
    if (!last_ram_translation_ptr)
        last_ram_translation_ptr = ram_translation_cache;
#endif
    if (last_ram_translation_ptr < ram_translation_ptr) {
        JCTR_SYNC(last_ram_translation_ptr, ram_translation_ptr);
        platform_cache_sync(last_ram_translation_ptr, ram_translation_ptr);
        last_ram_translation_ptr = ram_translation_ptr;
    }
    RAM_ISLAND_SYNC();
    SMCR_PATCH_SYNC();
#endif
}

/* End of Cache invalidation */


#define check_pc_region(pc)                                                   \
  new_pc_region = (pc >> 15);                                                 \
  if(new_pc_region != pc_region)                                              \
  {                                                                           \
    pc_region = new_pc_region;                                                \
    pc_address_block = memory_map_read[new_pc_region];                        \
                                                                              \
    if(!pc_address_block)                                                     \
      pc_address_block = load_gamepak_page(pc_region & 0x3FF);                \
  }                                                                           \

/* NV_COND_FIX (GBAdhoc a8b9f52, issue #10).  Condition 0xF is "never" on the
 * ARM7TDMI (reserved from ARMv3, a failed condition costs 1S).  There is no
 * generate_condition case for it, so an NV word opened a "conditional run"
 * with no skip branch: backpatch_address stayed NULL (a store to NULL when NV
 * was the block's first condition) or stale (an earlier skip re-patched past
 * it, and the word's code ran as if AL).  The scan (arm_load_opcode) turns the
 * word into a plain AL no-op: no exit point, no block_exits[] entry, and it
 * closes any open condition run.  The emit switch gives it no code: 0xC0 is a
 * case the switch does not have (0xC0..0xEF is the coprocessor space).  The
 * word's 1S stays (arm_base_cycles runs for every word).  Shared by every back
 * end; blocks without NV words are unchanged.  -DGPSP_NO_NV_COND_FIX turns it
 * off (the test ROM's mutant check). */
#if !defined(GPSP_NO_NV_COND_FIX)
#define arm_emit_case(op)   (((op) >> 28) == 0xF ? 0xC0 : (((op) >> 20) & 0xFF))
#define arm_scan_nv_nop()                                                     \
  if(condition == 0x0F)                                                       \
  {                                                                           \
    condition = 0x0E;                                                         \
    opcode = 0;                                                               \
  }
#else
#define arm_emit_case(op)   (((op) >> 20) & 0xFF)
#define arm_scan_nv_nop()
#endif

#ifdef ARM_ARCH
#define arm_ldr_pc_pool_or_mem(is_up, dir)                                    \
  do {                                                                        \
    u32 _ldr_rn = (opcode >> 16) & 0x0F;                                      \
    u32 _ldr_off = opcode & 0x0FFF;                                           \
    u32 _aoff = (is_up) ? (pc + 8 + _ldr_off) : (pc + 8 - _ldr_off);          \
    if (!ram_region && (_ldr_rn == 15) &&                                     \
        ((_aoff >> 15) == (pc >> 15)) &&                                      \
        ((_aoff & 3) == 0) &&                                                 \
        ((pc >> 24) != 0x0D) &&                                               \
        (((pc >> 24) != 0x00) || ((pc < 0x4000) && (_aoff < 0x4000))) &&      \
        !((_aoff >= 0x080000C0 && _aoff < 0x080000D0) ||                      \
          (_aoff >= 0x0A0000C0 && _aoff < 0x0A0000D0) ||                      \
          (_aoff >= 0x0C0000C0 && _aoff < 0x0C0000D0))) {                     \
      u32 _ldr_rd = (opcode >> 12) & 0x0F;                                    \
      u32 value = readaddress32(pc_address_block, (_aoff & 0x7FFF));          \
      arm_load_pc_pool_const(_ldr_rd, value);                                 \
    } else {                                                                  \
      arm_access_memory(load, dir, pre, u32, imm);                            \
    }                                                                         \
  } while (0)
#else
#define arm_ldr_pc_pool_or_mem(is_up, dir)                                    \
  arm_access_memory(load, dir, pre, u32, imm)
#endif

#define translate_arm_instruction()                                           \
  check_pc_region(pc);                                                        \
  opcode = readaddress32(pc_address_block, (pc & 0x7FFF));                    \
  condition = block_data[block_data_position].condition;                      \
                                                                              \
  if((condition != last_condition) || (condition >= 0x20))                    \
  {                                                                           \
    if((last_condition & 0x0F) != 0x0E)                                       \
    {                                                                         \
      generate_branch_patch_conditional(backpatch_address, translation_ptr);  \
    }                                                                         \
                                                                              \
    last_condition = condition;                                               \
                                                                              \
    condition &= 0x0F;                                                        \
                                                                              \
    if(condition != 0x0E)                                                     \
    {                                                                         \
      arm_conditional_block_header();                                         \
    }                                                                         \
  }                                                                           \
  emit_trace_arm_instruction(pc);                                             \
                                                                              \
  switch(arm_emit_case(opcode))                                               \
  {                                                                           \
    case 0x00:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn], -rm */                                            \
          arm_access_memory(store, down, post, u16, half_reg);                \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* MUL rd, rm, rs */                                                \
          arm_multiply(no, no);                                               \
          cycle_count += 2;  /* variable 1..4, pick 2 as an aprox. */         \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* AND rd, rn, reg_op */                                              \
        arm_data_proc(and, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x01:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 0:                                                             \
            /* MULS rd, rm, rs */                                             \
            arm_multiply(no, yes);                                            \
            cycle_count += 2;  /* variable 1..4, pick 2 as an aprox. */       \
            break;                                                            \
                                                                              \
          case 1:                                                             \
            /* LDRH rd, [rn], -rm */                                          \
            arm_access_memory(load, down, post, u16, half_reg);               \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], -rm */                                         \
            arm_access_memory(load, down, post, s8, half_reg);                \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], -rm */                                         \
            arm_access_memory(load, down, post, s16, half_reg);               \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ANDS rd, rn, reg_op */                                             \
        arm_data_proc(ands, reg_flags, flags);                                \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x02:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn], -rm */                                            \
          arm_access_memory(store, down, post, u16, half_reg);                \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* MLA rd, rm, rs, rn */                                            \
          arm_multiply(yes, no);                                              \
          cycle_count += 3;  /* variable 2..5, pick 3 as an aprox. */         \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* EOR rd, rn, reg_op */                                              \
        arm_data_proc(eor, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x03:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 0:                                                             \
            /* MLAS rd, rm, rs, rn */                                         \
            arm_multiply(yes, yes);                                           \
            cycle_count += 3;  /* variable 2..5, pick 3 as an aprox. */       \
            break;                                                            \
                                                                              \
          case 1:                                                             \
            /* LDRH rd, [rn], -rm */                                          \
            arm_access_memory(load, down, post, u16, half_reg);               \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], -rm */                                         \
            arm_access_memory(load, down, post, s8, half_reg);                \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], -rm */                                         \
            arm_access_memory(load, down, post, s16, half_reg);               \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* EORS rd, rn, reg_op */                                             \
        arm_data_proc(eors, reg_flags, flags);                                \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x04:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn], -imm */                                             \
        arm_access_memory(store, down, post, u16, half_imm);                  \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* SUB rd, rn, reg_op */                                              \
        arm_data_proc(sub, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x05:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn], -imm */                                         \
            arm_access_memory(load, down, post, u16, half_imm);               \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], -imm */                                        \
            arm_access_memory(load, down, post, s8, half_imm);                \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], -imm */                                        \
            arm_access_memory(load, down, post, s16, half_imm);               \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* SUBS rd, rn, reg_op */                                             \
        arm_data_proc(subs, reg, flags);                                      \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x06:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn], -imm */                                             \
        arm_access_memory(store, down, post, u16, half_imm);                  \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* RSB rd, rn, reg_op */                                              \
        arm_data_proc(rsb, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x07:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn], -imm */                                         \
            arm_access_memory(load, down, post, u16, half_imm);               \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], -imm */                                        \
            arm_access_memory(load, down, post, s8, half_imm);                \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], -imm */                                        \
            arm_access_memory(load, down, post, s16, half_imm);               \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* RSBS rd, rn, reg_op */                                             \
        arm_data_proc(rsbs, reg, flags);                                      \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x08:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn], +rm */                                            \
          arm_access_memory(store, up, post, u16, half_reg);                  \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* UMULL rd, rm, rs */                                              \
          arm_multiply_long(u64, no, no);                                     \
          cycle_count += 3;  /* this is an aproximation :P */                 \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ADD rd, rn, reg_op */                                              \
        arm_data_proc(add, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x09:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 0:                                                             \
            /* UMULLS rdlo, rdhi, rm, rs */                                   \
            arm_multiply_long(u64, no, yes);                                  \
            cycle_count += 3;  /* this is an aproximation :P */               \
            break;                                                            \
                                                                              \
          case 1:                                                             \
            /* LDRH rd, [rn], +rm */                                          \
            arm_access_memory(load, up, post, u16, half_reg);                 \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], +rm */                                         \
            arm_access_memory(load, up, post, s8, half_reg);                  \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], +rm */                                         \
            arm_access_memory(load, up, post, s16, half_reg);                 \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ADDS rd, rn, reg_op */                                             \
        arm_data_proc(adds, reg, flags);                                      \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x0A:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn], +rm */                                            \
          arm_access_memory(store, up, post, u16, half_reg);                  \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* UMLAL rd, rm, rs */                                              \
          arm_multiply_long(u64_add, yes, no);                                \
          cycle_count += 3;  /* Between 2 and 5 cycles? */                    \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ADC rd, rn, reg_op */                                              \
        arm_data_proc(adc, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x0B:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 0:                                                             \
            /* UMLALS rdlo, rdhi, rm, rs */                                   \
            arm_multiply_long(u64_add, yes, yes);                             \
            cycle_count += 3;  /* Between 2 and 5 cycles? */                  \
            break;                                                            \
                                                                              \
          case 1:                                                             \
            /* LDRH rd, [rn], +rm */                                          \
            arm_access_memory(load, up, post, u16, half_reg);                 \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], +rm */                                         \
            arm_access_memory(load, up, post, s8, half_reg);                  \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], +rm */                                         \
            arm_access_memory(load, up, post, s16, half_reg);                 \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ADCS rd, rn, reg_op */                                             \
        arm_data_proc(adcs, reg, flags);                                      \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x0C:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn], +imm */                                           \
          arm_access_memory(store, up, post, u16, half_imm);                  \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* SMULL rd, rm, rs */                                              \
          arm_multiply_long(s64, no, no);                                     \
          cycle_count += 2;  /* Between 1 and 4 cycles? */                    \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* SBC rd, rn, reg_op */                                              \
        arm_data_proc(sbc, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x0D:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 0:                                                             \
            /* SMULLS rdlo, rdhi, rm, rs */                                   \
            arm_multiply_long(s64, no, yes);                                  \
            cycle_count += 2;  /* Between 1 and 4 cycles? */                  \
            break;                                                            \
                                                                              \
          case 1:                                                             \
            /* LDRH rd, [rn], +imm */                                         \
            arm_access_memory(load, up, post, u16, half_imm);                 \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], +imm */                                        \
            arm_access_memory(load, up, post, s8, half_imm);                  \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], +imm */                                        \
            arm_access_memory(load, up, post, s16, half_imm);                 \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* SBCS rd, rn, reg_op */                                             \
        arm_data_proc(sbcs, reg, flags);                                      \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x0E:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn], +imm */                                           \
          arm_access_memory(store, up, post, u16, half_imm);                  \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* SMLAL rd, rm, rs */                                              \
          arm_multiply_long(s64_add, yes, no);                                \
          cycle_count += 3;  /* Between 2 and 5 cycles? */                    \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* RSC rd, rn, reg_op */                                              \
        arm_data_proc(rsc, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x0F:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 0:                                                             \
            /* SMLALS rdlo, rdhi, rm, rs */                                   \
            arm_multiply_long(s64_add, yes, yes);                             \
            cycle_count += 3;  /* Between 2 and 5 cycles? */                  \
            break;                                                            \
                                                                              \
          case 1:                                                             \
            /* LDRH rd, [rn], +imm */                                         \
            arm_access_memory(load, up, post, u16, half_imm);                 \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn], +imm */                                        \
            arm_access_memory(load, up, post, s8, half_imm);                  \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn], +imm */                                        \
            arm_access_memory(load, up, post, s16, half_imm);                 \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* RSCS rd, rn, reg_op */                                             \
        arm_data_proc(rscs, reg, flags);                                      \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x10:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn - rm] */                                            \
          arm_access_memory(store, down, pre, u16, half_reg);                 \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* SWP rd, rm, [rn] */                                              \
          arm_swap(u32);                                                      \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* MRS rd, cpsr */                                                    \
        arm_psr(reg, read, cpsr);                                             \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x11:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn - rm] */                                          \
            arm_access_memory(load, down, pre, u16, half_reg);                \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn - rm] */                                         \
            arm_access_memory(load, down, pre, s8, half_reg);                 \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn - rm] */                                         \
            arm_access_memory(load, down, pre, s16, half_reg);                \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* TST rd, rn, reg_op */                                              \
        arm_data_proc_test(tst, reg_flags);                                   \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x12:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn - rm]! */                                             \
        arm_access_memory(store, down, pre_wb, u16, half_reg);                \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        if(opcode & 0x10)                                                     \
        {                                                                     \
          /* BX rn */                                                         \
          arm_bx();                                                           \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* MSR cpsr, rm */                                                  \
          arm_psr(reg, store, cpsr);                                          \
        }                                                                     \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x13:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn - rm]! */                                         \
            arm_access_memory(load, down, pre_wb, u16, half_reg);             \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn - rm]! */                                        \
            arm_access_memory(load, down, pre_wb, s8, half_reg);              \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn - rm]! */                                        \
            arm_access_memory(load, down, pre_wb, s16, half_reg);             \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* TEQ rd, rn, reg_op */                                              \
        arm_data_proc_test(teq, reg_flags);                                   \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x14:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        if(opcode & 0x20)                                                     \
        {                                                                     \
          /* STRH rd, [rn - imm] */                                           \
          arm_access_memory(store, down, pre, u16, half_imm);                 \
        }                                                                     \
        else                                                                  \
        {                                                                     \
          /* SWPB rd, rm, [rn] */                                             \
          arm_swap(u8);                                                       \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* MRS rd, spsr */                                                    \
        arm_psr(reg, read, spsr);                                             \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x15:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn - imm] */                                         \
            arm_access_memory(load, down, pre, u16, half_imm);                \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn - imm] */                                        \
            arm_access_memory(load, down, pre, s8, half_imm);                 \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn - imm] */                                        \
            arm_access_memory(load, down, pre, s16, half_imm);                \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* CMP rn, reg_op */                                                  \
        arm_data_proc_test(cmp, reg);                                         \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x16:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn - imm]! */                                            \
        arm_access_memory(store, down, pre_wb, u16, half_imm);                \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* MSR spsr, rm */                                                    \
        arm_psr(reg, store, spsr);                                            \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x17:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn - imm]! */                                        \
            arm_access_memory(load, down, pre_wb, u16, half_imm);             \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn - imm]! */                                       \
            arm_access_memory(load, down, pre_wb, s8, half_imm);              \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn - imm]! */                                       \
            arm_access_memory(load, down, pre_wb, s16, half_imm);             \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* CMN rd, rn, reg_op */                                              \
        arm_data_proc_test(cmn, reg);                                         \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x18:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn + rm] */                                              \
        arm_access_memory(store, up, pre, u16, half_reg);                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ORR rd, rn, reg_op */                                              \
        arm_data_proc(orr, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x19:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn + rm] */                                          \
            arm_access_memory(load, up, pre, u16, half_reg);                  \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn + rm] */                                         \
            arm_access_memory(load, up, pre, s8, half_reg);                   \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn + rm] */                                         \
            arm_access_memory(load, up, pre, s16, half_reg);                  \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ORRS rd, rn, reg_op */                                             \
        arm_data_proc(orrs, reg_flags, flags);                                \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x1A:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn + rm]! */                                             \
        arm_access_memory(store, up, pre_wb, u16, half_reg);                  \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* MOV rd, reg_op */                                                  \
        arm_data_proc_unary(mov, reg, no_flags);                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x1B:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn + rm]! */                                         \
            arm_access_memory(load, up, pre_wb, u16, half_reg);               \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn + rm]! */                                        \
            arm_access_memory(load, up, pre_wb, s8, half_reg);                \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn + rm]! */                                        \
            arm_access_memory(load, up, pre_wb, s16, half_reg);               \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* MOVS rd, reg_op */                                                 \
        arm_data_proc_unary(movs, reg_flags, flags);                          \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x1C:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn + imm] */                                             \
        arm_access_memory(store, up, pre, u16, half_imm);                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* BIC rd, rn, reg_op */                                              \
        arm_data_proc(bic, reg, no_flags);                                    \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x1D:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn + imm] */                                         \
            arm_access_memory(load, up, pre, u16, half_imm);                  \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn + imm] */                                        \
            arm_access_memory(load, up, pre, s8, half_imm);                   \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn + imm] */                                        \
            arm_access_memory(load, up, pre, s16, half_imm);                  \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* BICS rd, rn, reg_op */                                             \
        arm_data_proc(bics, reg_flags, flags);                                \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x1E:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        /* STRH rd, [rn + imm]! */                                            \
        arm_access_memory(store, up, pre_wb, u16, half_imm);                  \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* MVN rd, reg_op */                                                  \
        arm_data_proc_unary(mvn, reg, no_flags);                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x1F:                                                                \
      if((opcode & 0x90) == 0x90)                                             \
      {                                                                       \
        switch((opcode >> 5) & 0x03)                                          \
        {                                                                     \
          case 1:                                                             \
            /* LDRH rd, [rn + imm]! */                                        \
            arm_access_memory(load, up, pre_wb, u16, half_imm);               \
            break;                                                            \
                                                                              \
          case 2:                                                             \
            /* LDRSB rd, [rn + imm]! */                                       \
            arm_access_memory(load, up, pre_wb, s8, half_imm);                \
            break;                                                            \
                                                                              \
          case 3:                                                             \
            /* LDRSH rd, [rn + imm]! */                                       \
            arm_access_memory(load, up, pre_wb, s16, half_imm);               \
            break;                                                            \
        }                                                                     \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* MVNS rd, rn, reg_op */                                             \
        arm_data_proc_unary(mvns, reg_flags, flags);                          \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x20:                                                                \
      /* AND rd, rn, imm */                                                   \
      arm_data_proc(and, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x21:                                                                \
      /* ANDS rd, rn, imm */                                                  \
      arm_data_proc(ands, imm_flags, flags);                                  \
      break;                                                                  \
                                                                              \
    case 0x22:                                                                \
      /* EOR rd, rn, imm */                                                   \
      arm_data_proc(eor, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x23:                                                                \
      /* EORS rd, rn, imm */                                                  \
      arm_data_proc(eors, imm_flags, flags);                                  \
      break;                                                                  \
                                                                              \
    case 0x24:                                                                \
      /* SUB rd, rn, imm */                                                   \
      arm_data_proc(sub, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x25:                                                                \
      /* SUBS rd, rn, imm */                                                  \
      arm_data_proc(subs, imm, flags);                                        \
      break;                                                                  \
                                                                              \
    case 0x26:                                                                \
      /* RSB rd, rn, imm */                                                   \
      arm_data_proc(rsb, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x27:                                                                \
      /* RSBS rd, rn, imm */                                                  \
      arm_data_proc(rsbs, imm, flags);                                        \
      break;                                                                  \
                                                                              \
    case 0x28:                                                                \
      /* ADD rd, rn, imm */                                                   \
      arm_data_proc(add, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x29:                                                                \
      /* ADDS rd, rn, imm */                                                  \
      arm_data_proc(adds, imm, flags);                                        \
      break;                                                                  \
                                                                              \
    case 0x2A:                                                                \
      /* ADC rd, rn, imm */                                                   \
      arm_data_proc(adc, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x2B:                                                                \
      /* ADCS rd, rn, imm */                                                  \
      arm_data_proc(adcs, imm, flags);                                        \
      break;                                                                  \
                                                                              \
    case 0x2C:                                                                \
      /* SBC rd, rn, imm */                                                   \
      arm_data_proc(sbc, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x2D:                                                                \
      /* SBCS rd, rn, imm */                                                  \
      arm_data_proc(sbcs, imm, flags);                                        \
      break;                                                                  \
                                                                              \
    case 0x2E:                                                                \
      /* RSC rd, rn, imm */                                                   \
      arm_data_proc(rsc, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x2F:                                                                \
      /* RSCS rd, rn, imm */                                                  \
      arm_data_proc(rscs, imm, flags);                                        \
      break;                                                                  \
                                                                              \
    case 0x30 ... 0x31:                                                       \
      /* TST rn, imm */                                                       \
      arm_data_proc_test(tst, imm);                                           \
      break;                                                                  \
                                                                              \
    case 0x32:                                                                \
      /* MSR cpsr, imm */                                                     \
      arm_psr(imm, store, cpsr);                                              \
      break;                                                                  \
                                                                              \
    case 0x33:                                                                \
      /* TEQ rn, imm */                                                       \
      arm_data_proc_test(teq, imm);                                           \
      break;                                                                  \
                                                                              \
    case 0x34 ... 0x35:                                                       \
      /* CMP rn, imm */                                                       \
      arm_data_proc_test(cmp, imm);                                           \
      break;                                                                  \
                                                                              \
    case 0x36:                                                                \
      /* MSR spsr, imm */                                                     \
      arm_psr(imm, store, spsr);                                              \
      break;                                                                  \
                                                                              \
    case 0x37:                                                                \
      /* CMN rn, imm */                                                       \
      arm_data_proc_test(cmn, imm);                                           \
      break;                                                                  \
                                                                              \
    case 0x38:                                                                \
      /* ORR rd, rn, imm */                                                   \
      arm_data_proc(orr, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x39:                                                                \
      /* ORRS rd, rn, imm */                                                  \
      arm_data_proc(orrs, imm_flags, flags);                                  \
      break;                                                                  \
                                                                              \
    case 0x3A:                                                                \
      /* MOV rd, imm */                                                       \
      arm_data_proc_unary(mov, imm, no_flags);                                \
      break;                                                                  \
                                                                              \
    case 0x3B:                                                                \
      /* MOVS rd, imm */                                                      \
      arm_data_proc_unary(movs, imm_flags, flags);                            \
      break;                                                                  \
                                                                              \
    case 0x3C:                                                                \
      /* BIC rd, rn, imm */                                                   \
      arm_data_proc(bic, imm, no_flags);                                      \
      break;                                                                  \
                                                                              \
    case 0x3D:                                                                \
      /* BICS rd, rn, imm */                                                  \
      arm_data_proc(bics, imm_flags, flags);                                  \
      break;                                                                  \
                                                                              \
    case 0x3E:                                                                \
      /* MVN rd, imm */                                                       \
      arm_data_proc_unary(mvn, imm, no_flags);                                \
      break;                                                                  \
                                                                              \
    case 0x3F:                                                                \
      /* MVNS rd, imm */                                                      \
      arm_data_proc_unary(mvns, imm_flags, flags);                            \
      break;                                                                  \
                                                                              \
    case 0x40:                                                                \
      /* STR rd, [rn], -imm */                                                \
      arm_access_memory(store, down, post, u32, imm);                         \
      break;                                                                  \
                                                                              \
    case 0x41:                                                                \
      /* LDR rd, [rn], -imm */                                                \
      arm_access_memory(load, down, post, u32, imm);                          \
      break;                                                                  \
                                                                              \
    case 0x42:                                                                \
      /* STRT rd, [rn], -imm */                                               \
      arm_access_memory(store, down, post, u32, imm);                         \
      break;                                                                  \
                                                                              \
    case 0x43:                                                                \
      /* LDRT rd, [rn], -imm */                                               \
      arm_access_memory(load, down, post, u32, imm);                          \
      break;                                                                  \
                                                                              \
    case 0x44:                                                                \
      /* STRB rd, [rn], -imm */                                               \
      arm_access_memory(store, down, post, u8, imm);                          \
      break;                                                                  \
                                                                              \
    case 0x45:                                                                \
      /* LDRB rd, [rn], -imm */                                               \
      arm_access_memory(load, down, post, u8, imm);                           \
      break;                                                                  \
                                                                              \
    case 0x46:                                                                \
      /* STRBT rd, [rn], -imm */                                              \
      arm_access_memory(store, down, post, u8, imm);                          \
      break;                                                                  \
                                                                              \
    case 0x47:                                                                \
      /* LDRBT rd, [rn], -imm */                                              \
      arm_access_memory(load, down, post, u8, imm);                           \
      break;                                                                  \
                                                                              \
    case 0x48:                                                                \
      /* STR rd, [rn], +imm */                                                \
      arm_access_memory(store, up, post, u32, imm);                           \
      break;                                                                  \
                                                                              \
    case 0x49:                                                                \
      /* LDR rd, [rn], +imm */                                                \
      arm_access_memory(load, up, post, u32, imm);                            \
      break;                                                                  \
                                                                              \
    case 0x4A:                                                                \
      /* STRT rd, [rn], +imm */                                               \
      arm_access_memory(store, up, post, u32, imm);                           \
      break;                                                                  \
                                                                              \
    case 0x4B:                                                                \
      /* LDRT rd, [rn], +imm */                                               \
      arm_access_memory(load, up, post, u32, imm);                            \
      break;                                                                  \
                                                                              \
    case 0x4C:                                                                \
      /* STRB rd, [rn], +imm */                                               \
      arm_access_memory(store, up, post, u8, imm);                            \
      break;                                                                  \
                                                                              \
    case 0x4D:                                                                \
      /* LDRB rd, [rn], +imm */                                               \
      arm_access_memory(load, up, post, u8, imm);                             \
      break;                                                                  \
                                                                              \
    case 0x4E:                                                                \
      /* STRBT rd, [rn], +imm */                                              \
      arm_access_memory(store, up, post, u8, imm);                            \
      break;                                                                  \
                                                                              \
    case 0x4F:                                                                \
      /* LDRBT rd, [rn], +imm */                                              \
      arm_access_memory(load, up, post, u8, imm);                             \
      break;                                                                  \
                                                                              \
    case 0x50:                                                                \
      /* STR rd, [rn - imm] */                                                \
      arm_access_memory(store, down, pre, u32, imm);                          \
      break;                                                                  \
                                                                              \
    case 0x51:                                                                \
      /* LDR rd, [rn - imm] */                                                \
      arm_ldr_pc_pool_or_mem(0, down);                                        \
      break;                                                                  \
                                                                              \
    case 0x52:                                                                \
      /* STR rd, [rn - imm]! */                                               \
      arm_access_memory(store, down, pre_wb, u32, imm);                       \
      break;                                                                  \
                                                                              \
    case 0x53:                                                                \
      /* LDR rd, [rn - imm]! */                                               \
      arm_access_memory(load, down, pre_wb, u32, imm);                        \
      break;                                                                  \
                                                                              \
    case 0x54:                                                                \
      /* STRB rd, [rn - imm] */                                               \
      arm_access_memory(store, down, pre, u8, imm);                           \
      break;                                                                  \
                                                                              \
    case 0x55:                                                                \
      /* LDRB rd, [rn - imm] */                                               \
      arm_access_memory(load, down, pre, u8, imm);                            \
      break;                                                                  \
                                                                              \
    case 0x56:                                                                \
      /* STRB rd, [rn - imm]! */                                              \
      arm_access_memory(store, down, pre_wb, u8, imm);                        \
      break;                                                                  \
                                                                              \
    case 0x57:                                                                \
      /* LDRB rd, [rn - imm]! */                                              \
      arm_access_memory(load, down, pre_wb, u8, imm);                         \
      break;                                                                  \
                                                                              \
    case 0x58:                                                                \
      /* STR rd, [rn + imm] */                                                \
      arm_access_memory(store, up, pre, u32, imm);                            \
      break;                                                                  \
                                                                              \
    case 0x59:                                                                \
      /* LDR rd, [rn + imm] */                                                \
      arm_ldr_pc_pool_or_mem(1, up);                                          \
      break;                                                                  \
                                                                              \
    case 0x5A:                                                                \
      /* STR rd, [rn + imm]! */                                               \
      arm_access_memory(store, up, pre_wb, u32, imm);                         \
      break;                                                                  \
                                                                              \
    case 0x5B:                                                                \
      /* LDR rd, [rn + imm]! */                                               \
      arm_access_memory(load, up, pre_wb, u32, imm);                          \
      break;                                                                  \
                                                                              \
    case 0x5C:                                                                \
      /* STRB rd, [rn + imm] */                                               \
      arm_access_memory(store, up, pre, u8, imm);                             \
      break;                                                                  \
                                                                              \
    case 0x5D:                                                                \
      /* LDRB rd, [rn + imm] */                                               \
      arm_access_memory(load, up, pre, u8, imm);                              \
      break;                                                                  \
                                                                              \
    case 0x5E:                                                                \
      /* STRB rd, [rn + imm]! */                                              \
      arm_access_memory(store, up, pre_wb, u8, imm);                          \
      break;                                                                  \
                                                                              \
    case 0x5F:                                                                \
      /* LDRBT rd, [rn + imm]! */                                             \
      arm_access_memory(load, up, pre_wb, u8, imm);                           \
      break;                                                                  \
                                                                              \
    case 0x60:                                                                \
      /* STR rd, [rn], -rm */                                                 \
      arm_access_memory(store, down, post, u32, reg);                         \
      break;                                                                  \
                                                                              \
    case 0x61:                                                                \
      /* LDR rd, [rn], -rm */                                                 \
      arm_access_memory(load, down, post, u32, reg);                          \
      break;                                                                  \
                                                                              \
    case 0x62:                                                                \
      /* STRT rd, [rn], -rm */                                                \
      arm_access_memory(store, down, post, u32, reg);                         \
      break;                                                                  \
                                                                              \
    case 0x63:                                                                \
      /* LDRT rd, [rn], -rm */                                                \
      arm_access_memory(load, down, post, u32, reg);                          \
      break;                                                                  \
                                                                              \
    case 0x64:                                                                \
      /* STRB rd, [rn], -rm */                                                \
      arm_access_memory(store, down, post, u8, reg);                          \
      break;                                                                  \
                                                                              \
    case 0x65:                                                                \
      /* LDRB rd, [rn], -rm */                                                \
      arm_access_memory(load, down, post, u8, reg);                           \
      break;                                                                  \
                                                                              \
    case 0x66:                                                                \
      /* STRBT rd, [rn], -rm */                                               \
      arm_access_memory(store, down, post, u8, reg);                          \
      break;                                                                  \
                                                                              \
    case 0x67:                                                                \
      /* LDRBT rd, [rn], -rm */                                               \
      arm_access_memory(load, down, post, u8, reg);                           \
      break;                                                                  \
                                                                              \
    case 0x68:                                                                \
      /* STR rd, [rn], +rm */                                                 \
      arm_access_memory(store, up, post, u32, reg);                           \
      break;                                                                  \
                                                                              \
    case 0x69:                                                                \
      /* LDR rd, [rn], +rm */                                                 \
      arm_access_memory(load, up, post, u32, reg);                            \
      break;                                                                  \
                                                                              \
    case 0x6A:                                                                \
      /* STRT rd, [rn], +rm */                                                \
      arm_access_memory(store, up, post, u32, reg);                           \
      break;                                                                  \
                                                                              \
    case 0x6B:                                                                \
      /* LDRT rd, [rn], +rm */                                                \
      arm_access_memory(load, up, post, u32, reg);                            \
      break;                                                                  \
                                                                              \
    case 0x6C:                                                                \
      /* STRB rd, [rn], +rm */                                                \
      arm_access_memory(store, up, post, u8, reg);                            \
      break;                                                                  \
                                                                              \
    case 0x6D:                                                                \
      /* LDRB rd, [rn], +rm */                                                \
      arm_access_memory(load, up, post, u8, reg);                             \
      break;                                                                  \
                                                                              \
    case 0x6E:                                                                \
      /* STRBT rd, [rn], +rm */                                               \
      arm_access_memory(store, up, post, u8, reg);                            \
      break;                                                                  \
                                                                              \
    case 0x6F:                                                                \
      /* LDRBT rd, [rn], +rm */                                               \
      arm_access_memory(load, up, post, u8, reg);                             \
      break;                                                                  \
                                                                              \
    case 0x70:                                                                \
      /* STR rd, [rn - rm] */                                                 \
      arm_access_memory(store, down, pre, u32, reg);                          \
      break;                                                                  \
                                                                              \
    case 0x71:                                                                \
      /* LDR rd, [rn - rm] */                                                 \
      arm_access_memory(load, down, pre, u32, reg);                           \
      break;                                                                  \
                                                                              \
    case 0x72:                                                                \
      /* STR rd, [rn - rm]! */                                                \
      arm_access_memory(store, down, pre_wb, u32, reg);                       \
      break;                                                                  \
                                                                              \
    case 0x73:                                                                \
      /* LDR rd, [rn - rm]! */                                                \
      arm_access_memory(load, down, pre_wb, u32, reg);                        \
      break;                                                                  \
                                                                              \
    case 0x74:                                                                \
      /* STRB rd, [rn - rm] */                                                \
      arm_access_memory(store, down, pre, u8, reg);                           \
      break;                                                                  \
                                                                              \
    case 0x75:                                                                \
      /* LDRB rd, [rn - rm] */                                                \
      arm_access_memory(load, down, pre, u8, reg);                            \
      break;                                                                  \
                                                                              \
    case 0x76:                                                                \
      /* STRB rd, [rn - rm]! */                                               \
      arm_access_memory(store, down, pre_wb, u8, reg);                        \
      break;                                                                  \
                                                                              \
    case 0x77:                                                                \
      /* LDRB rd, [rn - rm]! */                                               \
      arm_access_memory(load, down, pre_wb, u8, reg);                         \
      break;                                                                  \
                                                                              \
    case 0x78:                                                                \
      /* STR rd, [rn + rm] */                                                 \
      arm_access_memory(store, up, pre, u32, reg);                            \
      break;                                                                  \
                                                                              \
    case 0x79:                                                                \
      /* LDR rd, [rn + rm] */                                                 \
      arm_access_memory(load, up, pre, u32, reg);                             \
      break;                                                                  \
                                                                              \
    case 0x7A:                                                                \
      /* STR rd, [rn + rm]! */                                                \
      arm_access_memory(store, up, pre_wb, u32, reg);                         \
      break;                                                                  \
                                                                              \
    case 0x7B:                                                                \
      /* LDR rd, [rn + rm]! */                                                \
      arm_access_memory(load, up, pre_wb, u32, reg);                          \
      break;                                                                  \
                                                                              \
    case 0x7C:                                                                \
      /* STRB rd, [rn + rm] */                                                \
      arm_access_memory(store, up, pre, u8, reg);                             \
      break;                                                                  \
                                                                              \
    case 0x7D:                                                                \
      /* LDRB rd, [rn + rm] */                                                \
      arm_access_memory(load, up, pre, u8, reg);                              \
      break;                                                                  \
                                                                              \
    case 0x7E:                                                                \
      /* STRB rd, [rn + rm]! */                                               \
      arm_access_memory(store, up, pre_wb, u8, reg);                          \
      break;                                                                  \
                                                                              \
    case 0x7F:                                                                \
      /* LDRBT rd, [rn + rm]! */                                              \
      arm_access_memory(load, up, pre_wb, u8, reg);                           \
      break;                                                                  \
                                                                              \
    case 0x80:                                                                \
      /* STMDA rn, rlist */                                                   \
      arm_block_memory(store, down_a, no, no);                                \
      break;                                                                  \
                                                                              \
    case 0x81:                                                                \
      /* LDMDA rn, rlist */                                                   \
      arm_block_memory(load, down_a, no, no);                                 \
      break;                                                                  \
                                                                              \
    case 0x82:                                                                \
      /* STMDA rn!, rlist */                                                  \
      arm_block_memory(store, down_a, down, no);                              \
      break;                                                                  \
                                                                              \
    case 0x83:                                                                \
      /* LDMDA rn!, rlist */                                                  \
      arm_block_memory(load, down_a, down, no);                               \
      break;                                                                  \
                                                                              \
    case 0x84:                                                                \
      /* STMDA rn, rlist^ */                                                  \
      arm_block_memory(store, down_a, no, yes);                               \
      break;                                                                  \
                                                                              \
    case 0x85:                                                                \
      /* LDMDA rn, rlist^ */                                                  \
      arm_block_memory(load, down_a, no, yes);                                \
      break;                                                                  \
                                                                              \
    case 0x86:                                                                \
      /* STMDA rn!, rlist^ */                                                 \
      arm_block_memory(store, down_a, down, yes);                             \
      break;                                                                  \
                                                                              \
    case 0x87:                                                                \
      /* LDMDA rn!, rlist^ */                                                 \
      arm_block_memory(load, down_a, down, yes);                              \
      break;                                                                  \
                                                                              \
    case 0x88:                                                                \
      /* STMIA rn, rlist */                                                   \
      arm_block_memory(store, no, no, no);                                    \
      break;                                                                  \
                                                                              \
    case 0x89:                                                                \
      /* LDMIA rn, rlist */                                                   \
      arm_block_memory(load, no, no, no);                                     \
      break;                                                                  \
                                                                              \
    case 0x8A:                                                                \
      /* STMIA rn!, rlist */                                                  \
      arm_block_memory(store, no, up, no);                                    \
      break;                                                                  \
                                                                              \
    case 0x8B:                                                                \
      /* LDMIA rn!, rlist */                                                  \
      arm_block_memory(load, no, up, no);                                     \
      break;                                                                  \
                                                                              \
    case 0x8C:                                                                \
      /* STMIA rn, rlist^ */                                                  \
      arm_block_memory(store, no, no, yes);                                   \
      break;                                                                  \
                                                                              \
    case 0x8D:                                                                \
      /* LDMIA rn, rlist^ */                                                  \
      arm_block_memory(load, no, no, yes);                                    \
      break;                                                                  \
                                                                              \
    case 0x8E:                                                                \
      /* STMIA rn!, rlist^ */                                                 \
      arm_block_memory(store, no, up, yes);                                   \
      break;                                                                  \
                                                                              \
    case 0x8F:                                                                \
      /* LDMIA rn!, rlist^ */                                                 \
      arm_block_memory(load, no, up, yes);                                    \
      break;                                                                  \
                                                                              \
    case 0x90:                                                                \
      /* STMDB rn, rlist */                                                   \
      arm_block_memory(store, down_b, no, no);                                \
      break;                                                                  \
                                                                              \
    case 0x91:                                                                \
      /* LDMDB rn, rlist */                                                   \
      arm_block_memory(load, down_b, no, no);                                 \
      break;                                                                  \
                                                                              \
    case 0x92:                                                                \
      /* STMDB rn!, rlist */                                                  \
      arm_block_memory(store, down_b, down, no);                              \
      break;                                                                  \
                                                                              \
    case 0x93:                                                                \
      /* LDMDB rn!, rlist */                                                  \
      arm_block_memory(load, down_b, down, no);                               \
      break;                                                                  \
                                                                              \
    case 0x94:                                                                \
      /* STMDB rn, rlist^ */                                                  \
      arm_block_memory(store, down_b, no, yes);                               \
      break;                                                                  \
                                                                              \
    case 0x95:                                                                \
      /* LDMDB rn, rlist^ */                                                  \
      arm_block_memory(load, down_b, no, yes);                                \
      break;                                                                  \
                                                                              \
    case 0x96:                                                                \
      /* STMDB rn!, rlist^ */                                                 \
      arm_block_memory(store, down_b, down, yes);                             \
      break;                                                                  \
                                                                              \
    case 0x97:                                                                \
      /* LDMDB rn!, rlist^ */                                                 \
      arm_block_memory(load, down_b, down, yes);                              \
      break;                                                                  \
                                                                              \
    case 0x98:                                                                \
      /* STMIB rn, rlist */                                                   \
      arm_block_memory(store, up, no, no);                                    \
      break;                                                                  \
                                                                              \
    case 0x99:                                                                \
      /* LDMIB rn, rlist */                                                   \
      arm_block_memory(load, up, no, no);                                     \
      break;                                                                  \
                                                                              \
    case 0x9A:                                                                \
      /* STMIB rn!, rlist */                                                  \
      arm_block_memory(store, up, up, no);                                    \
      break;                                                                  \
                                                                              \
    case 0x9B:                                                                \
      /* LDMIB rn!, rlist */                                                  \
      arm_block_memory(load, up, up, no);                                     \
      break;                                                                  \
                                                                              \
    case 0x9C:                                                                \
      /* STMIB rn, rlist^ */                                                  \
      arm_block_memory(store, up, no, yes);                                   \
      break;                                                                  \
                                                                              \
    case 0x9D:                                                                \
      /* LDMIB rn, rlist^ */                                                  \
      arm_block_memory(load, up, no, yes);                                    \
      break;                                                                  \
                                                                              \
    case 0x9E:                                                                \
      /* STMIB rn!, rlist^ */                                                 \
      arm_block_memory(store, up, up, yes);                                   \
      break;                                                                  \
                                                                              \
    case 0x9F:                                                                \
      /* LDMIB rn!, rlist^ */                                                 \
      arm_block_memory(load, up, up, yes);                                    \
      break;                                                                  \
                                                                              \
    case 0xA0 ... 0xAF:                                                       \
    {                                                                         \
      /* B offset */                                                          \
      arm_b();                                                                \
      break;                                                                  \
    }                                                                         \
                                                                              \
    case 0xB0 ... 0xBF:                                                       \
    {                                                                         \
      /* BL offset */                                                         \
      arm_bl();                                                               \
      break;                                                                  \
    }                                                                         \
                                                                              \
    case 0xF0 ... 0xFF:                                                       \
    {                                                                         \
      u32 swinum = (opcode >> 16) & 0xFF;                                     \
      if (swinum == 6) {                                                      \
        cycle_count += 64;   /* Big under-estimation here */                  \
        arm_hle_div(arm);                                                     \
      }                                                                       \
      else if (swinum == 7) {                                                 \
        cycle_count += 64;   /* Big under-estimation here */                  \
        arm_hle_div_arm(arm);                                                 \
      }                                                                       \
      else {                                                                  \
        arm_swi();                                                            \
      }                                                                       \
      break;                                                                  \
    }                                                                         \
  }                                                                           \
                                                                              \
  pc += 4                                                                     \

#define arm_flag_status()                                                     \

/* See the (low word) BL case in translate_thumb_instruction.  Only the MIPS
 * emitter is built and verified in this tree; other back ends keep upstream
 * behaviour. */
#if defined(MIPS_ARCH) && !defined(NO_BL_FIX)
#define thumb_bl_low_alone(lr_value) {                                        \
  generate_load_imm(reg_a0, (lr_value));                                      \
  generate_store_reg(reg_a0, REG_LR);                                         \
}
#else
#define thumb_bl_low_alone(lr_value) do { (void)(lr_value); } while (0)
#endif

#define translate_thumb_instruction()                                         \
  flag_status = block_data[block_data_position].flag_data;                    \
  check_pc_region(pc);                                                        \
  last_opcode = opcode;                                                       \
  opcode = readaddress16(pc_address_block, (pc & 0x7FFF));                    \
  emit_trace_thumb_instruction(pc);                                           \
  u8 hiop = opcode >> 8;                                                      \
                                                                              \
  switch(hiop)                                                                \
  {                                                                           \
    case 0x00 ... 0x07:                                                       \
      /* LSL rd, rs, imm */                                                   \
      thumb_shift(shift, lsl, imm);                                           \
      break;                                                                  \
                                                                              \
    case 0x08 ... 0x0F:                                                       \
      /* LSR rd, rs, imm */                                                   \
      thumb_shift(shift, lsr, imm);                                           \
      break;                                                                  \
                                                                              \
    case 0x10 ... 0x17:                                                       \
      /* ASR rd, rs, imm */                                                   \
      thumb_shift(shift, asr, imm);                                           \
      break;                                                                  \
                                                                              \
    case 0x18 ... 0x19:                                                       \
      /* ADD rd, rs, rn */                                                    \
      thumb_data_proc(add_sub, adds, reg, rd, rs, rn);                        \
      break;                                                                  \
                                                                              \
    case 0x1A ... 0x1B:                                                       \
      /* SUB rd, rs, rn */                                                    \
      thumb_data_proc(add_sub, subs, reg, rd, rs, rn);                        \
      break;                                                                  \
                                                                              \
    case 0x1C ... 0x1D:                                                       \
      /* ADD rd, rs, imm */                                                   \
      thumb_data_proc(add_sub_imm, adds, imm, rd, rs, imm);                   \
      break;                                                                  \
                                                                              \
    case 0x1E ... 0x1F:                                                       \
      /* SUB rd, rs, imm */                                                   \
      thumb_data_proc(add_sub_imm, subs, imm, rd, rs, imm);                   \
      break;                                                                  \
                                                                              \
    /* MOV r0..7, imm */                                                      \
    case 0x20: thumb_data_proc_unary(imm, movs, imm, 0, imm); break;          \
    case 0x21: thumb_data_proc_unary(imm, movs, imm, 1, imm); break;          \
    case 0x22: thumb_data_proc_unary(imm, movs, imm, 2, imm); break;          \
    case 0x23: thumb_data_proc_unary(imm, movs, imm, 3, imm); break;          \
    case 0x24: thumb_data_proc_unary(imm, movs, imm, 4, imm); break;          \
    case 0x25: thumb_data_proc_unary(imm, movs, imm, 5, imm); break;          \
    case 0x26: thumb_data_proc_unary(imm, movs, imm, 6, imm); break;          \
    case 0x27: thumb_data_proc_unary(imm, movs, imm, 7, imm); break;          \
                                                                              \
    /* CMP r0, imm */                                                         \
    case 0x28: thumb_data_proc_test(imm, cmp, imm, 0, imm); break;            \
    case 0x29: thumb_data_proc_test(imm, cmp, imm, 1, imm); break;            \
    case 0x2A: thumb_data_proc_test(imm, cmp, imm, 2, imm); break;            \
    case 0x2B: thumb_data_proc_test(imm, cmp, imm, 3, imm); break;            \
    case 0x2C: thumb_data_proc_test(imm, cmp, imm, 4, imm); break;            \
    case 0x2D: thumb_data_proc_test(imm, cmp, imm, 5, imm); break;            \
    case 0x2E: thumb_data_proc_test(imm, cmp, imm, 6, imm); break;            \
    case 0x2F: thumb_data_proc_test(imm, cmp, imm, 7, imm); break;            \
                                                                              \
    /* ADD r0..7, imm */                                                      \
    case 0x30: thumb_data_proc(imm, adds, imm, 0, 0, imm); break;             \
    case 0x31: thumb_data_proc(imm, adds, imm, 1, 1, imm); break;             \
    case 0x32: thumb_data_proc(imm, adds, imm, 2, 2, imm); break;             \
    case 0x33: thumb_data_proc(imm, adds, imm, 3, 3, imm); break;             \
    case 0x34: thumb_data_proc(imm, adds, imm, 4, 4, imm); break;             \
    case 0x35: thumb_data_proc(imm, adds, imm, 5, 5, imm); break;             \
    case 0x36: thumb_data_proc(imm, adds, imm, 6, 6, imm); break;             \
    case 0x37: thumb_data_proc(imm, adds, imm, 7, 7, imm); break;             \
                                                                              \
    /* SUB r0..7, imm */                                                      \
    case 0x38: thumb_data_proc(imm, subs, imm, 0, 0, imm); break;             \
    case 0x39: thumb_data_proc(imm, subs, imm, 1, 1, imm); break;             \
    case 0x3A: thumb_data_proc(imm, subs, imm, 2, 2, imm); break;             \
    case 0x3B: thumb_data_proc(imm, subs, imm, 3, 3, imm); break;             \
    case 0x3C: thumb_data_proc(imm, subs, imm, 4, 4, imm); break;             \
    case 0x3D: thumb_data_proc(imm, subs, imm, 5, 5, imm); break;             \
    case 0x3E: thumb_data_proc(imm, subs, imm, 6, 6, imm); break;             \
    case 0x3F: thumb_data_proc(imm, subs, imm, 7, 7, imm); break;             \
                                                                              \
    case 0x40:                                                                \
      switch((opcode >> 6) & 0x03)                                            \
      {                                                                       \
        case 0x00:                                                            \
          /* AND rd, rs */                                                    \
          thumb_data_proc(alu_op, ands, reg, rd, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x01:                                                            \
          /* EOR rd, rs */                                                    \
          thumb_data_proc(alu_op, eors, reg, rd, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x02:                                                            \
          /* LSL rd, rs */                                                    \
          thumb_shift(alu_op, lsl, reg);                                      \
          break;                                                              \
                                                                              \
        case 0x03:                                                            \
          /* LSR rd, rs */                                                    \
          thumb_shift(alu_op, lsr, reg);                                      \
          break;                                                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x41:                                                                \
      switch((opcode >> 6) & 0x03)                                            \
      {                                                                       \
        case 0x00:                                                            \
          /* ASR rd, rs */                                                    \
          thumb_shift(alu_op, asr, reg);                                      \
          break;                                                              \
                                                                              \
        case 0x01:                                                            \
          /* ADC rd, rs */                                                    \
          thumb_data_proc(alu_op, adcs, reg, rd, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x02:                                                            \
          /* SBC rd, rs */                                                    \
          thumb_data_proc(alu_op, sbcs, reg, rd, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x03:                                                            \
          /* ROR rd, rs */                                                    \
          thumb_shift(alu_op, ror, reg);                                      \
          break;                                                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x42:                                                                \
      switch((opcode >> 6) & 0x03)                                            \
      {                                                                       \
        case 0x00:                                                            \
          /* TST rd, rs */                                                    \
          thumb_data_proc_test(alu_op, tst, reg, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x01:                                                            \
          /* NEG rd, rs */                                                    \
          thumb_data_proc_unary(alu_op, neg, reg, rd, rs);                    \
          break;                                                              \
                                                                              \
        case 0x02:                                                            \
          /* CMP rd, rs */                                                    \
          thumb_data_proc_test(alu_op, cmp, reg, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x03:                                                            \
          /* CMN rd, rs */                                                    \
          thumb_data_proc_test(alu_op, cmn, reg, rd, rs);                     \
          break;                                                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x43:                                                                \
      switch((opcode >> 6) & 0x03)                                            \
      {                                                                       \
        case 0x00:                                                            \
          /* ORR rd, rs */                                                    \
          thumb_data_proc(alu_op, orrs, reg, rd, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x01:                                                            \
          /* MUL rd, rs */                                                    \
          thumb_data_proc(alu_op, muls, reg, rd, rs, rd);                     \
          cycle_count += 2;  /* Between 1 and 4 extra cycles */               \
          break;                                                              \
                                                                              \
        case 0x02:                                                            \
          /* BIC rd, rs */                                                    \
          thumb_data_proc(alu_op, bics, reg, rd, rd, rs);                     \
          break;                                                              \
                                                                              \
        case 0x03:                                                            \
          /* MVN rd, rs */                                                    \
          thumb_data_proc_unary(alu_op, mvns, reg, rd, rs);                   \
          break;                                                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x44:                                                                \
      /* ADD rd, rs */                                                        \
      thumb_data_proc_hi(add);                                                \
      break;                                                                  \
                                                                              \
    case 0x45:                                                                \
      /* CMP rd, rs */                                                        \
      thumb_data_proc_test_hi(cmp);                                           \
      break;                                                                  \
                                                                              \
    case 0x46:                                                                \
      /* MOV rd, rs */                                                        \
      thumb_data_proc_mov_hi();                                               \
      break;                                                                  \
                                                                              \
    case 0x47:                                                                \
      /* BX rs */                                                             \
      thumb_bx();                                                             \
      break;                                                                  \
                                                                              \
    case 0x48 ... 0x4F:                                                       \
      /* LDR r0..7, [pc + imm] */                                             \
      {                                                                       \
        thumb_decode_imm();                                                   \
        u32 rdreg = (hiop & 7);                                               \
        u32 aoff = (pc & ~2) + (imm*4) + 4;                                   \
        /* ROM + same page -> optimize as const load */                       \
        if (!ram_region && (((aoff + 4) >> 15) == (pc >> 15))) {              \
          u32 value = readaddress32(pc_address_block, (aoff & 0x7FFF));       \
          thumb_load_pc_pool_const(rdreg, value);                             \
        } else {                                                              \
          thumb_access_memory(load, imm, rdreg, 0, 0, pc_relative, aoff, u32);\
        }                                                                     \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x50 ... 0x51:                                                       \
      /* STR rd, [rb + ro] */                                                 \
      thumb_access_memory(store, mem_reg, rd, rb, ro, reg_reg, 0, u32);       \
      break;                                                                  \
                                                                              \
    case 0x52 ... 0x53:                                                       \
      /* STRH rd, [rb + ro] */                                                \
      thumb_access_memory(store, mem_reg, rd, rb, ro, reg_reg, 0, u16);       \
      break;                                                                  \
                                                                              \
    case 0x54 ... 0x55:                                                       \
      /* STRB rd, [rb + ro] */                                                \
      thumb_access_memory(store, mem_reg, rd, rb, ro, reg_reg, 0, u8);        \
      break;                                                                  \
                                                                              \
    case 0x56 ... 0x57:                                                       \
      /* LDSB rd, [rb + ro] */                                                \
      thumb_access_memory(load, mem_reg, rd, rb, ro, reg_reg, 0, s8);         \
      break;                                                                  \
                                                                              \
    case 0x58 ... 0x59:                                                       \
      /* LDR rd, [rb + ro] */                                                 \
      thumb_access_memory(load, mem_reg, rd, rb, ro, reg_reg, 0, u32);        \
      break;                                                                  \
                                                                              \
    case 0x5A ... 0x5B:                                                       \
      /* LDRH rd, [rb + ro] */                                                \
      thumb_access_memory(load, mem_reg, rd, rb, ro, reg_reg, 0, u16);        \
      break;                                                                  \
                                                                              \
    case 0x5C ... 0x5D:                                                       \
      /* LDRB rd, [rb + ro] */                                                \
      thumb_access_memory(load, mem_reg, rd, rb, ro, reg_reg, 0, u8);         \
      break;                                                                  \
                                                                              \
    case 0x5E ... 0x5F:                                                       \
      /* LDSH rd, [rb + ro] */                                                \
      thumb_access_memory(load, mem_reg, rd, rb, ro, reg_reg, 0, s16);        \
      break;                                                                  \
                                                                              \
    case 0x60 ... 0x67:                                                       \
      /* STR rd, [rb + imm] */                                                \
      thumb_access_memory(store, mem_imm, rd, rb, 0, reg_imm, (imm * 4),      \
       u32);                                                                  \
      break;                                                                  \
                                                                              \
    case 0x68 ... 0x6F:                                                       \
      /* LDR rd, [rb + imm] */                                                \
      thumb_access_memory(load, mem_imm, rd, rb, 0, reg_imm, (imm * 4), u32); \
      break;                                                                  \
                                                                              \
    case 0x70 ... 0x77:                                                       \
      /* STRB rd, [rb + imm] */                                               \
      thumb_access_memory(store, mem_imm, rd, rb, 0, reg_imm, imm, u8);       \
      break;                                                                  \
                                                                              \
    case 0x78 ... 0x7F:                                                       \
      /* LDRB rd, [rb + imm] */                                               \
      thumb_access_memory(load, mem_imm, rd, rb, 0, reg_imm, imm, u8);        \
      break;                                                                  \
                                                                              \
    case 0x80 ... 0x87:                                                       \
      /* STRH rd, [rb + imm] */                                               \
      thumb_access_memory(store, mem_imm, rd, rb, 0, reg_imm,                 \
       (imm * 2), u16);                                                       \
      break;                                                                  \
                                                                              \
    case 0x88 ... 0x8F:                                                       \
      /* LDRH rd, [rb + imm] */                                               \
      thumb_access_memory(load, mem_imm, rd, rb, 0, reg_imm, (imm * 2), u16); \
      break;                                                                  \
                                                                              \
    /* STR r0..7, [sp + imm] */                                               \
    case 0x90:                                                                \
      thumb_access_memory(store, imm, 0, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
    case 0x91:                                                                \
      thumb_access_memory(store, imm, 1, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
    case 0x92:                                                                \
      thumb_access_memory(store, imm, 2, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
    case 0x93:                                                                \
      thumb_access_memory(store, imm, 3, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
    case 0x94:                                                                \
      thumb_access_memory(store, imm, 4, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
    case 0x95:                                                                \
      thumb_access_memory(store, imm, 5, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
    case 0x96:                                                                \
      thumb_access_memory(store, imm, 6, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
    case 0x97:                                                                \
      thumb_access_memory(store, imm, 7, 13, 0, reg_imm_sp, imm, u32);        \
      break;                                                                  \
                                                                              \
    /* LDR r0..7, [sp + imm] */                                               \
    case 0x98:                                                                \
      thumb_access_memory(load, imm, 0, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
    case 0x99:                                                                \
      thumb_access_memory(load, imm, 1, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
    case 0x9A:                                                                \
      thumb_access_memory(load, imm, 2, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
    case 0x9B:                                                                \
      thumb_access_memory(load, imm, 3, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
    case 0x9C:                                                                \
      thumb_access_memory(load, imm, 4, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
    case 0x9D:                                                                \
      thumb_access_memory(load, imm, 5, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
    case 0x9E:                                                                \
      thumb_access_memory(load, imm, 6, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
    case 0x9F:                                                                \
      thumb_access_memory(load, imm, 7, 13, 0, reg_imm_sp, imm, u32);         \
      break;                                                                  \
                                                                              \
    /* ADD r0..7, pc, +imm */                                                 \
    case 0xA0: thumb_load_pc(0); break;                                       \
    case 0xA1: thumb_load_pc(1); break;                                       \
    case 0xA2: thumb_load_pc(2); break;                                       \
    case 0xA3: thumb_load_pc(3); break;                                       \
    case 0xA4: thumb_load_pc(4); break;                                       \
    case 0xA5: thumb_load_pc(5); break;                                       \
    case 0xA6: thumb_load_pc(6); break;                                       \
    case 0xA7: thumb_load_pc(7); break;                                       \
                                                                              \
    /* ADD r0..7, sp, +imm */                                                 \
    case 0xA8: thumb_load_sp(0); break;                                       \
    case 0xA9: thumb_load_sp(1); break;                                       \
    case 0xAA: thumb_load_sp(2); break;                                       \
    case 0xAB: thumb_load_sp(3); break;                                       \
    case 0xAC: thumb_load_sp(4); break;                                       \
    case 0xAD: thumb_load_sp(5); break;                                       \
    case 0xAE: thumb_load_sp(6); break;                                       \
    case 0xAF: thumb_load_sp(7); break;                                       \
                                                                              \
    case 0xB0 ... 0xB3:                                                       \
      if((opcode >> 7) & 0x01)                                                \
      {                                                                       \
        /* ADD sp, -imm */                                                    \
        thumb_adjust_sp(down);                                                \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        /* ADD sp, +imm */                                                    \
        thumb_adjust_sp(up);                                                  \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0xB4:                                                                \
      /* PUSH rlist */                                                        \
      thumb_block_memory(store, down, no, 13);                                \
      break;                                                                  \
                                                                              \
    case 0xB5:                                                                \
      /* PUSH rlist, lr */                                                    \
      thumb_block_memory(store, push_lr, push_lr, 13);                        \
      break;                                                                  \
                                                                              \
    case 0xBC:                                                                \
      /* POP rlist */                                                         \
      thumb_block_memory(load, no, up, 13);                                   \
      break;                                                                  \
                                                                              \
    case 0xBD:                                                                \
      /* POP rlist, pc */                                                     \
      thumb_block_memory(load, no, pop_pc, 13);                               \
      break;                                                                  \
                                                                              \
    case 0xC0:                                                                \
      /* STMIA r0!, rlist */                                                  \
      thumb_block_memory(store, no, up, 0);                                   \
      break;                                                                  \
                                                                              \
    case 0xC1:                                                                \
      /* STMIA r1!, rlist */                                                  \
      thumb_block_memory(store, no, up, 1);                                   \
      break;                                                                  \
                                                                              \
    case 0xC2:                                                                \
      /* STMIA r2!, rlist */                                                  \
      thumb_block_memory(store, no, up, 2);                                   \
      break;                                                                  \
                                                                              \
    case 0xC3:                                                                \
      /* STMIA r3!, rlist */                                                  \
      thumb_block_memory(store, no, up, 3);                                   \
      break;                                                                  \
                                                                              \
    case 0xC4:                                                                \
      /* STMIA r4!, rlist */                                                  \
      thumb_block_memory(store, no, up, 4);                                   \
      break;                                                                  \
                                                                              \
    case 0xC5:                                                                \
      /* STMIA r5!, rlist */                                                  \
      thumb_block_memory(store, no, up, 5);                                   \
      break;                                                                  \
                                                                              \
    case 0xC6:                                                                \
      /* STMIA r6!, rlist */                                                  \
      thumb_block_memory(store, no, up, 6);                                   \
      break;                                                                  \
                                                                              \
    case 0xC7:                                                                \
      /* STMIA r7!, rlist */                                                  \
      thumb_block_memory(store, no, up, 7);                                   \
      break;                                                                  \
                                                                              \
    case 0xC8:                                                                \
      /* LDMIA r0!, rlist */                                                  \
      thumb_block_memory(load, no, up, 0);                                    \
      break;                                                                  \
                                                                              \
    case 0xC9:                                                                \
      /* LDMIA r1!, rlist */                                                  \
      thumb_block_memory(load, no, up, 1);                                    \
      break;                                                                  \
                                                                              \
    case 0xCA:                                                                \
      /* LDMIA r2!, rlist */                                                  \
      thumb_block_memory(load, no, up, 2);                                    \
      break;                                                                  \
                                                                              \
    case 0xCB:                                                                \
      /* LDMIA r3!, rlist */                                                  \
      thumb_block_memory(load, no, up, 3);                                    \
      break;                                                                  \
                                                                              \
    case 0xCC:                                                                \
      /* LDMIA r4!, rlist */                                                  \
      thumb_block_memory(load, no, up, 4);                                    \
      break;                                                                  \
                                                                              \
    case 0xCD:                                                                \
      /* LDMIA r5!, rlist */                                                  \
      thumb_block_memory(load, no, up, 5);                                    \
      break;                                                                  \
                                                                              \
    case 0xCE:                                                                \
      /* LDMIA r6!, rlist */                                                  \
      thumb_block_memory(load, no, up, 6);                                    \
      break;                                                                  \
                                                                              \
    case 0xCF:                                                                \
      /* LDMIA r7!, rlist */                                                  \
      thumb_block_memory(load, no, up, 7);                                    \
      break;                                                                  \
                                                                              \
    case 0xD0:                                                                \
      /* BEQ label */                                                         \
      thumb_conditional_branch(eq);                                           \
      break;                                                                  \
                                                                              \
    case 0xD1:                                                                \
      /* BNE label */                                                         \
      thumb_conditional_branch(ne);                                           \
      break;                                                                  \
                                                                              \
    case 0xD2:                                                                \
      /* BCS label */                                                         \
      thumb_conditional_branch(cs);                                           \
      break;                                                                  \
                                                                              \
    case 0xD3:                                                                \
      /* BCC label */                                                         \
      thumb_conditional_branch(cc);                                           \
      break;                                                                  \
                                                                              \
    case 0xD4:                                                                \
      /* BMI label */                                                         \
      thumb_conditional_branch(mi);                                           \
      break;                                                                  \
                                                                              \
    case 0xD5:                                                                \
      /* BPL label */                                                         \
      thumb_conditional_branch(pl);                                           \
      break;                                                                  \
                                                                              \
    case 0xD6:                                                                \
      /* BVS label */                                                         \
      thumb_conditional_branch(vs);                                           \
      break;                                                                  \
                                                                              \
    case 0xD7:                                                                \
      /* BVC label */                                                         \
      thumb_conditional_branch(vc);                                           \
      break;                                                                  \
                                                                              \
    case 0xD8:                                                                \
      /* BHI label */                                                         \
      thumb_conditional_branch(hi);                                           \
      break;                                                                  \
                                                                              \
    case 0xD9:                                                                \
      /* BLS label */                                                         \
      thumb_conditional_branch(ls);                                           \
      break;                                                                  \
                                                                              \
    case 0xDA:                                                                \
      /* BGE label */                                                         \
      thumb_conditional_branch(ge);                                           \
      break;                                                                  \
                                                                              \
    case 0xDB:                                                                \
      /* BLT label */                                                         \
      thumb_conditional_branch(lt);                                           \
      break;                                                                  \
                                                                              \
    case 0xDC:                                                                \
      /* BGT label */                                                         \
      thumb_conditional_branch(gt);                                           \
      break;                                                                  \
                                                                              \
    case 0xDD:                                                                \
      /* BLE label */                                                         \
      thumb_conditional_branch(le);                                           \
      break;                                                                  \
                                                                              \
    case 0xDF:                                                                \
    {                                                                         \
      u32 swinum = opcode & 0xFF;                                             \
      if (swinum == 6) {                                                      \
        cycle_count += 64;   /* Big under-estimation here */                  \
        arm_hle_div(thumb);                                                   \
      }                                                                       \
      else if (swinum == 7) {                                                 \
        cycle_count += 64;   /* Big under-estimation here */                  \
        arm_hle_div_arm(thumb);                                               \
      }                                                                       \
      else {                                                                  \
        thumb_swi();                                                          \
      }                                                                       \
      break;                                                                  \
    }                                                                         \
                                                                              \
    case 0xE0 ... 0xE7:                                                       \
    {                                                                         \
      /* B label */                                                           \
      thumb_b();                                                              \
      break;                                                                  \
    }                                                                         \
                                                                              \
    case 0xF0 ... 0xF7:                                                       \
    {                                                                         \
      /* (low word) BL label */                                               \
      /* Normally fused with the high word that follows (thumb_bl).  But a    \
         translation gate at the high word -- or MAX_BLOCK_SIZE / the RAM-end \
         clamp -- ends the block right here, and the high word then starts    \
         a block of its own as thumb_blh, which computes its target from LR.  \
         So when this is the block's last instruction, perform the low        \
         word's architectural effect: LR = PC + 4 + (offset << 12).  Without  \
         it the high word branched to (stale LR + offset). */                 \
      if((pc + 2) == block_end_pc)                                            \
      {                                                                       \
        u32 bl_lr = pc + 4 + ((s32)((opcode & 0x07FF) << 21) >> 9);           \
        thumb_bl_low_alone(bl_lr);                                            \
      }                                                                       \
      break;                                                                  \
    }                                                                         \
                                                                              \
    case 0xF8 ... 0xFF:                                                       \
    {                                                                         \
      /* (high word) BL label */                                              \
      /* This might not be preceeding a BL low word (Golden Sun 2), if so     \
         it must be handled like an indirect branch. */                       \
      if((last_opcode >= 0xF000) && (last_opcode < 0xF800))                   \
      {                                                                       \
        thumb_bl();                                                           \
      }                                                                       \
      else                                                                    \
      {                                                                       \
        thumb_blh();                                                          \
      }                                                                       \
      break;                                                                  \
    }                                                                         \
  }                                                                           \
                                                                              \
  pc += 2                                                                     \

#define thumb_flag_modifies_all()                                             \
  flag_status |= 0xFF                                                         \

#define thumb_flag_modifies_zn()                                              \
  flag_status |= 0xCC                                                         \

#define thumb_flag_modifies_znc()                                             \
  flag_status |= 0xEE                                                         \

#define thumb_flag_modifies_zn_maybe_c()                                      \
  flag_status |= 0xCE                                                         \

#define thumb_flag_modifies_c()                                               \
  flag_status |= 0x22                                                         \

#define thumb_flag_requires_c()                                               \
  flag_status |= 0x200                                                        \

#define thumb_flag_requires_all()                                             \
  flag_status |= 0xF00                                                        \

#define thumb_flag_status()                                                   \
{                                                                             \
  u16 flag_status = 0;                                                        \
  switch((opcode >> 8) & 0xFF)                                                \
  {                                                                           \
    /* left shift by imm */                                                   \
    case 0x00 ... 0x07:                                                       \
      thumb_flag_modifies_zn();                                               \
      if(((opcode >> 6) & 0x1F) != 0)                                         \
      {                                                                       \
        thumb_flag_modifies_c();                                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    /* right shift by imm */                                                  \
    case 0x08 ... 0x17:                                                       \
      thumb_flag_modifies_znc();                                              \
      break;                                                                  \
                                                                              \
    /* add, subtract */                                                       \
    case 0x18 ... 0x1F:                                                       \
      thumb_flag_modifies_all();                                              \
      break;                                                                  \
                                                                              \
    /* mov reg, imm */                                                        \
    case 0x20 ... 0x27:                                                       \
      thumb_flag_modifies_zn();                                               \
      break;                                                                  \
                                                                              \
    /* cmp reg, imm; add, subtract */                                         \
    case 0x28 ... 0x3F:                                                       \
      thumb_flag_modifies_all();                                              \
      break;                                                                  \
                                                                              \
    case 0x40:                                                                \
      switch((opcode >> 6) & 0x03)                                            \
      {                                                                       \
        case 0x00:                                                            \
          /* AND rd, rs */                                                    \
          thumb_flag_modifies_zn();                                           \
          break;                                                              \
                                                                              \
        case 0x01:                                                            \
          /* EOR rd, rs */                                                    \
          thumb_flag_modifies_zn();                                           \
          break;                                                              \
                                                                              \
        case 0x02:                                                            \
          /* LSL rd, rs */                                                    \
          thumb_flag_modifies_zn_maybe_c();                                   \
          break;                                                              \
                                                                              \
        case 0x03:                                                            \
          /* LSR rd, rs */                                                    \
          thumb_flag_modifies_zn_maybe_c();                                   \
          break;                                                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    case 0x41:                                                                \
      switch((opcode >> 6) & 0x03)                                            \
      {                                                                       \
        case 0x00:                                                            \
          /* ASR rd, rs */                                                    \
          thumb_flag_modifies_zn_maybe_c();                                   \
          break;                                                              \
                                                                              \
        case 0x01:                                                            \
          /* ADC rd, rs */                                                    \
          thumb_flag_modifies_all();                                          \
          thumb_flag_requires_c();                                            \
          break;                                                              \
                                                                              \
        case 0x02:                                                            \
          /* SBC rd, rs */                                                    \
          thumb_flag_modifies_all();                                          \
          thumb_flag_requires_c();                                            \
          break;                                                              \
                                                                              \
        case 0x03:                                                            \
          /* ROR rd, rs */                                                    \
          thumb_flag_modifies_zn_maybe_c();                                   \
          break;                                                              \
      }                                                                       \
      break;                                                                  \
                                                                              \
    /* TST, NEG, CMP, CMN */                                                  \
    case 0x42:                                                                \
      thumb_flag_modifies_all();                                              \
      break;                                                                  \
                                                                              \
    /* ORR, MUL, BIC, MVN */                                                  \
    case 0x43:                                                                \
      thumb_flag_modifies_zn();                                               \
      break;                                                                  \
                                                                              \
    case 0x45:                                                                \
      /* CMP rd, rs */                                                        \
      thumb_flag_modifies_all();                                              \
      break;                                                                  \
                                                                              \
    /* mov might change PC (fall through if so) */                            \
    case 0x46:                                                                \
      if((opcode & 0xFF87) != 0x4687)                                         \
        break;                                                                \
                                                                              \
    /* branches (can change PC) */                                            \
    case 0x47:                                                                \
    case 0xBD:                                                                \
    case 0xD0 ... 0xE7:                                                       \
    case 0xF0 ... 0xFF:                                                       \
      thumb_flag_requires_all();                                              \
      break;                                                                  \
  }                                                                           \
  block_data[block_data_position].flag_data = flag_status;                    \
}                                                                             \

// I/EWRAM memory tagging
// Code emitted in the RAM cache has tags (16 bit values) in the mirror tag ram
// that indicate that the address contains code. The following values are used:
// 0x0000 : this is just data (never translated)
// 0x0001 : SMC_STM_MARK, left by a block store that is writing over code, for
//          its last word to see; gone with the flush that store then causes
// 0x00XX : not used otherwise (since first byte is zero)
// 0x0101 : this is code that is not the start of a translated block
// 0xXXXX : this is the start of a translated block, starting from 0xFFFF downwards
//          LSB is always set (we decrement by two) to ensure both bytes != 0
//
// The tag value is an index to a `ramtag_type` structure that sits at the end
// of the RAM CACHE (grows like a stack). For simplicity we start tags at 0xFFFF
// and grow like a stack.

#define LAST_TAG_NUM       0x0101
#define INITIAL_TOP_TAG    0xFFFF
#define CODE_TAG_BLOCK16   0x0101
#define CODE_TAG_BLOCK32   0x01010101

#define VALID_TAG(tagn) (tagn > LAST_TAG_NUM)

/* A flush clears the tags from the lowest to the highest translated pc, plus
 * the last instruction and the marks of one block store (15 words). */
#define SMC_STM_MARK  0x0001
#define SMC_TAG_SLACK (8 + 64)

/* (The direct-link/stable-thunk cross-check, and every other illegal SMC flag
 * combination, is now asserted together in gpsp_profile.h.) */

#ifdef SMC_PARTIAL_SAFE
#define SMC_NOTE_CODE_BYTES(te, blkptr, type)                                 \
  do { if (smc_partial_active)                                                \
    (te)->code_bytes_##type = (u32)(ram_translation_ptr - (blkptr));          \
  } while (0)
#elif defined(SMC_PARTIAL)
/* ram_translation_ptr has advanced past the block just emitted, so the size is
 * simply the distance from its entry point. */
#define SMC_NOTE_CODE_BYTES(te, blkptr, type)                                 \
  (te)->code_bytes = (u32)(ram_translation_ptr - (blkptr))
#else
#define SMC_NOTE_CODE_BYTES(te, blkptr, type)  do { } while (0)
#endif

#define allocate_tag_arm(location) {   \
  location[0] = ram_block_tag;         \
  /* Could be another thumb inst */    \
  if (!location[1])                    \
    location[1] = CODE_TAG_BLOCK16;    \
  ram_block_tag -= 2;                  \
}

#define allocate_tag_thumb(location) { \
  location[0] = ram_block_tag;         \
  ram_block_tag -= 2;                  \
}

typedef struct
{
  u32 offset_arm;     // Cache offset to the ARM-mode public entry
  u32 offset_thumb;   // Cache offset to the Thumb-mode public entry
#ifdef SMC_PARTIAL_SAFE
  /* The same guest address can have both ARM and Thumb translations. Keep
   * their source extents separate so translating one mode cannot hide an
   * overlapping block in the other mode from an SMC retirement. */
  u32 blk_end_arm;
  u32 blk_end_thumb;
  u32 code_bytes_arm;
  u32 code_bytes_thumb;
#elif defined(SMC_PARTIAL)
  /* Source extent [start, end) of this block, recorded by
   * ramtag_note_extent() as soon as scan_block settles it.  Partial
   * invalidation needs it to answer "does this block actually span the
   * written address?" — without it the retire path can only guess from tag
   * adjacency, and guessing either misses overlapping blocks (v1: fast but
   * corrupted audio) or retires far too many (v2: correct but slower than
   * the full flush it replaced). */
  u32 blk_start;
  u32 blk_end;
  u32 code_bytes;   /* translated size, so the retire path knows whether an
                     * entry-point trampoline fits without clobbering the
                     * block emitted after it */
#endif
} ramtag_type;

#ifdef SMC_PARTIAL_SAFE
#define SMC_INIT_TAG_METADATA(te) do {                                        \
  if (smc_partial_active) {                                                   \
    (te)->blk_end_arm = 0;                                                    \
    (te)->blk_end_thumb = 0;                                                  \
    (te)->code_bytes_arm = 0;                                                 \
    (te)->code_bytes_thumb = 0;                                               \
  }                                                                           \
} while (0)
#else
#define SMC_INIT_TAG_METADATA(te) do { } while (0)
#endif

static u32 ram_block_tag = INITIAL_TOP_TAG;

inline static ramtag_type* get_ram_tag(u16 tagval) {
  ramtag_type *tbl = (ramtag_type*)&ram_translation_cache[ram_translation_cache_size];
  s16 tgidx = (s16)(tagval);
  return &tbl[tgidx >> 1];  /* Since LSB is always 1 and thus unused */
}

/* RAM_ALIAS_BLOCKS: code run through a RAM mirror is translated at the pc it
 * runs at, apart from the code at the home address.
 *
 * EWRAM repeats every 256 KiB and IWRAM every 32 KiB, so one RAM word has many
 * pcs, and code can depend on which one it runs at: a relative branch, `mov
 * lr, pc`.  Pokemon Monomyth copies an overlay to EWRAM and runs it at
 * 0x02F0xxxx because a Thumb BL reaches IWRAM (0x0300xxxx) from there.  Taking
 * such a pc to its home address first (RAM_MIRROR_FIX below, as it was) sent
 * those BLs into EWRAM data: the first trainer battle froze (issue 27).
 *
 * The tag array has one tag per RAM halfword and it keeps serving the home
 * address.  A block that starts at another alias has its tag here, by pc.
 * What it covers is marked in the tag array like any code, so a store, STM or
 * DMA through any alias is still seen, and the flush it causes empties this
 * table with the tags.  A program that never runs a mirror never gets here. */
#if !defined(GPSP_NO_RAM_MIRROR_FIX) && !defined(SMC_PARTIAL) && \
    !defined(SMC_PARTIAL_SAFE)
#define RAM_ALIAS_BLOCKS
#endif

#ifdef RAM_ALIAS_BLOCKS
#define RAM_ALIAS_BITS 13
#define RAM_ALIAS_SIZE (1u << RAM_ALIAS_BITS)
#define RAM_ALIAS_MAX  (RAM_ALIAS_SIZE - RAM_ALIAS_SIZE / 8)
typedef struct { u32 pc; u32 gen; u16 tag[2]; } ram_alias_type;
static ram_alias_type ram_alias_tab[RAM_ALIAS_SIZE];
static u32 ram_alias_n, ram_alias_gen = 1;
u32 ram_alias_blocks, ram_alias_peak, ram_alias_full;   /* counters */

#define RAM_PC_IS_ALIAS(pc) \
  ((pc) & (((pc) >> 24) == 2 ? 0x00FC0000u : 0x00FF8000u))

static void ram_alias_reset(void)
{
  if (!ram_alias_n)
    return;
  if (ram_alias_n > ram_alias_peak)
    ram_alias_peak = ram_alias_n;
  ram_alias_n = 0;
  if (!++ram_alias_gen) {
    memset(ram_alias_tab, 0, sizeof(ram_alias_tab));
    ram_alias_gen = 1;
  }
}

/* The tag of the block that starts at a RAM pc (28 bits).  With add, an alias
 * gets an entry if it has none, NULL when the table is full. */
static u16 *ram_tag_at(u32 pc, bool add)
{
  static u16 none[2];
  u32 i;
  if (!RAM_PC_IS_ALIAS(pc))
    return (pc >> 24) == 2 ? (u16 *)(ewram + (pc & 0x3FFFF) + 0x40000)
                           : (u16 *)(iwram + (pc & 0x7FFF));
  i = (pc * 2654435761u) >> (32 - RAM_ALIAS_BITS);
  while (ram_alias_tab[i].gen == ram_alias_gen) {
    if (ram_alias_tab[i].pc == pc)
      return ram_alias_tab[i].tag;
    i = (i + 1) & (RAM_ALIAS_SIZE - 1);
  }
  if (!add) {
    none[0] = 0;
    return none;
  }
  if (ram_alias_n >= RAM_ALIAS_MAX)
    return NULL;
  ram_alias_n++;
  ram_alias_blocks++;
  ram_alias_tab[i].pc = pc;
  ram_alias_tab[i].gen = ram_alias_gen;
  ram_alias_tab[i].tag[0] = ram_alias_tab[i].tag[1] = 0;
  return ram_alias_tab[i].tag;
}
#define RAM_ALIAS_RESET() ram_alias_reset()

/* Does a RAM block's direct exit lead to another mirror than the block's own?
 * Real code stays in the mirror it runs at or calls a home address; data that
 * the scan follows behind a routine (a mixer's samples) branches anywhere.
 * One tag for all mirrors kept what such data reaches within the RAM's size;
 * with a translation a mirror there is no such bound: the exits' exits filled
 * the cache, four times over, and the lookup gave up and reset the game.  So
 * these exits go through the dispatcher and cost nothing until taken
 * (GBAdhoc d9052db does the same on MIPS). */
static inline int ram_exit_strays(u32 pc, u32 target)
{
  u32 t = target & 0x0FFFFFFFu, region = t >> 24;
  return (region == 2 || region == 3) && RAM_PC_IS_ALIAS(t) &&
         ((t ^ pc) & (region == 2 ? 0x0FFC0000u : 0x0FFF8000u));
}
#define RAM_STRAY_EXITS(type)                                                 \
  for(i = 0; ram_region && i < (s32)external_block_exit_position; i++)        \
  {                                                                           \
    if(external_block_exits[i].branch_source &&                               \
       ram_exit_strays(block_start_pc, external_block_exits[i].branch_target))\
    {                                                                         \
      u32 pc = external_block_exits[i].branch_target;                         \
      translation_target = translation_ptr;                                   \
      generate_translation_gate(type);                                        \
      generate_branch_patch_unconditional(                                    \
        external_block_exits[i].branch_source, translation_target);           \
      external_block_exits[i].branch_source = NULL;                           \
    }                                                                         \
  }
/* A scan stops where the home address's does, and never leaves the region
 * (the last mirror is followed by other memory, not by a mirror). */
#define RAM_SCAN_STOP(end)                                                    \
  (ram_region && (!((end) & 0x00FFFFFFu) ||                                   \
   (((end) >> 24) == 2 ? ((end) & 0x3FFFF) == 0x3FFF0                         \
                       : ((end) & 0x7FFF) == 0x7FF0)))
#else
#define RAM_ALIAS_RESET() do { } while (0)
#define RAM_STRAY_EXITS(type)
#define RAM_SCAN_STOP(end) ((end) == 0x3007FF0 || (end) == 0x203FFF0)
#endif

#ifdef SMC_PARTIAL_SAFE
u32 smc_partial_active;

/* Selective retirement temporarily clears a hot patch domain's tag bytes so
 * the remaining stores in the same mixer patch batch do not each trap. Keep
 * its block-start tags here and restore them on the next real lookup, avoiding
 * consumption of a new tag number on every audio tick. */
#define SMC_RETIRED_TAGS 512
typedef struct { u32 addr; u16 tag; } smc_retired_tag_type;
static smc_retired_tag_type smc_retired_tags[SMC_RETIRED_TAGS];
static u32 smc_retired_tag_count;

/* Set when any live RAM block's source wraps past the end of its region's
 * canonical window (a block entered through a mirror near the top, or one that
 * starts inside the last 16 bytes and so misses the scan clamp).  Such a block
 * covers [start, end-of-region) AND [region base, ...), which a single [low,
 * high) overlap test cannot express, so while one is live every selective
 * retirement falls back to the full flush.  Cleared only by the full RAM
 * flush, which is also the only thing that kills every live block. */
static u32 smc_partial_wrap_live;

static void smc_restore_retired_tag(u32 pc, u16 *tagp, u32 thumb)
{
  u32 i;
  u32 addr = ((pc >> 24) == 3) ? 0x03000000 + (pc & 0x7FFF)
                               : 0x02000000 + (pc & 0x3FFFF);
  if (*tagp)
    return;
  for (i = 0; i < smc_retired_tag_count; i++)
    if (smc_retired_tags[i].addr == addr) {
      *tagp = smc_retired_tags[i].tag;
      if (!thumb && !tagp[1])
        tagp[1] = CODE_TAG_BLOCK16;
      return;
    }
}

static int smc_remember_retired_tag(u32 addr, u16 tag)
{
  u32 i;
  for (i = 0; i < smc_retired_tag_count; i++)
    if (smc_retired_tags[i].addr == addr) {
      smc_retired_tags[i].tag = tag;
      return 1;
    }
  if (smc_retired_tag_count == SMC_RETIRED_TAGS)
    return 0;
  smc_retired_tags[smc_retired_tag_count].addr = addr;
  smc_retired_tags[smc_retired_tag_count].tag = tag;
  smc_retired_tag_count++;
  return 1;
}

#ifdef SMC_PARTIAL_STABLE_THUNK
/* A stable thunk is the address returned to every RAM caller.  Its first two
 * words are either a direct jump to the current body or, while retired, the
 * first half of a four-instruction dispatcher path. */
static void smc_stable_thunk_link(u8 *entry, u8 *body)
{
  generate_branch_patch_unconditional(entry, body);
  address32(entry, 4) = 0;
#ifdef JIT_CODE_DISCIPLINE
  /* Only ever called while a lookup translates (SMC_RAM_COMMIT_TRANSLATION):
   * that lookup's publish runs before control can reach the thunk. */
#ifndef JIT_CODE_AUDIT_NEGCTL   /* the audit's negative control drops this */
  JIT_CODE_WROTE(entry, entry + 8);
#endif
#else
  platform_cache_sync(entry, entry + 8);
#endif
}

static void smc_stable_thunk_dispatch(u8 *entry, u32 pc, u32 thumb)
{
  u8 *translation_ptr = entry;
  generate_load_imm(reg_a0, pc);
  if (thumb) {
    mips_emit_j(mips_absolute_offset(mips_indirect_branch_thumb));
  } else {
    mips_emit_j(mips_absolute_offset(mips_indirect_branch_arm));
  }
  mips_emit_nop();
#ifdef JIT_CODE_DISCIPLINE
  /* Called from a translating lookup (the abort path) or from SMC
   * retirement; both publish before control can reach the thunk. */
  JIT_CODE_WROTE(entry, translation_ptr);
#else
  platform_cache_sync(entry, translation_ptr);
#endif
}

#define SMC_RAM_NEEDS_TRANSLATION(te, type)                                   \
  (smc_partial_active ? !(te)->code_bytes_##type : !(te)->offset_##type)
#define SMC_RAM_PREPARE_TRANSLATION(te, type, body) do {                       \
  if (smc_partial_active) {                                                   \
    if (!(te)->offset_##type)                                                 \
      (te)->offset_##type = (u32)((body) - 16 - ram_translation_cache);       \
    /* Nonzero also breaks a recursive lookup cycle while this body emits. */ \
    (te)->code_bytes_##type = 1;                                              \
  } else {                                                                    \
    (te)->offset_##type = (u32)((body) - ram_translation_cache);              \
  }                                                                           \
} while (0)
#define SMC_RAM_COMMIT_TRANSLATION(te, type, body) do {                        \
  if (smc_partial_active)                                                     \
    smc_stable_thunk_link(&ram_translation_cache[(te)->offset_##type],        \
                          (body));                                             \
} while (0)
#define SMC_RAM_ABORT_TRANSLATION(te, type, pc, is_thumb) do {                 \
  if (smc_partial_active) {                                                   \
    (te)->code_bytes_##type = 0;                                              \
    smc_stable_thunk_dispatch(                                                \
      &ram_translation_cache[(te)->offset_##type], (pc), (is_thumb));         \
  }                                                                           \
} while (0)
#define SMC_RAM_PUBLIC_ENTRY(te, type)                                        \
  (&ram_translation_cache[(te)->offset_##type])
#define SMC_RAM_LIVE_OFFSET(te, type) ((te)->code_bytes_##type)
#ifdef SMC_PARTIAL_DIRECT_LINKS
#define SMC_RAM_LINK_NEEDS_DISPATCH(ram_region, target) (!(ram_region))
#else
#define SMC_RAM_LINK_NEEDS_DISPATCH(ram_region, target)                       \
  (!(ram_region) || smc_partial_target_is_gated(GBA_PC(target)))
#endif
#else
#define SMC_RAM_NEEDS_TRANSLATION(te, type) (!(te)->offset_##type)
#define SMC_RAM_PREPARE_TRANSLATION(te, type, body)                           \
  ((te)->offset_##type = (u32)((body) - ram_translation_cache))
#define SMC_RAM_COMMIT_TRANSLATION(te, type, body) do { } while (0)
#define SMC_RAM_ABORT_TRANSLATION(te, type, pc, is_thumb) do { } while (0)
#define SMC_RAM_PUBLIC_ENTRY(te, type)                                        \
  (&ram_translation_cache[(te)->offset_##type])
#define SMC_RAM_LIVE_OFFSET(te, type) ((te)->offset_##type)
#define SMC_RAM_LINK_NEEDS_DISPATCH(ram_region, target)                       \
  (!(ram_region) || smc_partial_target_is_gated(GBA_PC(target)))
#endif

#define SMC_RESTORE_RETIRED_TAG_arm(pc, tagp) \
  do { if (smc_partial_active) smc_restore_retired_tag((pc), (tagp), 0); } while (0)
#define SMC_RESTORE_RETIRED_TAG_thumb(pc, tagp) \
  do { if (smc_partial_active) smc_restore_retired_tag((pc), (tagp), 1); } while (0)
#else
#define SMC_RESTORE_RETIRED_TAG_arm(pc, tagp) do { } while (0)
#define SMC_RESTORE_RETIRED_TAG_thumb(pc, tagp) do { } while (0)
#define SMC_RAM_NEEDS_TRANSLATION(te, type) (!(te)->offset_##type)
#define SMC_RAM_PREPARE_TRANSLATION(te, type, body)                           \
  ((te)->offset_##type = (u32)((body) - ram_translation_cache))
#define SMC_RAM_COMMIT_TRANSLATION(te, type, body) do { } while (0)
#define SMC_RAM_ABORT_TRANSLATION(te, type, pc, is_thumb) do { } while (0)
#define SMC_RAM_PUBLIC_ENTRY(te, type)                                        \
  (&ram_translation_cache[(te)->offset_##type])
#endif

// This function will return a pointer to a translated block of code. If it
// doesn't exist it will translate it, if it does it will pass it back.

// type should be "arm", "thumb", or "dual." For arm or thumb the PC should
// be a real PC, for dual the least significant bit will determine if it's
// ARM or Thumb mode.

/* GBA_PC_MASK: the GBA decodes only address bits 24-27 -- GBATEK lists
 * 0x10000000-0xFFFFFFFF as "not used (upper 4bits of address bus unused)",
 * so on hardware 0x58581818 IS 0x08581818 and executes from ROM.  gpSP does
 * not mask, so such a pc misses every case of the region switch and falls
 * through to the ~0 sentinel, which nothing checks -- that is the "Bad
 * Execution Address / PC: ffffffff" crash.  It is also an out-of-bounds
 * index: memory_map_read[] is 8K entries for pc>>15 (28 bits exactly) and
 * def_seq_cycles[] is 16 entries for pc>>24.  Masking restores the hardware
 * behaviour and the array bounds in one go. */
#ifdef GBA_PC_MASK
#define GBA_PC(x) ((x) & 0x0FFFFFFFu)
#else
#define GBA_PC(x) (x)
#endif

#define block_lookup_address_pc_arm()                                         \
  u32 thumb = 0;                                                              \
  pc = GBA_PC(pc) & ~0x03

#define block_lookup_address_pc_thumb()                                       \
  u32 thumb = 1;                                                              \
  pc = GBA_PC(pc) & ~0x01                                                     \


/* What the dispatcher gets when the emulated PC is outside every region the
 * lookup handles.  Upstream returns ~0 and block_lookup_address_* passes it
 * straight through -- it only tests for NULL -- so mips_stub.S does `jr $2`
 * into 0xFFFFFFFF and the PSP dies with "Bad Execution Address".  That is
 * the crash signature we caught in PPSSPP.
 *
 * BADJUMP_REPORT keeps the fault identical (0xF_______ is just as unmapped)
 * but folds the offending 28-bit GBA pc into the address, so the crash
 * screen prints the value we actually need to diagnose it. */
/* THE VALUE block_lookup_translate_* RETURNS FOR A PC IT CANNOT TRANSLATE.
 *
 * Its switch handles regions 0x0 (BIOS), 0x2 (EWRAM), 0x3 (IWRAM) and
 * 0x8..0xD (ROM).  Anything else -- I/O, palette, VRAM, OAM, SRAM -- falls
 * through to this sentinel.  Upstream chose a non-NULL value deliberately, so
 * one garbage exit from a speculative scan does not abort an otherwise good
 * translation (see the comment at the return).  The hazard it created is that
 * (u8 *)(~0) is also a perfectly plausible-looking POINTER, and every caller
 * that only tests `if (ret)` accepts it. */
#define BLOCK_LOOKUP_UNMAPPABLE ((u8 *)(~0))

/* The same region set as a pure function of the target address.
 *
 * Needed because the translator has to classify a block exit BEFORE it commits
 * translation_ptr: at that point it can still emit a dispatch island into the
 * block's own budget, whereas by the time the eager patch loop runs the
 * pointer is published and there is nowhere left to put one. */
static inline int gba_pc_translatable(u32 pc)
{
  u32 region = GBA_PC(pc) >> 24;
  return region == 0x0 || region == 0x2 || region == 0x3 ||
         (region >= 0x8 && region <= 0xD);
}

/* Block exits routed through the dispatcher instead of being patched to
 * BLOCK_LOOKUP_UNMAPPABLE.  Every one of these is a `j 0x3FFFFFF` -- a jump to
 * 0x0FFFFFFC -- that a pre-fix build wrote into a live block, so the counter is
 * the measurement of the freeze exposure rather than a claim about it.  Cheap
 * enough to keep in the release build: it only moves during translation. */
u32 badjump_contained = 0;

#ifdef BADJUMP_REPORT
/* pc >> 4, not pc & 0x0FFFFFFF: the first attempt masked off the TOP nibble,
 * which is the very part that decides the region -- it printed f8581818 for
 * a pc whose region 0x8 the switch above actually handles, proving the real
 * pc had a high nibble set and that the mask had eaten it.  Shifting keeps
 * the top 28 bits and drops only the instruction-alignment nibble. */
/* The bad TARGET is already known -- 0x58581818, identically on two runs.
 * What is not known is who branched there, so report the previous block
 * entry instead.  Same fault, same timing, different field. */
extern u32 badjump_prev_pc;
void badjump_report(u32 pc);
/* One run, whole picture: dump everything interesting to ms0:/badjump.txt
 * (PPSSPP maps that to a host folder) and THEN return the sentinel, so the
 * fault is unchanged.  Diagnostic only -- BADJUMP_REPORT never ships. */
#define BADJUMP_SENTINEL(pc) (badjump_report((pc)), BLOCK_LOOKUP_UNMAPPABLE)
#else
#define BADJUMP_SENTINEL(pc) (BLOCK_LOOKUP_UNMAPPABLE)
#endif

/* XLAT_DEPTH_PROBE (soak/diagnostic only): how deep does eager exit
 * resolution nest, and how low does the main-thread stack get while it does?
 * Each level is ~380-430 B on the 256 KB PSP main stack (measured from the
 * psp-gcc prologues), and every savestate reload empties the ROM cache, so
 * the first frames after a load are the worst case.  The frontend reads and
 * resets these in its core_health line. */
#ifdef DMA_SMC_FLUSH
u32 dma_smc_flushes;   /* incremented by update_gba (main.c) */
#endif

#ifdef XLAT_DEPTH_PROBE
u32 xlat_depth_max;
u32 xlat_sp_min;
static u32 xlat_depth;
void xlat_depth_probe_reset(void)
{
  xlat_depth_max = 0;
  xlat_sp_min = 0;
}
#define XLAT_PROBE_ENTER() do {                                               \
  u32 xlat_sp_ = (u32)(uintptr_t)__builtin_frame_address(0);                  \
  if (++xlat_depth > xlat_depth_max) xlat_depth_max = xlat_depth;             \
  if (!xlat_sp_min || xlat_sp_ < xlat_sp_min) xlat_sp_min = xlat_sp_;         \
} while (0)
#define XLAT_PROBE_LEAVE() do { xlat_depth--; } while (0)
#else
#define XLAT_PROBE_ENTER() do { } while (0)
#define XLAT_PROBE_LEAVE() do { } while (0)
#endif

/* Code in palette RAM (0x05) and OAM (0x07) runs through the same uncached
 * interpreter bridge as VRAM: intros added to some copies park a few words there
 * while the game is copied over EWRAM (Pokemon Pinball: Ruby & Sapphire
 * with an added intro jumps to 0x05000000).  cpu.cc: GBA_PC_UNCACHED. */
#ifdef HAVE_VRAM_INTERPRETER
#define vram_lookup_region case 0x05: case 0x06: case 0x07:
#else
#define vram_lookup_region
#endif

/* XLAT_ITERATIVE (libretro/gpsp 70707ce): resolve a block's external exits
 * from a worklist, not by recursing.
 *
 * Translating a block used to resolve each external branch target by calling
 * block_lookup_translate on it, which translates that block and resolves ITS
 * exits, and so on: one translate_block frame (the exits array alone is 256 to
 * 384 bytes) plus one lookup frame per not-yet-translated block in a branch
 * chain.  A long chain of first-visit blocks (straight-line code joined by
 * unconditional branches, a big switch, a hot path met for the first time
 * after a cache flush or a state load) nests as deep as the chain is long and
 * overflows the 1 MiB main stack (plat_vita.c) at a few thousand blocks.
 *
 * Now translate_block_* queues the exits it would have resolved and the
 * OUTERMOST lookup drains the queue once translate_block returns; lookups made
 * while draining only translate their block and queue its exits, so the host
 * stack depth is constant.  The exits are queued in reverse and popped from
 * the end, which visits them in exactly the order the recursion did (a block's
 * first exit, then everything that exit brought in, then its second exit...):
 * the cache layout, the tag numbers and the moment a full cache is noticed are
 * the same as before.  The failure contract is unchanged: when the queue
 * cannot be completed (cache flushed, unmappable target) the outermost lookup
 * answers NULL, the queue is dropped (its sources lie in a flushed cache) and
 * block_lookup_address retries from scratch.  Nothing runs guest code between
 * a block's publication and the drain, and translate_icache_sync covers the
 * patched blocks because the lookups return only after the drain.
 * -DGPSP_NO_XLAT_ITERATIVE restores the recursion. */
#if !defined(GPSP_NO_XLAT_ITERATIVE)
#define XLAT_ITERATIVE 1
typedef struct
{
  u8 *branch_source;
  u32 branch_target;
  u32 thumb;
  s32 smcr_exit_idx;
} deferred_exit_type;

static deferred_exit_type *deferred_exits = NULL;
static u32 deferred_exit_count = 0;
static u32 deferred_exit_capacity = 0;
static u32 translate_depth = 0;
u32 xlat_deferred_max = 0;           /* deepest the queue got (diagnostic) */

u8 function_cc *block_lookup_translate_arm(u32 pc);
u8 function_cc *block_lookup_translate_thumb(u32 pc);

static bool defer_external_exit_ex(u8 *branch_source, u32 branch_target,
 u32 thumb, s32 smcr_exit_idx)
{
  if(deferred_exit_count == deferred_exit_capacity)
  {
    u32 new_capacity = deferred_exit_capacity ? deferred_exit_capacity * 2
                                              : 128;
    deferred_exit_type *new_exits = (deferred_exit_type *)realloc(
     deferred_exits, new_capacity * sizeof(deferred_exit_type));
    if(!new_exits)
      return false;
    deferred_exits = new_exits;
    deferred_exit_capacity = new_capacity;
  }

  deferred_exits[deferred_exit_count].branch_source = branch_source;
  deferred_exits[deferred_exit_count].branch_target = branch_target;
  deferred_exits[deferred_exit_count].thumb = thumb;
  deferred_exits[deferred_exit_count].smcr_exit_idx = smcr_exit_idx;
  deferred_exit_count++;
  if(deferred_exit_count > xlat_deferred_max)
    xlat_deferred_max = deferred_exit_count;
  return true;
}

static bool defer_external_exit(u8 *branch_source, u32 branch_target,
 u32 thumb)
{
  return defer_external_exit_ex(branch_source, branch_target, thumb, -1);
}

/* LAZY EXITS (vita.ini jit_lazy_exits / jit_lazy_budget, ARM back end).
 *
 * An exit to code that is not translated used to translate it on the spot, and
 * everything that block exits to, and so on: one cold lookup translated the
 * whole statically reachable graph (the worst frames: 60-80% of the blocks
 * translated were never asked for by the guest).  With the switch on, the
 * drain below still links an exit at once when its target is already
 * translated, and still translates up to jit_lazy_budget targets per
 * outermost lookup (the nearest ones, in the old order), but once the budget
 * is spent an exit to an untranslated ROM target is pointed at a 20-byte
 * island emitted at the end of the ROM cache (generate_lazy_exit_island).
 * The first time the guest takes that exit the island enters
 * block_lookup_address_lazy_*, which translates the target like any
 * indirect branch would and then re-points the exit's `b` at it, so every
 * later pass is a direct branch again.
 *
 * Only ROM -> ROM exits are lazy: ROM blocks are never retired, so a
 * patched link can only die with a whole ROM flush, which rom_flush_gen
 * detects (a link is never written into a cache that was flushed during the
 * lookup).  RAM blocks keep the eager links the SMC machinery tracks.  The
 * re-pointed word is in published code, so it is synced on its own
 * (platform_cache_sync; one more call, once per lazily taken exit).
 * Guest-visible behaviour is the indirect branch's: same lookup, same
 * cycles.  Twins: GPSP_LAZY_EXITS=0/1, GPSP_LAZY_BUDGET=n. */
#if defined(GPSP_LAZY_EXITS)
static u32 lz_spec;              /* translated at depth >= 2 since the outermost began */
u32 rom_flush_gen;               /* bumped wherever the ROM cache is reset */
#define LZ_NOTE_BLOCK() do { if (translate_depth >= 2) lz_spec++; } while (0)
#define LZ_TOP_BEGIN()  do { lz_spec = 0; } while (0)
#define LZ_FLUSHED()    (rom_flush_gen++)

/* The ROM block for pc|thumb when the hash has it (the lookup's own walk,
 * with nothing allocated). */
static inline int lz_rom_has_block(u32 pc, u32 thumb)
{
  u32 key = pc | thumb;
  u32 off = rom_branch_hash[((key * 2654435761U) >> (32 - ROM_BRANCH_HASH_BITS))
                            & (ROM_BRANCH_HASH_SIZE - 1)];
  while (off) {
    hashhdr_type *h = (hashhdr_type *)&rom_translation_cache[off];
    if (h->pc_value == key)
      return 1;
    off = h->next_entry;
  }
  return 0;
}

#if defined(SMC_RANGE) && SMC_RANGE
#ifndef SMC_RANGE_CARVE
#define SMC_RANGE_CARVE (1536u * 1024u)
#endif
#define LZ_SMC_CARVE SMC_RANGE_CARVE
#else
#define LZ_SMC_CARVE 0u
#endif

/* Called by the drain: true when the exit was pointed at an island. */
static int lz_try_island(u8 *src, u32 target, u32 thumb)
{
  u32 region = GBA_PC(target) >> 24;
  u8 *translation_ptr;
  if (!jit_lazy_exits || lz_spec < jit_lazy_budget)
    return 0;
  if (!(region == 0x0 || (region >= 0x8 && region <= 0xD)) || target == 8)
    return 0;
  if (src < rom_translation_cache + rom_cache_watermark ||
      src >= rom_translation_ptr)
    return 0;                               /* a RAM or watermark block's exit: eager */
  if (lz_rom_has_block(target, thumb))
    return 0;                               /* already there: link it */
  if (rom_translation_ptr + LAZY_ISLAND_BYTES + 64 >
      rom_translation_cache + rom_translation_cache_size -
      LZ_SMC_CARVE - TRANSLATION_CACHE_LIMIT_THRESHOLD)
    return 0;
  translation_ptr = rom_translation_ptr;
  if (thumb) { generate_lazy_exit_island(thumb, target, src); }
  else       { generate_lazy_exit_island(arm, target, src); }
  generate_branch_patch_unconditional(src, translation_ptr - LAZY_ISLAND_BYTES);
  rom_translation_ptr = translation_ptr;
  lz_islands++;
  return 1;
}
static int lz_try_ram_exit(u8 *src, u32 target, u32 thumb, s32 exit_idx);
#else
#define LZ_NOTE_BLOCK() do { } while (0)
#define LZ_TOP_BEGIN()  do { } while (0)
#define LZ_FLUSHED()    do { } while (0)
#endif

/* Runs at translate_depth == 1.  An entry is popped before its target is
 * looked up, since the lookup can grow (and move) the queue. */
static bool process_deferred_exits(void)
{
  while(deferred_exit_count)
  {
    u8 *branch_source;
    u32 branch_target;
    u32 thumb;
    s32 smcr_exit_idx;
    u8 *translation_target;

    deferred_exit_count--;
    branch_source = deferred_exits[deferred_exit_count].branch_source;
    branch_target = deferred_exits[deferred_exit_count].branch_target;
    thumb         = deferred_exits[deferred_exit_count].thumb;
    smcr_exit_idx = deferred_exits[deferred_exit_count].smcr_exit_idx;

#if defined(GPSP_LAZY_EXITS)
    if(branch_target != 0x00000008 &&
       (lz_try_island(branch_source, branch_target, thumb) ||
        lz_try_ram_exit(branch_source, branch_target, thumb, smcr_exit_idx)))
      continue;
#else
    (void)smcr_exit_idx;
#endif
    if(branch_target == 0x00000008)
      translation_target = bios_swi_entrypoint;
    else if(thumb)
      translation_target = block_lookup_translate_thumb(branch_target);
    else
      translation_target = block_lookup_translate_arm(branch_target);

    /* The sentinel must never reach the patch (see the classifier in
     * translate_block_*): aborting is the established safe path. */
    if(!translation_target || translation_target == BLOCK_LOOKUP_UNMAPPABLE)
      return false;

#if defined(SMC_RANGE) && SMC_RANGE
    if(smcr_on)
    {
      /* A kept block's link can already be published: note a change. */
      u32 before[2];
      memcpy(before, branch_source, sizeof(before));
      JIT_PATCH_BRANCH(branch_source, translation_target);
      smcr_patch_note(branch_source, before);
      continue;
    }
#endif
    JIT_PATCH_BRANCH(branch_source, translation_target);
  }
  return true;
}

#define XLAT_DEPTH_ENTER()                                                    \
  do {                                                                        \
    if(!translate_depth) { jd_xlat_t0 = JD_NOW_US();                          \
                           jd_pages0 = gamepak_page_loads; LZ_TOP_BEGIN(); }  \
    translate_depth++;                                                        \
  } while(0)
#define XLAT_DEPTH_LEAVE(result)                                              \
  do {                                                                        \
    if((result) && translate_depth == 1)                                      \
      (result) = process_deferred_exits();                                    \
    translate_depth--;                                                        \
    if(!translate_depth) {                                                    \
      jd_frame_t *jf_ = jd_frame();                                           \
      jf_->xlat_us += JD_NOW_US() - jd_xlat_t0;                               \
      jf_->pages += gamepak_page_loads - jd_pages0;                           \
      jf_->tops++;                                                            \
    }                                                                         \
    if(!(result) && !translate_depth)                                         \
      deferred_exit_count = 0;                                                \
  } while(0)
#else
#define XLAT_DEPTH_ENTER()       do { } while(0)
#define XLAT_DEPTH_LEAVE(result) do { } while(0)
#define translate_depth 1
#endif

/* ===== SMC_RANGE: self-modifying RAM code without whole-cache flushes =====
 *
 * docs/TECHNICAL.md "Version 1.4: SMC without whole-cache flushes" has the
 * argument; this is the short form.
 *
 * The full-flush build (smc_partial off, every line of the old code) throws
 * the whole RAM translation cache away on a code write (SMC trap, DMA onto
 * code) and when the cache is full, and translates again whatever runs next.
 * Its TAGS (one u16 per RAM halfword, nonzero = translated code) decide which
 * stores trap, and a trap is not free for the guest: the store exits its
 * block at the next instruction and the cycles counted since the block's
 * last update are dropped (as upstream gpSP always did).  So a build that
 * kept more code tagged would trap where the full-flush build does not, and
 * one that tagged less would miss traps -- both change timing.  To be
 * bit-identical, smc_partial keeps the full-flush build's tag array EXACTLY,
 * and keeps the CODE:
 *
 *  - every RAM translation is recorded as a descriptor: start pc and mode,
 *    end, a copy of the guest source bytes [start, end) it was made from (the
 *    translator reads nothing else for a RAM block), its emitted size, the
 *    size before its tail, and its external exits;
 *  - a "flush" is re-enacted on the tags and on a virtual cache pointer only
 *    (the full-flush build's ram_translation_ptr), not on the code;
 *  - where the full-flush build would TRANSLATE a block (the lookup finds no
 *    translation for it in the current generation, at the dispatcher or while
 *    resolving another block's exits eagerly), smcr_lookup does exactly what
 *    that translation does to the tags, the code_min/max range, the tag
 *    numbers and the virtual pointer (including the cache-full flush at the
 *    same block), and queues the block's exits in the same order -- but takes
 *    the code from a kept descriptor whose source bytes are byte-for-byte the
 *    current memory, and translates only when there is none.  Same source,
 *    same pc and mode: same translation.  Its exits are linked again by the
 *    same eager resolution, so a kept block never jumps into a translation
 *    whose source has changed;
 *  - kept code that was translated from bytes that have since changed is
 *    simply never revived (the source compare is exact: no hash, no page
 *    index, no write tracking -- it also covers the writes that never trap:
 *    STM's earlier words, DMA onto untagged code, C writers).
 *
 * The block currently executing when a code write traps leaves through the
 * old path (resume at the next instruction via the dispatcher), unchanged.
 * Space: kept code lives in a region that starts SMC_RANGE_CARVE below the
 * RAM cache (taken from the end of the ROM cache) and ends where the RAM
 * cache's tag table begins.  Before a top-level lookup at least one full RAM
 * cache of room is kept free (everything one lookup can make the full-flush
 * build translate fits in its cache); when it is not, the code of every block
 * that is not live in the full-flush build's current generation is thrown
 * away (smcr_reclaim: "RAM code reclaim", jctr[13]) and the live ones are
 * translated again from their own source copy when next entered. */
#if defined(SMC_RANGE) && SMC_RANGE

#if !defined(XLAT_ITERATIVE)
#error "SMC_RANGE re-enacts eager exit resolution through the XLAT_ITERATIVE queue"
#endif
#if !defined(ARM_ARCH) && !defined(X86_ARCH)
#error "SMC_RANGE is written for the ARM and x86 back ends"
#endif
#if defined(SMC_PARTIAL) || defined(SMC_PARTIAL_SAFE) || defined(SMC_GATES) || \
    defined(ENTRY_GATES) || defined(SMC_SCAN_SPCLAMP) || \
    defined(JIT_CODE_DISCIPLINE) || defined(SMC_RETIRE_WINDOW) || \
    defined(RUNTIME_JIT_CACHE) || defined(SMC_PARTIAL_DIRECT_GATE)
#error "SMC_RANGE does not combine with the MIPS SMC machinery"
#endif

#ifndef SMC_PARTIAL_DEFAULT
#define SMC_PARTIAL_DEFAULT 1
#endif
#ifndef SMC_RANGE_CARVE
#define SMC_RANGE_CARVE (1536u * 1024u)
#endif
/* One lookup can need a whole RAM cache of new code (see above), plus the
 * one block that is translated before the cache-full test finds it does not
 * fit.  Blocks are at most MAX_BLOCK_SIZE instructions. */
#define SMCR_RESERVE   (RAM_TRANSLATION_CACHE_SIZE + 256u * 1024u)
#define SMCR_NOCODE    0xFFFFFFFFu
#define SMCR_HASH_BITS 13
#define SMCR_HASH_SIZE (1u << SMCR_HASH_BITS)
#define SMCR_MAXVER    256        /* kept versions of one pc and mode (LRU via MTF; holds multi-variant SMC mixers/engines) */
#define SMCR_CAP_DESC  65536u     /* reclaim beyond these (bookkeeping) */
#define SMCR_CAP_SRC   (4u << 20)
#define SMCR_CAP_EXITS (256u * 1024u)

/* The run-time switch (vita.ini smc_partial, read by the frontend).  It takes
 * effect at the next init_dynarec_caches / flush_dynarec_caches, i.e. when a
 * game is loaded or reset: set it before loading.  The host twins also read
 * GPSP_SMC_PARTIAL=0/1 from the environment once. */
u32 smc_partial = SMC_PARTIAL_DEFAULT;
extern u32 gbab_smc_partial __attribute__((weak));
void gpsp_smc_partial_set(u32 on)  { smc_partial = on ? 1 : 0; }
u32  gpsp_smc_partial_active(void) { return smcr_on; }
/* Things that cannot happen (a real translation that does not fit the
 * reserve, an allocation failure, a translation that comes out different
 * from the kept one): each is handled by a full flush of everything, which is
 * safe but is NOT the full-flush build's behaviour.  Must stay 0. */
u32 smc_partial_emergencies;

typedef struct
{
  u32 key;        /* pc | thumb (a mirror's pc is another block) */
  u32 end;        /* block_end_pc */
  u32 src;        /* offset of the source copy in smcr_srcb */
  u32 src_hash;   /* fast pre-filter hash of guest bytes [pc, end) */
  u32 code;       /* offset of the entry from smcr_base, or SMCR_NOCODE */
  u32 s_body;     /* bytes up to the end of the last instruction */
  u32 s_total;    /* bytes emitted */
  u32 exits;      /* first exit in smcr_x */
  u32 next;       /* hash chain: index + 1, 0 ends it */
  u32 gen;        /* virtual generation of its last (re)translation */
  u16 n_exits;
  u16 tag;        /* its tag in generation gen */
  u32 gate;       /* the scan stopped at a translation gate (game_config):
                   * the full-flush build also tags the word AT the gate
                   * (smc_tag_gate_*_yes) */
  u32 nins;       /* instructions; their update_cycles flags as the scan
                   * left them follow the source copy (smcr_vb) */
  u32 s_in;       /* the last instruction's update_cycles BEFORE the scan */
} smcr_desc;

typedef struct
{
  u32 off;
  u32 target;
#if defined(GPSP_LAZY_EXITS)
  u32 island;     /* 1 + offset from ram_island_base, or 0 if not allocated */
#endif
} smcr_exit;

static smcr_desc *smcr_d;  static u32 smcr_nd, smcr_capd;
static u8 *smcr_srcb;      static u32 smcr_nsrc, smcr_capsrc;
static smcr_exit *smcr_x;  static u32 smcr_nx, smcr_capx;
static u32 smcr_hash[SMCR_HASH_SIZE];
/* Which descriptor a live tag's ARM / Thumb translation is (index + 1).  The
 * tag entries themselves (ramtag_type, at the end of the RAM cache) hold what
 * the full-flush build holds there -- the cache offset the block was
 * translated at, which is 0 for the first block after a flush, so that block
 * counts as untranslated and is translated again at its next lookup; that is
 * reproduced, so the entries cannot carry anything else. */
static u32 smcr_tagd[0x8000][2];
#define SMCR_TAGD(tag, thumb) (smcr_tagd[(u16)(tag) >> 1][(thumb)])
static u8 *smcr_base;      /* start of the kept-code region */
static u32 smcr_vptr;      /* the full-flush build's ram_translation_ptr */
static u32 smcr_vgen = 1;  /* +1 per tag-only flush */
static u32 smcr_env_read;
static u32 smcr_verify_on; /* GPSP_SMC_VERIFY=1 (twins) */
static u32 smcr_verifying; /* non-zero during in-place smcr_verify_revival */
static u32 smcr_lookups;
#include <stdio.h>
static FILE *smcr_trace_f; /* GPSP_SMC_TRACE=file (twins): one line per flush
                            * of the full-flush build, in both modes */
/* FNV-1a of the machine's memory (EWRAM, IWRAM data, VRAM, OAM, palette,
 * I/O) and r0-r15 as kept in reg[]: the identity check for runs without a
 * picture (GBADHOC_SOFT_NORASTER under qemu). */
static u32 smcr_state_hash(void)
{
  u32 h = 2166136261u, k, i;
  const u8 *areas[6] = { ewram, iwram + 0x8000, vram, (const u8 *)oam_ram,
                         (const u8 *)palette_ram, (const u8 *)io_registers };
  const u32 sizes[6] = { 0x40000, 0x8000, 1024 * 96, 1024, 1024, 1024 };
  for (k = 0; k < 6; k++)
    for (i = 0; i < sizes[k]; i++)
      h = (h ^ areas[k][i]) * 16777619u;
  for (i = 0; i < 16; i++)
    h = (h ^ reg[i]) * 16777619u;
  return h;
}
static FILE *smcr_jlog_f;  /* GPSP_JCTR_LOG=file (twins): the counters at the
                            * first lookup of every frame */
static u32 smcr_jlog_frame = ~0u;
static void smcr_jlog(void)
{
  u32 i;
  if (frame_counter == smcr_jlog_frame)
    return;
  {
  u32 c[JCTR_N];
  smcr_jlog_frame = frame_counter;
  gpsp_jit_counters(c, JCTR_N);
  fprintf(smcr_jlog_f, "%u", (unsigned)frame_counter);
  for (i = 0; i < JCTR_N; i++)
    fprintf(smcr_jlog_f, " %u", (unsigned)c[i]);
  /* Every 10th frame: FNV-1a of the machine's memory (EWRAM, IWRAM data,
   * VRAM, OAM, palette, I/O) and the registers -- the identity check for
   * runs without a picture (GBADHOC_SOFT_NORASTER under qemu). */
  if (!(frame_counter % 10))
    fprintf(smcr_jlog_f, " state=%08x", (unsigned)smcr_state_hash());
  fprintf(smcr_jlog_f, "\n");
  }
}

/* What translate_block_* leaves for smcr_translate (smcr_xlat_real). */
static u32 smcr_last_end;
static u32 smcr_last_gate;
static u8 *smcr_last_body;
static u32 smcr_xn;
#define SMCR_XBUF 64        /* >= MAX_EXITS + entry gate, checked below */
#define SMCR_SWAP 4112      /* >= MAX_BLOCK_SIZE * 4, checked below */
static struct { u8 *src; u32 target; } smcr_xbuf[SMCR_XBUF];

#if defined(GPSP_LAZY_EXITS)
#define SMCR_ROM_SIZE \
  (smcr_on ? rom_translation_cache_size - SMC_RANGE_CARVE \
           : (ram_island_base ? rom_translation_cache_size - RAM_ISLAND_CARVE \
                              : rom_translation_cache_size))
#else
#define SMCR_ROM_SIZE \
  (smcr_on ? rom_translation_cache_size - SMC_RANGE_CARVE : rom_translation_cache_size)
#endif

static inline u32 smcr_hashf(u32 key)
{
  return (key * 2654435761u) >> (32 - SMCR_HASH_BITS);
}

/* Guest source bytes and tag bytes of a RAM pc (any mirror). */
static inline u8 *smcr_mem(u32 pc)
{
  return (pc >> 24) == 3 ? iwram + 0x8000 + (pc & 0x7FFF)
                         : ewram + (pc & 0x3FFFF);
}
static inline u8 *smcr_tagp(u32 pc)
{
  return (pc >> 24) == 3 ? iwram + (pc & 0x7FFF)
                         : ewram + 0x40000 + (pc & 0x3FFFF);
}

/* [pc, pc+len) of guest RAM for a block that may run past the end of its
 * region: RAM mirrors (IWRAM every 32 KiB, EWRAM every 256 KiB), the
 * translator reads the mirrored bytes, and a block that starts near the end
 * continues at the region's start.  smcr_mem(pc) + len would run off the end
 * of the array (into the next object for IWRAM -- the fortify abort in
 * smcr_translate on Driver 2 Advance -- and into the tag area for EWRAM), so
 * the source copy, compare and swap go through these in two pieces. */
static void smcr_mem_pieces(u32 pc, u32 len, u8 **a, u32 *alen, u8 **b)
{
  u32 size = (pc >> 24) == 3 ? 0x8000u : 0x40000u;
  u32 first = size - (pc & (size - 1));
  *a = smcr_mem(pc);
  *alen = len < first ? len : first;
  *b = smcr_mem(pc & ~(size - 1));      /* where the rest continues */
}
static void smcr_mem_read(u8 *dst, u32 pc, u32 len)
{
  u8 *a, *b; u32 n;
  smcr_mem_pieces(pc, len, &a, &n, &b);
  memcpy(dst, a, n);
  if (len > n) memcpy(dst + n, b, len - n);
}
static void smcr_mem_write(u32 pc, const u8 *src, u32 len)
{
  u8 *a, *b; u32 n;
  smcr_mem_pieces(pc, len, &a, &n, &b);
  memcpy(a, src, n);
  if (len > n) memcpy(b, src + n, len - n);
}
static int smcr_mem_cmp(u32 pc, const u8 *ref, u32 len)
{
  u8 *a, *b; u32 n; int r;
  smcr_mem_pieces(pc, len, &a, &n, &b);
  r = memcmp(a, ref, n);
  if (!r && len > n) r = memcmp(b, ref + n, len - n);
  return r;
}

static u32 smcr_xtrace_lo = ~0u, smcr_xtrace_hi;  /* GPSP_SMC_XTRACE=lo:hi */
static void smcr_xtrace(u32 pc, u32 off, u32 where)
{
  if (smcr_trace_f && frame_counter >= smcr_xtrace_lo &&
      frame_counter <= smcr_xtrace_hi)
    fprintf(smcr_trace_f, "T %u %08x off=%u %u tag=%x\n",
            (unsigned)frame_counter, (unsigned)pc, (unsigned)off,
            (unsigned)smcr_fw_xlat, (unsigned)ram_block_tag);
}
static void smcr_trace(char kind)
{
  static u32 n;
  if (!smcr_trace_f)
    return;
  /* Every 4th event also carries the machine state: the events are guest
   * points common to both modes (the per-frame log samples at the first
   * lookup of a frame, which a dispatch-cache hit can move). */
  if (frame_counter >= smcr_xtrace_lo && frame_counter <= smcr_xtrace_hi) {
    /* debug: per-area hashes and the registers */
    const u8 *areas[6] = { ewram, iwram + 0x8000, vram, (const u8 *)oam_ram,
                           (const u8 *)palette_ram, (const u8 *)io_registers };
    const u32 sizes[6] = { 0x40000, 0x8000, 1024 * 96, 1024, 1024, 1024 };
    u32 k, i;
    fprintf(smcr_trace_f, "A");
    for (k = 0; k < 6; k++) {
      u32 h = 2166136261u;
      for (i = 0; i < sizes[k]; i++)
        h = (h ^ areas[k][i]) * 16777619u;
      fprintf(smcr_trace_f, " %08x", (unsigned)h);
    }
    for (i = 0; i < 16; i++)
      fprintf(smcr_trace_f, " r%u=%08x", (unsigned)i, (unsigned)reg[i]);
    fprintf(smcr_trace_f, "\nIO");
    for (i = 0; i < 0x110; i++)
      fprintf(smcr_trace_f, " %03x:%04x", (unsigned)(i * 2), (unsigned)io_registers[i]);
    fprintf(smcr_trace_f, "\n");
  }
  if (!(n++ & 3))
    fprintf(smcr_trace_f, "%c %u %08x %u st=%08x\n", kind,
            (unsigned)frame_counter, (unsigned)reg[REG_PC],
            (unsigned)smcr_fw_xlat, (unsigned)smcr_state_hash());
  else
    fprintf(smcr_trace_f, "%c %u %08x %u\n", kind, (unsigned)frame_counter,
            (unsigned)reg[REG_PC], (unsigned)smcr_fw_xlat);
}

/* ---- re-pointed links of published code -------------------------------- */
#define SMCR_PATCH_SLOTS 16
static u8 *smcr_plo[SMCR_PATCH_SLOTS], *smcr_phi[SMCR_PATCH_SLOTS];
static u32 smcr_np, smcr_pover;
static u8 *smcr_pmin, *smcr_pmax;

static void smcr_patch_note(u8 *src, const u32 *before)
{
  u8 *lo, *hi;
  u32 i;
  /* ROM blocks are linked once, when new: their sync is the ROM one. */
  if (src < smcr_base || src >= ram_translation_cache + ram_translation_cache_size)
    return;
  if (!memcmp(src, before, 8))
    return;
  JCTR(10);
  /* Code emitted since the last publish is published by the ordinary
   * [last, ptr) sync; only an older word needs its own. */
  if (src >= last_ram_translation_ptr && src < ram_translation_ptr)
    return;
  lo = (u8 *)((uintptr_t)src & ~(uintptr_t)63);
  hi = (u8 *)(((uintptr_t)src + 8 + 63) & ~(uintptr_t)63);
  if (!smcr_pover) {
    for (i = 0; i < smcr_np; i++)
      if (lo <= smcr_phi[i] && hi >= smcr_plo[i]) {
        if (lo < smcr_plo[i]) smcr_plo[i] = lo;
        if (hi > smcr_phi[i]) smcr_phi[i] = hi;
        goto merged;
      }
    if (smcr_np < SMCR_PATCH_SLOTS) {
      smcr_plo[smcr_np] = lo;
      smcr_phi[smcr_np] = hi;
      smcr_np++;
    } else
      smcr_pover = 1;
  }
merged:
  if (!smcr_pmin || lo < smcr_pmin) smcr_pmin = lo;
  if (!smcr_pmax || hi > smcr_pmax) smcr_pmax = hi;
}

/* Before the dispatcher runs anything: one sync per re-pointed line range
 * (sceKernelSyncVMDomain on the Vita), or one over all of them when there
 * were more than SMCR_PATCH_SLOTS. */
static void smcr_patch_sync(void)
{
  u32 i;
  if (!smcr_pmin)
    return;
  if (smcr_pover) {
    JCTR(11); JCTR_SYNC(smcr_pmin, smcr_pmax);
    platform_cache_sync(smcr_pmin, smcr_pmax);
  } else
    for (i = 0; i < smcr_np; i++) {
      JCTR(11); JCTR_SYNC(smcr_plo[i], smcr_phi[i]);
      platform_cache_sync(smcr_plo[i], smcr_phi[i]);
    }
  smcr_np = smcr_pover = 0;
  smcr_pmin = smcr_pmax = NULL;
}

/* ---- bookkeeping -------------------------------------------------------- */
static int smcr_grow(void **p, u32 *cap, u32 need, u32 elem, u32 first)
{
  void *n;
  u32 c = *cap ? *cap : first;
  if (need <= *cap)
    return 1;
  while (c < need)
    c *= 2;
  n = realloc(*p, (size_t)c * elem);
  if (!n)
    return 0;
  *p = n;
  *cap = c;
  return 1;
}

static void smcr_hash_rebuild(void)
{
  u32 i;
  memset(smcr_hash, 0, sizeof(smcr_hash));
  for (i = 0; i < smcr_nd; i++) {
    u32 h = smcr_hashf(smcr_d[i].key);
    smcr_d[i].next = smcr_hash[h];
    smcr_hash[h] = i + 1;
  }
}

static void smcr_drop_all(void)
{
  smcr_nd = smcr_nsrc = smcr_nx = 0;
  memset(smcr_hash, 0, sizeof(smcr_hash));
  smcr_np = smcr_pover = 0;
  smcr_pmin = smcr_pmax = NULL;
}

static u8 *ram_tagtable_bottom(void)
{
  return ram_translation_cache + ram_translation_cache_size -
         (0x10000 - ram_block_tag) / 2 * sizeof(ramtag_type);
}

/* The tag part of flush_translation_cache_ram, line for line (the full-flush
 * build's flush as far as anything but the code is concerned). */
static void smcr_flush_tags(void)
{
  u32 flush_t0;
  flush_ram_count++;
  flush_ram_total++;
  flush_t0 = smc_prof_clock ? smc_prof_clock() : 0;
  if (iwram_code_max) {
    if(iwram_code_max > iwram_code_min) {
      iwram_code_min &= ~15U;
      iwram_code_max = MIN(iwram_code_max + SMC_TAG_SLACK, 0x8000);
      memset(&iwram[iwram_code_min], 0, iwram_code_max - iwram_code_min);
      smc_flush_bytes += iwram_code_max - iwram_code_min;
    } else {
      memset(iwram, 0, 0x8000);
      smc_flush_bytes += 0x8000;
      smc_flush_wide++;
    }
  }
  if (ewram_code_max) {
    if(ewram_code_max > ewram_code_min) {
      ewram_code_min &= ~15U;
      ewram_code_max = MIN(ewram_code_max + SMC_TAG_SLACK, 0x40000);
      memset(&ewram[0x40000 + ewram_code_min], 0, ewram_code_max - ewram_code_min);
      smc_flush_bytes += ewram_code_max - ewram_code_min;
    } else {
      memset(&ewram[0x40000], 0, 0x40000);
      smc_flush_bytes += 0x40000;
      smc_flush_wide++;
    }
  }
  if (smc_prof_clock)
    smc_flush_us += smc_prof_clock() - flush_t0;
  iwram_code_min = ~0U;
  iwram_code_max =  0U;
  ewram_code_min = ~0U;
  ewram_code_max =  0U;
  ram_block_tag = INITIAL_TOP_TAG;
  RAM_ALIAS_RESET();
  smcr_vptr = 0;
  smcr_vgen++;
}

static void smcr_verify_state(const char *where);
static void smcr_dc_clear(void);
/* smcr_vb: see after block_data. */
static void smcr_vb_load(void);
static void smcr_vb_store(void);
static u32  smcr_vb_get(u32 k);
static void smcr_vb_set(u32 k, u32 v);
static u32  smcr_bd_get(u32 k);
static void smcr_bd_set(u32 k, u32 v);

/* The full-flush build's flush, re-enacted: tags only, the code stays. */
static void smcr_virtual_flush(void)
{
  if (smcr_verify_on)
    smcr_verify_state("virtual flush");
  JCTR(7);
  smcr_dc_clear();
  smcr_flush_tags();
}

/* flush_translation_cache_ram() while smc_partial is on: the callers outside
 * the SMC paths (state load, cheats, reset, emitter rebuild) change what a
 * translation would be, so everything goes. */
static void smcr_full_flush(void)
{
  JCTR(4);
  smcr_dc_clear();
  smcr_flush_tags();
  smcr_drop_all();
  ARM_MEM_PC_RESET_RAM();
#if defined(GPSP_LAZY_EXITS)
  ram_island_ptr = ram_island_sync_ptr = ram_island_base;
  ram_code_gen++;
#endif
  last_ram_translation_ptr = smcr_base;
  ram_translation_ptr = smcr_base;
}

static u8 *smcr_emergency(const char *why)
{
  smc_partial_emergencies++;
  if (smcr_trace_f)
    fprintf(smcr_trace_f, "! emergency %s frame %u\n", why,
            (unsigned)frame_counter);
  if (smcr_verify_on) {
    fprintf(stderr, "smc_partial: EMERGENCY %s (frame %u)\n", why,
            (unsigned)frame_counter);
    abort();
  }
  deferred_exit_count = 0;
  smcr_full_flush();
  return NULL;
}

/* Throw away the code of everything that is not live in the full-flush
 * build's current generation; keep the live ones' descriptors, without code,
 * to be translated again (from their own source copy) when entered.  Only at
 * the top of a lookup, where no block is running and nothing is queued. */
static void smcr_reclaim(void)
{
  u32 i, j = 0, src = 0, x = 0;
  JCTR(4); JCTR(13);
  if (smcr_verify_on)
    smcr_verify_state("reclaim");
  for (i = 0; i < smcr_nd; i++) {
    smcr_desc d = smcr_d[i];
    u32 len;
    if (d.gen != smcr_vgen)
      continue;
    len = d.end - (d.key & ~1u) + d.nins;
    memmove(smcr_srcb + src, smcr_srcb + d.src, len);
    memmove(smcr_x + x, smcr_x + d.exits, d.n_exits * sizeof(smcr_exit));
#if defined(GPSP_LAZY_EXITS)
    {
      u32 k;
      for (k = 0; k < d.n_exits; k++)
        smcr_x[x + k].island = 0;
    }
#endif
    d.src = src;
    d.exits = x;
    d.code = SMCR_NOCODE;
    src += len;
    x += d.n_exits;
    smcr_d[j] = d;
    /* (A live tag can have two live translations of one mode: the
     * full-flush build's block at cache offset 0 is translated again at its
     * next lookup.  The entry names the newer; keep it pointing there.) */
    if (SMCR_TAGD(d.tag, d.key & 1) == i + 1)
      SMCR_TAGD(d.tag, d.key & 1) = j + 1;
    j++;
  }
  smcr_nd = j;
  smcr_nsrc = src;
  smcr_nx = x;
  smcr_hash_rebuild();
  smcr_dc_clear();
  smcr_np = smcr_pover = 0;
  smcr_pmin = smcr_pmax = NULL;
  ARM_MEM_PC_RESET_RAM();
#if defined(GPSP_LAZY_EXITS)
  ram_island_ptr = ram_island_sync_ptr = ram_island_base;
  ram_code_gen++;
#endif
  last_ram_translation_ptr = smcr_base;
  ram_translation_ptr = smcr_base;
}

/* Top of every top-level lookup (translate_depth == 0). */
static void smcr_depth0(void)
{
  if (ram_tagtable_bottom() - ram_translation_ptr < (ptrdiff_t)SMCR_RESERVE ||
      smcr_nd > SMCR_CAP_DESC || smcr_nsrc > SMCR_CAP_SRC ||
      smcr_nx > SMCR_CAP_EXITS
#if defined(GPSP_LAZY_EXITS)
      || (ram_island_end && (ram_island_end - ram_island_ptr) < 4096)
#endif
     )
    smcr_reclaim();
  if (smcr_verify_on && !(++smcr_lookups & 255))
    smcr_verify_state("lookup");
}

static u32 smcr_hash_bytes(u32 h, const u8 *p, u32 len)
{
  while (len >= 4) {
    u32 w;
    memcpy(&w, p, 4);
    h = (h ^ w) * 2654435761u;
    p += 4;
    len -= 4;
  }
  while (len--)
    h = (h ^ *p++) * 16777619u;
  return h;
}

static u32 smcr_mem_hash(u32 pc, u32 len)
{
  u8 *a, *b;
  u32 n, h = 2166136261u ^ len;
  smcr_mem_pieces(pc, len, &a, &n, &b);
  h = smcr_hash_bytes(h, a, n);
  if (len > n)
    h = smcr_hash_bytes(h, b, len - n);
  return h;
}

/* A kept translation of exactly the current bytes at pc, mode: index+1.
 * Moves hits to the head of the hash chain so active versions are found in
 * O(1) and smcr_trim() evicts true LRU versions rather than oldest-compiled. */
static u32 smcr_find(u32 pc, u32 thumb, u32 *versions)
{
  u32 key = pc | thumb, i;
  u32 h = smcr_hashf(key);
  u32 *link = &smcr_hash[h];
  u32 cached_len = 0, cached_hash = 0;
  *versions = 0;
  while ((i = *link) != 0) {
    smcr_desc *d = &smcr_d[i - 1];
    u32 len;
    if (d->key != key) {
      link = &d->next;
      continue;
    }
    (*versions)++;
    if (d->s_in != smcr_vb_get(d->nins - 1)) {
      link = &d->next;
      continue;
    }
    len = d->end - pc;
    if (len != cached_len) {
      cached_len = len;
      cached_hash = smcr_mem_hash(pc, len);
    }
    if (d->src_hash == cached_hash &&
        !smcr_mem_cmp(pc, smcr_srcb + d->src, len)) {
      if (link != &smcr_hash[h]) {
        *link = d->next;
        d->next = smcr_hash[h];
        smcr_hash[h] = i;
      }
      return i;
    }
    link = &d->next;
  }
  return 0;
}

/* Keep at most SMCR_MAXVER versions of one pc and mode in the chain (the
 * newest are at its head); the others stay in the arrays until the next
 * reclaim but can no longer be found.  A live one is never dropped. */
static void smcr_trim(u32 key)
{
  u32 *link = &smcr_hash[smcr_hashf(key)], n = 0;
  while (*link) {
    smcr_desc *d = &smcr_d[*link - 1];
    if (d->key == key && ++n > SMCR_MAXVER && d->gen != smcr_vgen) {
      *link = d->next;
      continue;
    }
    link = &d->next;
  }
}

/* Translate pc (mode thumb) into the kept-code region.  redo: an existing
 * descriptor that has no code (after a reclaim); its own source copy is put
 * in guest memory for the translator if memory has changed since (a live
 * block of the full-flush build is the translation of what was there when
 * that build translated it).  Returns index+1, 0 when it did not fit. */
static u32 smcr_translate(u32 pc, u32 thumb, u32 redo)
{
  static u8 swapbuf[SMCR_SWAP];
  u8 *start = ram_translation_ptr;
  u32 mem_pc_mark = ARM_MEM_PC_MARK_RAM();
  u32 swaplen = 0, len, i, cph_t;
  bool ok;

  if (redo) {
    const smcr_desc *r = &smcr_d[redo - 1];
    len = r->end - pc;
    if (len > SMCR_SWAP) {              /* cannot happen (checked at build) */
      return 0;
    }
    if (smcr_mem_cmp(pc, smcr_srcb + r->src, len)) {
      smcr_mem_read(swapbuf, pc, len);
      smcr_mem_write(pc, smcr_srcb + r->src, len);
      swaplen = len;
    }
  }
  /* scan_block resets update_cycles for every instruction but the last, so
   * the last one's flag is what the PREVIOUS translation left there
   * (upstream behaviour; it decides a cycle update before the last
   * instruction).  The full-flush build's value is smcr_vb; a re-translation
   * reproduces the value the kept one was made with. */
  if (redo)
    smcr_bd_set(smcr_d[redo - 1].nins - 1, smcr_d[redo - 1].s_in);
  else
    smcr_vb_load();
  smcr_xlat_real = 1;
  smcr_xn = 0;
  cph_t = core_phase_enter(CORE_PHASE_FINE);
  ok = thumb ? translate_block_thumb(pc, true) : translate_block_arm(pc, true);
  core_phase_leave(CORE_PHASE_FINE, &cph_jit, cph_t);
  smcr_xlat_real = 0;
  if (swaplen)
    smcr_mem_write(pc, swapbuf, swaplen);
  if (!ok) {
    ram_translation_ptr = start;
    ARM_MEM_PC_REWIND_RAM(mem_pc_mark);
    return 0;
  }

  if (redo) {
    smcr_desc *r = &smcr_d[redo - 1];
    if (smcr_last_end != r->end || smcr_last_gate != r->gate ||
        (u32)(smcr_last_body - start) != r->s_body ||
        (u32)(ram_translation_ptr - start) != r->s_total ||
        smcr_xn != r->n_exits) {
      ram_translation_ptr = start;
      ARM_MEM_PC_REWIND_RAM(mem_pc_mark);
      return 0;
    }
    r->code = (u32)(start - smcr_base);
    for (i = 0; i < smcr_xn; i++) {
      smcr_x[r->exits + i].off = (u32)(smcr_xbuf[i].src - start);
#if defined(GPSP_LAZY_EXITS)
      smcr_x[r->exits + i].island = 0;
#endif
    }
    return redo;
  }

  len = smcr_last_end - pc;
  {
    u32 nins = len / (thumb ? 2 : 4);
    if (!smcr_grow((void **)&smcr_d, &smcr_capd, smcr_nd + 1,
                   sizeof(smcr_desc), 1024) ||
        !smcr_grow((void **)&smcr_srcb, &smcr_capsrc, smcr_nsrc + len + nins,
                   1, 64 * 1024)) {
      ram_translation_ptr = start;
      ARM_MEM_PC_REWIND_RAM(mem_pc_mark);
      return 0;
    }
  }
  if (
      !smcr_grow((void **)&smcr_x, &smcr_capx, smcr_nx + smcr_xn,
                 sizeof(smcr_exit), 4096)) {
    ram_translation_ptr = start;
    ARM_MEM_PC_REWIND_RAM(mem_pc_mark);
    return 0;
  }
  {
    smcr_desc *d = &smcr_d[smcr_nd];
    u32 h = smcr_hashf(pc | thumb);
    d->key = pc | thumb;
    d->end = smcr_last_end;
    d->src = smcr_nsrc;
    d->code = (u32)(start - smcr_base);
    d->s_body = (u32)(smcr_last_body - start);
    d->s_total = (u32)(ram_translation_ptr - start);
    d->exits = smcr_nx;
    d->n_exits = (u16)smcr_xn;
    d->gen = 0;
    d->tag = 0;
    d->gate = smcr_last_gate;
    d->nins = len / (thumb ? 2 : 4);
    d->s_in = smcr_vb_get(d->nins - 1);
    d->src_hash = smcr_mem_hash(pc, len);
    smcr_mem_read(smcr_srcb + smcr_nsrc, pc, len);
    smcr_nsrc += len;
    for (i = 0; i < d->nins; i++)
      smcr_srcb[smcr_nsrc + i] = (u8)smcr_bd_get(i);
    smcr_nsrc += d->nins;
    for (i = 0; i < smcr_xn; i++) {
      smcr_x[smcr_nx + i].off = (u32)(smcr_xbuf[i].src - start);
      smcr_x[smcr_nx + i].target = smcr_xbuf[i].target;
#if defined(GPSP_LAZY_EXITS)
      smcr_x[smcr_nx + i].island = 0;
#endif
    }
    smcr_nx += smcr_xn;
    d->next = smcr_hash[h];
    smcr_hash[h] = ++smcr_nd;
    smcr_trim(pc | thumb);
    return smcr_nd;
  }
}

/* A flush clears the tags between the lowest and the highest code address. */
static void smcr_note_range(u32 pc, u32 last)
{
  u32 size = pc >= 0x3000000 ? 0x8000 : 0x40000;
  u32 lo = pc & (size - 1), hi = last & (size - 1);
  if (hi < lo) {                /* past the region's end, on at its start */
    lo = 0;
    hi = size - 4;
  }
  if (pc >= 0x3000000) {
    iwram_code_min = MIN(lo, iwram_code_min);
    iwram_code_max = MAX(hi, iwram_code_max);
  } else {
    ewram_code_min = MIN(lo, ewram_code_min);
    ewram_code_max = MAX(hi, ewram_code_max);
  }
}

/* The tags and the code range the full-flush build's scan_block and
 * update_pc_limits write for this block (smc_write_*_yes). */
static void smcr_tag(const smcr_desc *d, u32 thumb)
{
  u32 pc = d->key & ~1u, a, last;
  if (thumb) {
    for (a = pc; a < d->end; a += 2) {
      u16 *t = (u16 *)smcr_tagp(a);
      if (!*t) *t = CODE_TAG_BLOCK16;
    }
    last = d->end - 2;
  } else {
    for (a = pc; a < d->end; a += 4) {
      u32 *t = (u32 *)smcr_tagp(a);
      if (!*t) *t = CODE_TAG_BLOCK32;
    }
    last = d->end - 4;
  }
  if (d->gate) {
    /* smc_tag_gate_*_yes: the halfword(s) of the gate word itself */
    u16 *t = (u16 *)smcr_tagp(d->end);
    if (!*t) *t = CODE_TAG_BLOCK16;
    if (!thumb) {
      t = (u16 *)smcr_tagp(d->end + 2);
      if (!*t) *t = CODE_TAG_BLOCK16;
    }
  }
  smcr_note_range(pc, last);
}

static int smcr_push_exits(const smcr_desc *d, u32 thumb)
{
  s32 i;
  u8 *code = smcr_base + d->code;
  for (i = (s32)d->n_exits - 1; i >= 0; i--) {
    const smcr_exit *x = &smcr_x[d->exits + i];
    if (!defer_external_exit_ex(code + x->off, x->target, thumb,
                                (s32)(d->exits + (u32)i)))
      return 0;
  }
  return 1;
}

static void smcr_verify_revival(u32 idx, u32 thumb);

static u8 *smcr_lookup(u32 pc, u32 thumb, u16 *tagp)
{
  ramtag_type *te;
  u32 *slot, idx, versions;
  smcr_desc *d;

  if (!VALID_TAG(*tagp)) {
    if (thumb) {
      allocate_tag_thumb(tagp);
    } else {
      allocate_tag_arm(tagp);
    }
    smcr_note_range(pc, pc);    /* a flush before smcr_tag must see it */
    te = get_ram_tag(*tagp);
    if ((u8 *)te < ram_translation_ptr)
      return smcr_emergency("tag table met kept code");
    te->offset_arm = 0;
    te->offset_thumb = 0;
  } else
    te = get_ram_tag(*tagp);
  slot = thumb ? &te->offset_thumb : &te->offset_arm;

  if (*slot) {
    /* Live in the full-flush build: no effect there.  Here it may need its
     * code back after a reclaim, and its links with it. */
    idx = SMCR_TAGD(*tagp, thumb);
    if (smcr_d[idx - 1].code == SMCR_NOCODE) {
      if (!smcr_translate(pc, thumb, idx))
        return smcr_emergency("re-translation after reclaim");
      if (!smcr_push_exits(&smcr_d[idx - 1], thumb))
        return NULL;
    }
    return smcr_base + smcr_d[idx - 1].code;
  }

  /* The full-flush build translates this block now: it records the offset
   * first (SMC_RAM_PREPARE_TRANSLATION), then translates. */
  smcr_fw_xlat++;
  JCTR(9);
  smcr_xtrace(pc, smcr_vptr, 1);
  *slot = smcr_vptr;
  idx = smcr_find(pc, thumb, &versions);
  if (idx) {
    JCTR(8);
    if (smcr_d[idx - 1].code == SMCR_NOCODE &&
        !smcr_translate(pc, thumb, idx))
      return smcr_emergency("re-translation of a kept block");
    if (smcr_verify_on)
      smcr_verify_revival(idx, thumb);
  } else {
    if (versions)
      JCTR(12);
    idx = smcr_translate(pc, thumb, 0);
    if (!idx)
      return smcr_emergency("translation does not fit");
  }
  d = &smcr_d[idx - 1];
  /* The scan's update_cycles flags, as the full-flush build leaves them. */
  {
    u32 k;
    const u8 *fl = smcr_srcb + d->src + (d->end - pc);
    for (k = 0; k < d->nins; k++)
      smcr_vb_set(k, fl[k]);
  }
  /* Its cache-full test, at the same block: translate_block_* checks after
   * each instruction, the pointer only grows, and its limit is taken with
   * this block's tag already allocated. */
  if (smcr_vptr + d->s_body >
      ram_translation_cache_size - TRANSLATION_CACHE_LIMIT_THRESHOLD -
      (0x10000 - ram_block_tag) / 2 * sizeof(ramtag_type)) {
    flush_ram_full++;
    smcr_trace('F');
    smcr_virtual_flush();
    return NULL;
  }
  smcr_tag(d, thumb);
  smcr_vptr += d->s_total;
  SMCR_TAGD(*tagp, thumb) = idx;
  d->gen = smcr_vgen;
  d->tag = *tagp;
  if (!smcr_push_exits(d, thumb))
    return NULL;
  return smcr_base + d->code;
}

/* The RAM case of block_lookup_translate_* while smc_partial is on. */
static u8 *smcr_lookup_entry(u32 pc, u32 thumb, u16 *tagp)
{
  u8 *ret;
  bool ok;
  XLAT_DEPTH_ENTER();
  ret = smcr_lookup(pc, thumb, tagp);
  ok = ret != NULL;
  XLAT_DEPTH_LEAVE(ok);
  return ok ? ret : NULL;
}

/* init_dynarec_caches / flush_dynarec_caches: put smc_partial into effect. */
static void smcr_apply(void)
{
  u32 want;
  if (!smcr_env_read) {
    const char *e = getenv("GPSP_SMC_PARTIAL");
    smcr_env_read = 1;
    if (e && *e)
      smc_partial = atoi(e) ? 1 : 0;
    e = getenv("GPSP_SMC_VERIFY");
    smcr_verify_on = e && atoi(e);
    e = getenv("GPSP_SMC_TRACE");
    if (e && *e) {
      char name[512];
      /* Instance B (every global renamed gbab_*) writes its own file: only
       * there is gbab_smc_partial this object's own variable. */
      snprintf(name, sizeof(name), "%s%s", e,
               &gbab_smc_partial == &smc_partial ? ".b" : "");
      smcr_trace_f = fopen(name, "w");
      if (smcr_trace_f)
        setvbuf(smcr_trace_f, NULL, _IOLBF, 0);
    }
#if defined(GPSP_DCACHE) && GPSP_DCACHE
    e = getenv("GPSP_DISPATCH_CACHE");
    if (e && *e)
      gpsp_dispatch_cache_set(atoi(e) ? 1 : 0);
#endif
    e = getenv("GPSP_LAZY_EXITS");
    if (e && *e)
      jit_lazy_exits = atoi(e) ? 1 : 0;
    e = getenv("GPSP_LAZY_BUDGET");
    if (e && *e)
      jit_lazy_budget = (u32)atoi(e);
    e = getenv("GPSP_SMC_XTRACE");
    if (e && *e)
      sscanf(e, "%u:%u", &smcr_xtrace_lo, &smcr_xtrace_hi);
    e = getenv("GPSP_JCTR_LOG");
    if (e && *e && &gbab_smc_partial != &smc_partial)
      smcr_jlog_f = fopen(e, "w");
  }
  want = smc_partial && rom_translation_cache && ram_translation_cache &&
         ram_translation_cache == rom_translation_cache +
                                  rom_translation_cache_size &&
         rom_translation_cache_size >= 4 * SMC_RANGE_CARVE;
  smcr_drop_all();
  ARM_MEM_PC_RESET_RAM();
  smcr_vptr = 0;          /* init and flush both restart the RAM cache */
  smcr_on = want;
#if defined(GPSP_LAZY_EXITS)
  if (rom_translation_cache && ram_translation_cache &&
      ram_translation_cache == rom_translation_cache +
                               rom_translation_cache_size &&
      rom_translation_cache_size >= 4 * SMC_RANGE_CARVE) {
    ram_island_base = want ? ram_translation_cache - SMC_RANGE_CARVE
                           : ram_translation_cache - RAM_ISLAND_CARVE;
    ram_island_end  = ram_island_base + RAM_ISLAND_CARVE;
  } else {
    ram_island_base = ram_island_end = NULL;
  }
  ram_island_ptr = ram_island_sync_ptr = ram_island_base;
  ram_code_gen++;
  smcr_base = want ? (ram_island_end ? ram_island_end
                                     : ram_translation_cache - SMC_RANGE_CARVE)
                   : ram_translation_cache;
#else
  smcr_base = want ? ram_translation_cache - SMC_RANGE_CARVE
                   : ram_translation_cache;
#endif
  if (want) {
    ram_translation_ptr = smcr_base;
    last_ram_translation_ptr = smcr_base;
  }
}

/* ---- GPSP_SMC_VERIFY=1 (twins): run-time proof obligations --------------
 * smcr_verify_state: the tag array is exactly the union of the extents of the
 * blocks live in the current generation (every tagged halfword is covered by
 * one, every live block is tagged and owns its tag entry).
 * smcr_verify_revival: a kept translation that is about to be revived is
 * translated again, in place, from the current memory and must come out the
 * same byte for byte (exit branches aside: they are linked), with the same
 * extent, sizes and exits.  Any difference aborts the process. */
static void smcr_verify_fail(const char *where, const char *what, u32 a, u32 b)
{
  fprintf(stderr, "smc_partial VERIFY FAILED (%s): %s %08x %08x frame %u\n",
          where, what, (unsigned)a, (unsigned)b, (unsigned)frame_counter);
  abort();
}

static void smcr_verify_state(const char *where)
{
  static u8 cov[(0x8000 + 0x40000) / 2 / 8];
  u32 i, a, h;
  memset(cov, 0, sizeof(cov));
  for (i = 0; i < smcr_nd; i++) {
    const smcr_desc *d = &smcr_d[i];
    u32 pc = d->key & ~1u, thumb = d->key & 1;
    ramtag_type *te;
    if (d->gen != smcr_vgen)
      continue;
#ifdef RAM_ALIAS_BLOCKS
    if (*ram_tag_at(pc, false) != d->tag)
#else
    if (*(u16 *)smcr_tagp(pc) != d->tag)
#endif
      smcr_verify_fail(where, "start tag", pc, d->tag);
    te = get_ram_tag(d->tag);
    (void)te;
    {
      u32 t = SMCR_TAGD(d->tag, thumb);
      if (!t || t > smcr_nd || smcr_d[t - 1].key != d->key ||
          smcr_d[t - 1].gen != smcr_vgen)
        smcr_verify_fail(where, "tag descriptor", pc, i + 1);
    }
    for (a = pc; a < d->end + (d->gate ? (thumb ? 2 : 4) : 0); a += 2) {
      h = ((a >> 24) == 3 ? (a & 0x7FFF) : 0x8000 + (a & 0x3FFFF)) >> 1;
      if (!*(u16 *)smcr_tagp(a))
        smcr_verify_fail(where, "untagged live code", a, pc);
      cov[h >> 3] |= (u8)(1u << (h & 7));
    }
  }
  for (h = 0; h < (0x8000 + 0x40000) / 2; h++) {
    a = h < 0x4000 ? 0x3000000 + h * 2 : 0x2000000 + (h - 0x4000) * 2;
    if (*(u16 *)smcr_tagp(a) && *(u16 *)smcr_tagp(a) != SMC_STM_MARK &&
        !(cov[h >> 3] & (1u << (h & 7))))
      smcr_verify_fail(where, "tag without a live block", a,
                       *(u16 *)smcr_tagp(a));
  }
}

static void smcr_verify_revival(u32 idx, u32 thumb)
{
  smcr_desc d = smcr_d[idx - 1];
  u8 *code = smcr_base + d.code;
  u8 *save = (u8 *)malloc(d.s_total);
  u8 *ptr = ram_translation_ptr;
  u32 pc = d.key & ~1u, i, k, skip = 4;
  bool ok;
#if defined(ARM_ARCH) && defined(ARM_FAR_STUBS)
  if (arm_far_split)
    skip = 8;
#endif
  if (!save)
    return;
  memcpy(save, code, d.s_total);
  ram_translation_ptr = code;
  smcr_bd_set(d.nins - 1, d.s_in);
  smcr_xlat_real = 1;
  smcr_verifying = 1;
  smcr_xn = 0;
  ok = thumb ? translate_block_thumb(pc, true) : translate_block_arm(pc, true);
  smcr_verifying = 0;
  smcr_xlat_real = 0;
  if (!ok || smcr_last_end != d.end || smcr_last_gate != d.gate ||
      (u32)(smcr_last_body - code) != d.s_body ||
      (u32)(ram_translation_ptr - code) != d.s_total || smcr_xn != d.n_exits) {
    fprintf(stderr, "smc_partial VERIFY: %08x%s end %08x/%08x gate %u/%u "
            "body %u/%u total %u/%u exits %u/%u\n", (unsigned)pc,
            thumb ? " thumb" : "", (unsigned)d.end, (unsigned)smcr_last_end,
            (unsigned)d.gate, (unsigned)smcr_last_gate, (unsigned)d.s_body,
            (unsigned)(smcr_last_body - code), (unsigned)d.s_total,
            (unsigned)(ram_translation_ptr - code), (unsigned)d.n_exits,
            (unsigned)smcr_xn);
    {
      const char *dd = getenv("GPSP_SMC_VERIFY_DUMP");
      if (dd) {
        char nm[600];
        FILE *f;
        snprintf(nm, sizeof(nm), "%s.kept", dd);
        if ((f = fopen(nm, "wb"))) { fwrite(save, 1, d.s_total, f); fclose(f); }
        snprintf(nm, sizeof(nm), "%s.fresh", dd);
        if ((f = fopen(nm, "wb"))) {
          fwrite(code, 1, ram_translation_ptr - code, f); fclose(f); }
        snprintf(nm, sizeof(nm), "%s.src", dd);
        if ((f = fopen(nm, "wb"))) {
          fwrite(smcr_mem(pc), 1, d.end - pc, f); fclose(f); }
      }
    }
    smcr_verify_fail("revival", "different extent or size", pc,
                     (u32)(ram_translation_ptr - code));
  }
  for (i = 0; i < smcr_xn; i++)
    if ((u32)(smcr_xbuf[i].src - code) != smcr_x[d.exits + i].off ||
        smcr_xbuf[i].target != smcr_x[d.exits + i].target)
      smcr_verify_fail("revival", "different exits", pc, i);
  for (k = 0; k < d.s_total; k++) {
    int is_exit = 0;
    for (i = 0; i < d.n_exits; i++)
      if (k >= smcr_x[d.exits + i].off && k < smcr_x[d.exits + i].off + skip)
        is_exit = 1;
    if (!is_exit && code[k] != save[k])
      smcr_verify_fail("revival", "different code", pc, k);
  }
  memcpy(code, save, d.s_total);
  free(save);
  ram_translation_ptr = ptr;
  platform_cache_sync(code, code + d.s_total);
}

/* WP3's dispatch cache, when built, invalidates only RAM entries on RAM-only
 * flushes so cached ROM indirect targets survive SMC storms. */
static void smcr_dc_clear(void)
{
  ADC_CLEAR_RAM();
}
/* Hooks in translate_block_* (locals: translation_ptr, block_end_pc, the
 * external exits).  SMCR_REAL(): emitting for smcr_translate. */
#define SMCR_COUNT_FW_XLAT() do { if (!smcr_on) { smcr_fw_xlat++; JCTR(9);   \
    smcr_xtrace(pc, translation_ptr - ram_translation_cache, 0); } } while (0)
#define SMCR_REAL_OVERFLOW() do { if (SMCR_REAL()) return false;               \
                                 smcr_trace('F'); } while (0)
#define SMCR_NOTE_BODY() do { if (SMCR_REAL()) {                              \
    smcr_last_body = translation_ptr; smcr_last_end = block_end_pc;           \
    smcr_last_gate = (scan_exit_reason == SMC_SCAN_GATE); } } while (0)
#define SMCR_RECORD_EXITS() do { if (SMCR_REAL() && ram_region) {            \
    for(i = 0; i < (s32)external_block_exit_position; i++) {                  \
      if (!external_block_exits[i].branch_source)                             \
        continue;                                                             \
      smcr_xbuf[smcr_xn].src = external_block_exits[i].branch_source;         \
      smcr_xbuf[smcr_xn].target = external_block_exits[i].branch_target;      \
      smcr_xn++;                                                              \
    }                                                                         \
    return true; } } while (0)
#define SMCR_ROM_XLAT_ENTER() do { if (smcr_on) smcr_vb_load(); } while (0)
#define SMCR_ROM_XLAT_LEAVE() do { if (smcr_on) smcr_vb_store(); } while (0)
#define SMCR_APPLY() smcr_apply()
#define SMCR_TRACE(k) smcr_trace(k)
/* The SMC trap and a DMA onto code: the full-flush build's flush, on the tags
 * only. */
#define SMCR_CODE_WRITE_FLUSH(k) do {                                          \
  smcr_trace(k);                                                              \
  if (smcr_on) { smcr_virtual_flush(); } else { flush_translation_cache_ram(); } \
} while (0)
#define SMCR_FULL_FLUSH_HOOK() do { if (smcr_on) { smcr_full_flush(); return; } } while (0)
#define SMCR_DEPTH0() do {                                                     \
  if (!translate_depth) {                                                     \
    if (smcr_jlog_f) smcr_jlog();                                             \
    if (smcr_on) smcr_depth0();                                               \
  } } while (0)
#define SMCR_RAM_LOOKUP(pc, tagp) do {                                        \
  if (smcr_trace_f && frame_counter >= smcr_xtrace_lo &&                      \
      frame_counter <= smcr_xtrace_hi) {                                      \
    ramtag_type *xte_ = VALID_TAG(*(tagp)) ? get_ram_tag(*(tagp)) : NULL;    \
    fprintf(smcr_trace_f, "L %u %08x tag=%04x slot=%u depth=%u\n",           \
            (unsigned)frame_counter, (unsigned)((pc) | thumb),               \
            (unsigned)*(tagp), xte_ ? (unsigned)(thumb ? xte_->offset_thumb != 0 \
            : xte_->offset_arm != 0) : 9u, (unsigned)translate_depth);        \
  }                                                                           \
  if (smcr_on) return smcr_lookup_entry((pc), thumb, (tagp)); } while (0)

#else  /* !SMC_RANGE */
#define SMCR_ROM_SIZE rom_translation_cache_size
#define SMCR_APPLY()                  do { } while (0)
#define SMCR_DEPTH0()                 do { } while (0)
#define SMCR_RAM_LOOKUP(pc, tagp)     do { } while (0)
#define SMCR_COUNT_FW_XLAT()          do { } while (0)
#define SMCR_REAL_OVERFLOW()          do { } while (0)
#define SMCR_NOTE_BODY()              do { } while (0)
#define SMCR_RECORD_EXITS()           do { } while (0)
#define SMCR_TRACE(k)                 do { } while (0)
#define SMCR_ROM_XLAT_ENTER()         do { } while (0)
#define SMCR_ROM_XLAT_LEAVE()         do { } while (0)
#define SMCR_CODE_WRITE_FLUSH(k)      flush_translation_cache_ram()
#define SMCR_FULL_FLUSH_HOOK()        do { } while (0)
#endif /* SMC_RANGE */

#if defined(GPSP_LAZY_EXITS)
/* Lazy RAM exits: when a RAM block has an exit to an untranslated/unrevived
 * RAM target (not live in the current generation), point the exit at a small
 * reusable 20-byte island in [ram_island_base, ram_island_end) instead of
 * eagerly translating and re-tagging the target.  Eliminates 16x SMC trap
 * cascades in Nintendo m4a/mp2k SoundMainRAM (where a 16-STM patching loop
 * writes into its fallthrough mixing loop) and works identically in both
 * smc_partial=0 and smc_partial=1 modes. */
static int lz_try_ram_exit(u8 *src, u32 target, u32 thumb, s32 exit_idx)
{
  u32 region = GBA_PC(target) >> 24;
  u8 *ram_lo = ram_translation_cache;
  u8 *ram_hi = ram_translation_cache + ram_translation_cache_size;
  u8 *island = NULL;
  if (!jit_lazy_exits || !ram_island_base)
    return 0;
  if (region != 2 && region != 3)
    return 0;
#if defined(SMC_RANGE) && SMC_RANGE
  if (smcr_on)
    ram_lo = smcr_base;
#endif
  if (src < ram_lo || src >= ram_hi)
    return 0;
  {
    u32 c = GBA_PC(target) & (thumb ? ~1u : ~3u);
    u16 *tagp;
#ifdef RAM_ALIAS_BLOCKS
    tagp = ram_tag_at(c, false);
#else
#if !defined(GPSP_NO_RAM_MIRROR_FIX)
    c &= (region == 2) ? 0x0203FFFFu : 0x03007FFFu;
#endif
    tagp = (region == 2) ? (u16 *)(ewram + (c & 0x3FFFF) + 0x40000)
                         : (u16 *)(iwram + (c & 0x7FFF));
#endif
    if (VALID_TAG(*tagp)) {
      ramtag_type *te = get_ram_tag(*tagp);
      if (thumb ? te->offset_thumb : te->offset_arm)
        return 0; /* already live in current generation: link directly */
    }
  }
#if defined(SMC_RANGE) && SMC_RANGE
  if (smcr_on && exit_idx >= 0) {
    smcr_exit *x = &smcr_x[exit_idx];
    if (x->island) {
      island = ram_island_base + (x->island - 1);
    } else {
      u8 *translation_ptr;
      if (ram_island_ptr + LAZY_ISLAND_BYTES > ram_island_end)
        return 0;
      island = ram_island_ptr;
      translation_ptr = ram_island_ptr;
      if (thumb) { generate_lazy_exit_island(thumb, target, src); }
      else       { generate_lazy_exit_island(arm, target, src); }
      ram_island_ptr = translation_ptr;
      x->island = (u32)(island - ram_island_base) + 1;
      lz_islands++;
    }
    {
      u32 before[2];
      memcpy(before, src, sizeof(before));
      JIT_PATCH_BRANCH(src, island);
      smcr_patch_note(src, before);
    }
    return 1;
  }
#else
  (void)exit_idx;
#endif
  if (ram_island_ptr + LAZY_ISLAND_BYTES > ram_island_end)
    return 0;
  island = ram_island_ptr;
  {
    u8 *translation_ptr = ram_island_ptr;
    if (thumb) { generate_lazy_exit_island(thumb, target, src); }
    else       { generate_lazy_exit_island(arm, target, src); }
    ram_island_ptr = translation_ptr;
  }
  JIT_PATCH_BRANCH(src, island);
  lz_islands++;
  return 1;
}
#endif

#if defined(ARM_ARCH)
/* Cold sorted per-cache side tables mapping host LR (return address after a
 * memory load/store BLX) to the exact guest PC for slow/IO/BIOS/SMC paths.
 *
 * Every recorded load/store site emits >= 24 bytes in the translation cache
 * (minimum is 24B for cached byte load/store; SWP emits 52B for 2 entries),
 * so (cache_bytes / 24 + 64) strictly bounds the worst-case entry count
 * without ever forcing an extra RAM flush.  Static .bss storage keeps both
 * Instance A and Instance B isolated with zero heap lifecycle issues. */
#ifdef ROM_TRANSLATION_CACHE_SIZE_LARGE
#define ARM_ROM_MEM_PC_BYTES \
  ((ROM_TRANSLATION_CACHE_SIZE_LARGE) > (ROM_TRANSLATION_CACHE_SIZE) ? \
   (ROM_TRANSLATION_CACHE_SIZE_LARGE) : (ROM_TRANSLATION_CACHE_SIZE))
#else
#define ARM_ROM_MEM_PC_BYTES (ROM_TRANSLATION_CACHE_SIZE)
#endif

#ifdef RAM_TRANSLATION_CACHE_SIZE_LARGE
#define ARM_RAM_MEM_PC_BYTES_BASE \
  ((RAM_TRANSLATION_CACHE_SIZE_LARGE) > (RAM_TRANSLATION_CACHE_SIZE) ? \
   (RAM_TRANSLATION_CACHE_SIZE_LARGE) : (RAM_TRANSLATION_CACHE_SIZE))
#else
#define ARM_RAM_MEM_PC_BYTES_BASE (RAM_TRANSLATION_CACHE_SIZE)
#endif

#if defined(SMC_RANGE) && SMC_RANGE
#define ARM_RAM_MEM_PC_BYTES ((ARM_RAM_MEM_PC_BYTES_BASE) + (SMC_RANGE_CARVE))
#else
#define ARM_RAM_MEM_PC_BYTES (ARM_RAM_MEM_PC_BYTES_BASE)
#endif

#define ARM_ROM_MEM_PC_CAP (((u32)(ARM_ROM_MEM_PC_BYTES) / 24u) + 64u)
#define ARM_RAM_MEM_PC_CAP (((u32)(ARM_RAM_MEM_PC_BYTES) / 24u) + 64u)

typedef struct {
  u32 lr_off;
  u32 guest_pc;
} arm_mem_pc_entry;

static arm_mem_pc_entry rom_mem_pc[ARM_ROM_MEM_PC_CAP];
static arm_mem_pc_entry ram_mem_pc[ARM_RAM_MEM_PC_CAP];
static u32 rom_mem_pc_count;
static u32 ram_mem_pc_count;

static const u8 *arm_ram_cache_base(void)
{
#if defined(SMC_RANGE) && SMC_RANGE
  return smcr_on ? smcr_base : ram_translation_cache;
#else
  return ram_translation_cache;
#endif
}

static void arm_mem_pc_record(const u8 *lr_ptr, u32 guest_pc, bool ram_region)
{
  arm_mem_pc_entry *tbl;
  u32 *cntp;
  u32 cap, n, off;

#if defined(SMC_RANGE) && SMC_RANGE
  if (smcr_verifying)
    return;
#endif

  if (ram_region) {
    tbl = ram_mem_pc;
    cntp = &ram_mem_pc_count;
    cap = ARM_RAM_MEM_PC_CAP;
    off = (u32)(lr_ptr - arm_ram_cache_base());
  } else {
    tbl = rom_mem_pc;
    cntp = &rom_mem_pc_count;
    cap = ARM_ROM_MEM_PC_CAP;
    off = (u32)(lr_ptr - rom_translation_cache);
  }

  n = *cntp;
  while (n > 0 && tbl[n - 1].lr_off >= off)
    n--;
  if (n < cap) {
    tbl[n].lr_off = off;
    tbl[n].guest_pc = guest_pc;
    n++;
  }
  *cntp = n;
}

static void arm_mem_pc_reset_rom(void)
{
  rom_mem_pc_count = 0;
}

static void arm_mem_pc_truncate_rom(u32 watermark)
{
  while (rom_mem_pc_count > 0 &&
         rom_mem_pc[rom_mem_pc_count - 1].lr_off >= watermark)
    rom_mem_pc_count--;
}

static void arm_mem_pc_reset_ram(void)
{
  ram_mem_pc_count = 0;
}

#if defined(SMC_RANGE) && SMC_RANGE
static u32 arm_mem_pc_mark_ram(void)
{
  return ram_mem_pc_count;
}

static void arm_mem_pc_rewind_ram(u32 mark)
{
  if (mark < ram_mem_pc_count)
    ram_mem_pc_count = mark;
}
#endif

static bool arm_rom_mem_pc_near_full(void)
{
  return rom_mem_pc_count >= ARM_ROM_MEM_PC_CAP - 32u;
}

static u32 arm_mem_pc_bsearch(const arm_mem_pc_entry *tbl, u32 count, u32 off)
{
  u32 lo = 0, hi = count;
  while (lo < hi) {
    u32 mid = lo + ((hi - lo) >> 1);
    u32 v = tbl[mid].lr_off;
    if (v < off)
      lo = mid + 1;
    else if (v > off)
      hi = mid;
    else
      return tbl[mid].guest_pc;
  }
  return reg[REG_PC];
}

u32 function_cc arm_lookup_mem_pc(u32 host_lr)
{
  uintptr_t lr = (uintptr_t)host_lr;
  uintptr_t rom_lo = (uintptr_t)rom_translation_cache;
  uintptr_t rom_hi = rom_lo + (uintptr_t)SMCR_ROM_SIZE;

  if (lr >= rom_lo && lr < rom_hi)
    return arm_mem_pc_bsearch(rom_mem_pc, rom_mem_pc_count, (u32)(lr - rom_lo));

  {
    uintptr_t ram_lo = (uintptr_t)arm_ram_cache_base();
    uintptr_t ram_hi = (uintptr_t)ram_translation_cache +
                       (uintptr_t)ram_translation_cache_size;
    if (lr >= ram_lo && lr < ram_hi)
      return arm_mem_pc_bsearch(ram_mem_pc, ram_mem_pc_count, (u32)(lr - ram_lo));
  }

  return reg[REG_PC];
}
#endif /* ARM_ARCH */

/* RAM_MIRROR_FIX (GBAdhoc d9052db, issue #10, The Morrow's Golden Country
 * slows to ~2 s a frame a few combats in, then freezes).  IWRAM repeats every
 * 32 KiB across region 3 and EWRAM every 256 KiB across region 2, so a RAM pc
 * has many aliases.  The lookup below already gives them ONE tag (offset
 * within the region), but it translated at whichever alias asked first, and
 * that code carries its pc: `mov lr, pc`, `add rN, pc, #k`, its own exits.  A
 * canonical caller that then met the tag ran the alias's code.  In the game, a
 * mixer's eager exit links translate PCM samples behind it as code; one
 * decodes as a branch to an alias, the mixer's blocks get translated at
 * aliases, it stores a pc computed there and compares it with the canonical
 * one, and re-pastes its loop on every mismatch (a RAM flush each time).
 *
 * Here every alias has its own translation (RAM_ALIAS_BLOCKS above), so the pc
 * values a block computes are those of the pc it runs at and no caller meets
 * another alias's code.  Before, the lookup took every alias to the home
 * address (one AND), which Pokemon Monomyth cannot live with; the MIPS partial
 * retirement still does.  -DGPSP_NO_RAM_MIRROR_FIX: one tag for all aliases, the
 * first one that asks decides, as upstream. */
#if !defined(GPSP_NO_RAM_MIRROR_FIX)
#define RAM_MIRROR_CANON(region, pc)                                          \
  ((pc) &= ((region) == 2) ? 0x0203FFFFu : 0x03007FFFu)
#else
#define RAM_MIRROR_CANON(region, pc) ((void)0)
#endif

#ifdef RAM_ALIAS_BLOCKS
/* A full table is a full cache: flush, and the caller's lookup starts again. */
static void ram_alias_overflow(void)
{
  ram_alias_full++;
  flush_ram_full++;
#if defined(SMC_RANGE) && SMC_RANGE
  smcr_trace('F');
  if (smcr_on) {
    smcr_virtual_flush();
    return;
  }
#endif
  flush_translation_cache_ram();
}
#define RAM_LOOKUP_TAG(region, pc)                                            \
  u16 *tagp = ram_tag_at(pc, true);                                           \
  if (!tagp) {                                                                \
    ram_alias_overflow();                                                     \
    return NULL;                                                              \
  }
#else
#define RAM_LOOKUP_TAG(region, pc)                                            \
  RAM_MIRROR_CANON(region, pc);                                               \
  u16 *tagp = ((region) == 2) ? (u16 *)(ewram + ((pc) & 0x3FFFF) + 0x40000)   \
                              : (u16 *)(iwram + ((pc) & 0x7FFF))
#endif

#define block_lookup_translate_builder(type)                                  \
u8 function_cc *block_lookup_translate_##type(u32 pc)                         \
{                                                                             \
  u8 pcregion = (GBA_PC(pc) >> 24);                                           \
  u16 *location;                                                              \
  u32 block_tag;                                                              \
                                                                              \
  block_lookup_address_pc_##type();                                           \
  SMCR_DEPTH0();                                                              \
                                                                              \
  switch(pcregion)                                                            \
  {                                                                           \
    case 0x2:                                                                 \
    case 0x3:                                                                 \
    {                                                                         \
      RAM_LOOKUP_TAG(pcregion, pc);                                           \
      ramtag_type* trentry;                                                   \
      SMCR_RAM_LOOKUP(pc, tagp);                                              \
      SMC_RESTORE_RETIRED_TAG_##type(pc, tagp);                               \
      /* Allocate a tag if not a valid one, and initialize header */          \
      if (!VALID_TAG(*tagp)) {                                                \
        allocate_tag_##type(tagp);                                            \
        trentry = get_ram_tag(*tagp);                                         \
        trentry->offset_arm = 0;                                              \
        trentry->offset_thumb = 0;                                            \
        SMC_INIT_TAG_METADATA(trentry);                                       \
      } else {                                                                \
        trentry = get_ram_tag(*tagp);                                         \
      }                                                                       \
                                                                              \
      if (SMC_RAM_NEEDS_TRANSLATION(trentry, type)) {                         \
        bool result;                                                          \
        u32 cph_t;                                                            \
        u8 *blkptr = ram_translation_ptr + ram_block_prologue_size;           \
        SMC_RAM_PREPARE_TRANSLATION(trentry, type, blkptr);                   \
        /* Phase 5h: dynarec COMPILATION, separated from execution.  A        \
         * few tens of calls a frame in steady state, and the bracket is      \
         * nesting-safe because translate_block re-enters itself through      \
         * block_lookup_translate below -- see main.h. */                     \
        cph_t = core_phase_enter(CORE_PHASE_FINE);                            \
        XLAT_PROBE_ENTER();                                                   \
        DRPROF_ZONE_ENTER(DRZ_XLAT);                                          \
        DRPROF_XLAT_PC_PUSH(pc | thumb);                                      \
        XLAT_DEPTH_ENTER();                                                   \
        result = translate_block_##type(pc, true);                            \
        XLAT_DEPTH_LEAVE(result);                                             \
        DRPROF_XLAT_PC_POP();                                                 \
        DRPROF_ZONE_LEAVE(DRZ_XLAT);                                          \
        XLAT_PROBE_LEAVE();                                                   \
        core_phase_leave(CORE_PHASE_FINE, &cph_jit, cph_t);                   \
                                                                              \
        if (result) {                                                         \
          SMC_NOTE_CODE_BYTES(trentry, blkptr, type);                         \
          SMC_RAM_COMMIT_TRANSLATION(trentry, type, blkptr);                  \
          return SMC_RAM_PUBLIC_ENTRY(trentry, type);                         \
        }                                                                     \
        SMC_RAM_ABORT_TRANSLATION(trentry, type, pc, thumb);                  \
      } else {                                                                \
        return SMC_RAM_PUBLIC_ENTRY(trentry, type);                           \
      }                                                                       \
      return NULL;                                                            \
    }                                                                         \
                                                                              \
    vram_lookup_region                                                        \
    case 0x0:                                                                 \
    case 0x8 ... 0xD:                                                         \
    {                                                                         \
      u32 key = pc | thumb;                                                   \
      if (pcregion >= 0x8)                                                    \
        gbp_note_rom_exec();                                                  \
      u32 hash_target = ((key * 2654435761U) >> (32 - ROM_BRANCH_HASH_BITS))  \
                                              & (ROM_BRANCH_HASH_SIZE - 1);   \
                                                                              \
      hashhdr_type *bhdr;                                                     \
      u32 blk_offset = rom_branch_hash[hash_target];                          \
      u32 *blk_offset_addr = &rom_branch_hash[hash_target];                   \
      while(blk_offset)                                                       \
      {                                                                       \
        bhdr = (hashhdr_type*)&rom_translation_cache[blk_offset];             \
        if(bhdr->pc_value == key)                                             \
          return &rom_translation_cache[                                      \
                  blk_offset + sizeof(hashhdr_type) + block_prologue_size];   \
                                                                              \
        blk_offset = bhdr->next_entry;                                        \
        blk_offset_addr = &bhdr->next_entry;                                  \
      }                                                                       \
                                                                              \
      { /* Not found, go ahead and translate, and backfill the hash table */  \
        u8 *blkptr;                                                           \
        bool result;                                                          \
        u32 cph_t;                                                            \
        bhdr = (hashhdr_type*)rom_translation_ptr;                            \
        bhdr->pc_value = key;                                                 \
        bhdr->next_entry = 0;                                                 \
        JIT_CODE_META(bhdr, bhdr + 1);                                        \
        *blk_offset_addr = (u32)(rom_translation_ptr - rom_translation_cache);\
        JIT_CODE_META(blk_offset_addr, blk_offset_addr + 1);                  \
        rom_translation_ptr += sizeof(hashhdr_type);                          \
        blkptr = rom_translation_ptr + block_prologue_size;                   \
        cph_t = core_phase_enter(CORE_PHASE_FINE);                            \
        XLAT_PROBE_ENTER();                                                   \
        DRPROF_ZONE_ENTER(DRZ_XLAT);                                          \
        DRPROF_XLAT_PC_PUSH(pc | thumb);                                      \
        XLAT_DEPTH_ENTER();                                                   \
        SMCR_ROM_XLAT_ENTER();                                                \
        result = translate_block_##type(pc, false);                           \
        SMCR_ROM_XLAT_LEAVE();                                                \
        XLAT_DEPTH_LEAVE(result);                                             \
        DRPROF_XLAT_PC_POP();                                                 \
        DRPROF_ZONE_LEAVE(DRZ_XLAT);                                          \
        XLAT_PROBE_LEAVE();                                                   \
        core_phase_leave(CORE_PHASE_FINE, &cph_jit, cph_t);                   \
                                                                              \
        if (result)                                                           \
          return blkptr;   /* ROM block: never retired, no size needed */     \
      }                                                                       \
      return NULL;                                                            \
    }                                                                         \
  }                                                                           \
                                                                              \
  /* Do not return NULL since it could indeed happen that some branch         \
     points to some random place (perhaps due to being garbage). This can     \
     happen when especulatively compiling code in RAM. Perhaps the game       \
     patches these instructions later, which would trigger a flush */         \
  return BADJUMP_SENTINEL(pc);                                                \
}                                                                             \

block_lookup_translate_builder(arm);
block_lookup_translate_builder(thumb);

#ifdef SMC_PARTIAL_SAFE
static int smc_partial_target_is_gated(u32 addr)
{
  u32 i;
  for (i = 0; i < translation_gate_targets; i++)
    if (translation_gate_target_pc[i] == addr)
      return 1;
  return 0;
}
#endif

u8 function_cc *block_lookup_address_dual(u32 pc)
{
  u32 thumb = pc & 0x01;
  if(thumb) {
    pc &= ~1;
    reg[REG_CPSR] |= 0x20;
    return block_lookup_address_thumb(pc);
  } else {
    /* ARM7TDMI: a BX into ARM state with address bit 1 set fetches from the
     * word BELOW (the bus ignores A1).  Camelot's IRQ veneer ("bx pc" at a
     * halfword-aligned address in Golden Sun 2, Mario Golf, Mario Tennis)
     * lands on the "mrs r3, cpsr" at pc + 2; rounding up skipped it.
     * (GBAdhoc 4.5.0 BX_ALIGN_FIX.)  arm_stub.S's dual branches pass the
     * target unrounded to block_lookup_address_arm, which drops bits 1:0. */
    pc &= ~0x03;
    reg[REG_CPSR] &= ~0x20;
    return block_lookup_address_arm(pc);
  }
}

#ifdef BADJUMP_REPORT
u32 badjump_prev_pc;   /* pc of the lookup before the current one */
#define BADJUMP_NOTE_PC(p) do { badjump_prev_pc = (p); } while (0)
#else
#define BADJUMP_NOTE_PC(p) do { } while (0)
#endif

#ifdef STALE_CHECK
/* DIAGNOSTIC: a LIVE translated IWRAM block (its start tag unchanged, and under
 * SMC_PARTIAL_SAFE its body not retired) whose guest source words no longer
 * match what was translated.  That is stale code the SMC machinery failed to
 * catch; it is reported at the next dispatch/event after the write. */
#define STALE_RECS  256
#define STALE_WORDS 128
typedef struct { u32 start, end, thumb, tag, live; u32 w[STALE_WORDS]; } stale_rec;
static stale_rec stale_recs[STALE_RECS];
static u32 stale_rr, stale_reports, stale_checks;
static u16 *stale_tagp(u32 pc) { return (u16 *)(iwram + (pc & 0x7FFF)); }
void stale_note(u32 start, u32 end, u32 thumb)
{
  u32 i, n, slot = STALE_RECS;
  stale_rec *r;
  if ((start >> 24) != 3 || end <= start) return;
#ifdef STALE_STACKNOTE
  if ((start & 0x7FFF) >= 0x7000) {
    static u32 sn;
    FILE *f;
    if (sn++ < 200 && (f = fopen("ms0:/stacknote.txt", "a"))) {
      fprintf(f, "xlat %s %08x..%08x frame %u REG_PC %08x lr %08x sp %08x cpsr %08x first %08x\n",
              thumb ? "thumb" : "arm", (unsigned)start, (unsigned)end,
              (unsigned)frame_counter, (unsigned)reg[REG_PC], (unsigned)reg[14],
              (unsigned)reg[13], (unsigned)reg[REG_CPSR],
              (unsigned)*(u32 *)(iwram + 0x8000 + (start & 0x7FFC)));
      fclose(f);
    }
  }
#endif
  for (i = 0; i < STALE_RECS; i++)
    if (stale_recs[i].live && stale_recs[i].start == start &&
        stale_recs[i].thumb == thumb) { slot = i; break; }
  if (slot == STALE_RECS)
    for (i = 0; i < STALE_RECS; i++)
      if (!stale_recs[i].live) { slot = i; break; }
  if (slot == STALE_RECS) slot = (stale_rr++) % STALE_RECS;
  r = &stale_recs[slot];
  r->start = start; r->end = end; r->thumb = thumb;
  r->tag = *stale_tagp(start); r->live = 1;
  n = (end - start + 3) >> 2;
  if (n > STALE_WORDS) { n = STALE_WORDS; r->end = start + 4 * n; }
  for (i = 0; i < n; i++)
    r->w[i] = *(u32 *)(iwram + 0x8000 + ((start + 4 * i) & 0x7FFC));
}
void stale_scan(u32 where)
{
  u32 i, k, n;
  stale_checks++;
#ifdef STALE_DISPATCH_ONLY
  /* Cheap mode: at a dispatch, examine only the block being entered, and do
   * the full sweep only once per 64 update_gba calls. */
  if (where != 0xFFFFFFFFu) {
    u32 pc = where & 0x0FFFFFFE;
    if ((pc >> 24) != 3) return;
    for (i = 0; i < STALE_RECS; i++) {
      stale_rec *r = &stale_recs[i];
      if (!r->live || r->start != pc || r->thumb != (where & 1)) continue;
      if (*stale_tagp(r->start) != r->tag) { r->live = 0; continue; }
#ifdef SMC_PARTIAL_SAFE
      if (smc_partial_active) {
        ramtag_type *te = get_ram_tag(r->tag);
        if (!(r->thumb ? te->code_bytes_thumb : te->code_bytes_arm)) { r->live = 0; continue; }
      }
#endif
      n = (r->end - r->start + 3) >> 2;
      for (k = 0; k < n; k++) {
        u32 a = r->start + 4 * k;
        if (*(u32 *)(iwram + 0x8000 + (a & 0x7FFC)) != r->w[k]) {
          FILE *f;
          r->live = 0;
          if (++stale_reports > 200) return;
          f = fopen("ms0:/stale.txt", "a");
          if (f) {
            fprintf(f, "EXECUTING STALE (dispatch) %s block %08x..%08x word %08x was %08x now %08x frame %u\n",
                    r->thumb ? "thumb" : "arm", (unsigned)r->start, (unsigned)r->end,
                    (unsigned)a, (unsigned)r->w[k],
                    (unsigned)*(u32 *)(iwram + 0x8000 + (a & 0x7FFC)),
                    (unsigned)frame_counter);
            fclose(f);
          }
          break;
        }
      }
    }
    return;
  }
  if (stale_checks & 63) return;
#endif
  for (i = 0; i < STALE_RECS; i++) {
    stale_rec *r = &stale_recs[i];
    u16 tag;
    if (!r->live) continue;
    tag = *stale_tagp(r->start);
    if (tag != r->tag || !VALID_TAG(tag)) { r->live = 0; continue; }
    if (r->live == 2) {
      /* already reported stale: is the guest now EXECUTING it? */
      u32 pc = (where == 0xFFFFFFFFu) ? reg[REG_PC] : where;
      if (pc >= r->start && pc < r->end && stale_reports < 200) {
        FILE *f = fopen("ms0:/stale.txt", "a");
        stale_reports++;
        if (f) {
          fprintf(f, "EXECUTING STALE %s block %08x..%08x at pc %08x (%s) frame %u\n",
                  r->thumb ? "thumb" : "arm", (unsigned)r->start, (unsigned)r->end,
                  (unsigned)pc, where == 0xFFFFFFFFu ? "update_gba" : "dispatch",
                  (unsigned)frame_counter);
          fclose(f);
        }
        r->live = 0;
      }
      continue;
    }
#ifdef SMC_PARTIAL_SAFE
    if (smc_partial_active) {
      ramtag_type *te = get_ram_tag(tag);
      if (!(r->thumb ? te->code_bytes_thumb : te->code_bytes_arm)) { r->live = 0; continue; }
    }
#endif
    n = (r->end - r->start + 3) >> 2;
    for (k = 0; k < n; k++) {
      u32 a = r->start + 4 * k;
      u32 now = *(u32 *)(iwram + 0x8000 + (a & 0x7FFC));
      if (now != r->w[k]) {
        FILE *f;
        r->live = 2;
        if (++stale_reports > 60) return;
        f = fopen("ms0:/stale.txt", "a");
        if (f) {
          fprintf(f, "STALE #%u live %s block %08x..%08x  word %08x was %08x now %08x"
                     "  frame %u  where %08x  REG_PC %08x  smc %u flush %u  gates",
                  (unsigned)stale_reports, r->thumb ? "thumb" : "arm",
                  (unsigned)r->start, (unsigned)r->end, (unsigned)a,
                  (unsigned)r->w[k], (unsigned)now, (unsigned)frame_counter,
                  (unsigned)where, (unsigned)reg[REG_PC],
                  (unsigned)flush_ram_smc, (unsigned)flush_ram_total);
          for (k = 0; k < translation_gate_targets; k++)
            fprintf(f, " %08x", (unsigned)translation_gate_target_pc[k]);
          fprintf(f, "\n");
          fclose(f);
        }
        break;
      }
    }
  }
}
#define STALE_NOTE(s, e, t) stale_note((s), (e), (t))
#define STALE_SCAN(w) stale_scan(w)
#else
#define STALE_NOTE(s, e, t) do { } while (0)
#define STALE_SCAN(w) do { } while (0)
#endif

#ifdef IRQ_INTEGRITY_CHECK
/* DIAGNOSTIC.  On the GBA an interrupt is invisible to the code it interrupts:
 * the BIOS IRQ stub saves r0-r3/r12/lr, the game's handler preserves r4-r11
 * by ABI, and `subs pc, lr, #4` restores CPSR from SPSR_irq.  So at every IRQ
 * RETURN, r0-r14 of the resumed mode and the CPSR must equal what they were at
 * the matching IRQ ENTRY.  Any difference is the emulator losing guest state
 * inside the handler -- timing-independent, so it discriminates a real
 * dynarec defect from a mere change of interrupt cadence. */
typedef struct { u32 r[15]; u32 cpsr, ret, mode, ifie, frame, site, smc, flush; } irqchk_rec;
static irqchk_rec irqchk_stack[16];
static u32 irqchk_depth, irqchk_entries, irqchk_exits, irqchk_bad, irqchk_unmatched;
/* A savestate load or reset abandons any IRQ in flight. */
void irqchk_reset(void) { irqchk_depth = 0; }
void irqchk_enter(u32 site)
{
  irqchk_rec *e;
  u32 i;
  irqchk_entries++;
  if (irqchk_depth >= 16) { irqchk_unmatched++; return; }
  e = &irqchk_stack[irqchk_depth++];
  for (i = 0; i < 15; i++) e->r[i] = reg[i];
  e->cpsr  = REG_SPSR(MODE_IRQ);
  e->ret   = REG_MODE(MODE_IRQ)[6] - 4;
  e->mode  = reg[CPU_MODE];
  e->ifie  = ((u32)read_ioreg(REG_IF) << 16) | read_ioreg(REG_IE);
  e->frame = frame_counter;
  e->site  = site;
  e->smc   = flush_ram_smc;
  e->flush = flush_ram_total;
}
void irqchk_exit(u32 old_mode, u32 address)
{
  irqchk_rec *e;
  u32 i, diff = 0;
  if (old_mode != MODE_IRQ || reg[CPU_MODE] == MODE_IRQ)
    return;                                  /* not an IRQ return */
  irqchk_exits++;
  if (!irqchk_depth) { irqchk_unmatched++; return; }
  e = &irqchk_stack[--irqchk_depth];
  for (i = 0; i < 15; i++)
    if (reg[i] != e->r[i]) diff |= 1u << i;
  if (address != e->ret) diff |= 1u << 15;
  if (reg[REG_CPSR] != e->cpsr) diff |= 1u << 16;
  if (reg[CPU_MODE] != e->mode) diff |= 1u << 17;
  if (diff) {
    FILE *f;
    irqchk_bad++;
    if (irqchk_bad > 40) return;
    f = fopen("ms0:/irqchk.txt", "a");
    if (!f) return;
    fprintf(f, "=== IRQ STATE LOST #%u  diff=%05x  frame %u->%u  site %u  depth %u"
               "  entries %u exits %u\n",
            (unsigned)irqchk_bad, (unsigned)diff, (unsigned)e->frame,
            (unsigned)frame_counter, (unsigned)e->site, (unsigned)irqchk_depth,
            (unsigned)irqchk_entries, (unsigned)irqchk_exits);
    fprintf(f, "  IF:IE at entry %08x   smc flushes during %u   ram flushes during %u\n",
            (unsigned)e->ifie, (unsigned)(flush_ram_smc - e->smc),
            (unsigned)(flush_ram_total - e->flush));
    fprintf(f, "  ret  entry %08x exit %08x | cpsr entry %08x exit %08x | mode %02x %02x\n",
            (unsigned)e->ret, (unsigned)address, (unsigned)e->cpsr,
            (unsigned)reg[REG_CPSR], (unsigned)e->mode, (unsigned)reg[CPU_MODE]);
    for (i = 0; i < 15; i++)
      fprintf(f, "  r%-2u %08x %08x%s\n", (unsigned)i, (unsigned)e->r[i],
              (unsigned)reg[i], (diff >> i) & 1 ? "   <-- CHANGED" : "");
    fprintf(f, "  gates (%u):", (unsigned)translation_gate_targets);
    for (i = 0; i < translation_gate_targets; i++)
      fprintf(f, " %08x", (unsigned)translation_gate_target_pc[i]);
    fprintf(f, "\n  smc_last_write %08x  smc flushes %u  ram flushes %u\n",
            (unsigned)smc_last_write_addr, (unsigned)flush_ram_smc,
            (unsigned)flush_ram_total);
    fclose(f);
    /* The first two: guest RAM as the resumed code is about to see it. */
    if (irqchk_bad <= 2) {
      char nm[48];
      snprintf(nm, sizeof(nm), "ms0:/irqlost-%u-iwram.bin", (unsigned)irqchk_bad);
      if ((f = fopen(nm, "wb"))) { fwrite(&iwram[0x8000], 1, 0x8000, f); fclose(f); }
      snprintf(nm, sizeof(nm), "ms0:/irqlost-%u-ewram.bin", (unsigned)irqchk_bad);
      if ((f = fopen(nm, "wb"))) { fwrite(ewram, 1, 0x40000, f); fclose(f); }
      snprintf(nm, sizeof(nm), "ms0:/irqlost-%u-regs.bin", (unsigned)irqchk_bad);
      if ((f = fopen(nm, "wb"))) { fwrite(reg, 4, 64, f); fclose(f); }
    }
  }
#ifdef IRQ_INTEGRITY_SUMMARY
  /* PPSSPP runs only: a heartbeat proving the checker is live.  Left out of
   * hardware diagnostics -- a synchronous Memory Stick write every ~16k IRQs. */
  if ((irqchk_exits & 0x3FFF) == 0) {
    FILE *f = fopen("ms0:/irqchk.txt", "a");
    if (f) {
      fprintf(f, "summary: frame %u entries %u exits %u bad %u unmatched %u depth %u\n",
              (unsigned)frame_counter, (unsigned)irqchk_entries,
              (unsigned)irqchk_exits, (unsigned)irqchk_bad,
              (unsigned)irqchk_unmatched, (unsigned)irqchk_depth);
      fclose(f);
    }
  }
#endif
}
#endif

#ifdef BADJUMP_REPORT
u32 badjump_prev_pc;
static u32 badjump_executed_pc = 0xFFFFFFFF;
void badjump_report(u32 pc)
{
  static int seen = 0;
  FILE *f;
  unsigned g;
  /* Garbage targets reached only by eager translation are routine (223 in one
   * battle) and each report is a synchronous Memory Stick write on the
   * emulation thread.  The first few show the pattern; the one that matters
   * is the EXECUTED fault, which badjump_recover reports without this cap. */
  if (seen >= 32 && pc != badjump_executed_pc)
    return;
  f = fopen("ms0:/badjump.txt", "a");
  if (!f) return;
  fprintf(f, "=== badjump #%d ===\n", ++seen);
  fprintf(f, "bad target pc  : %08x\n", (unsigned)pc);
  fprintf(f, "prev lookup pc : %08x\n", (unsigned)badjump_prev_pc);
  fprintf(f, "smc_last_write : %08x\n", (unsigned)smc_last_write_addr);
  fprintf(f, "cpsr           : %08x  (T=%u)\n", (unsigned)reg[REG_CPSR],
          (unsigned)((reg[REG_CPSR] >> 5) & 1));
  fprintf(f, "gates (%u):", (unsigned)translation_gate_targets);
  for (g = 0; g < translation_gate_targets; g++)
    fprintf(f, " %08x", (unsigned)translation_gate_target_pc[g]);
  fprintf(f, "\n");
  for (g = 0; g < 16; g++)                 /* r13=SP r14=LR r15=PC */
    fprintf(f, "r%-2u=%08x%s", g, (unsigned)reg[g],
            (g % 4 == 3) ? "\n" : "  ");
  fprintf(f, "\nflush ram total %u smc %u\n",
          (unsigned)flush_ram_total, (unsigned)flush_ram_smc);
  fclose(f);
}
#endif
/* BADJUMP_SAFE: an unmappable guest pc must never reach `jr $v0`.
 *
 * block_lookup_translate returns (u8*)(~0) when the pc is outside every
 * region it handles, and NULL when translation failed 4x.  Neither is checked
 * anywhere: block_lookup_address_* only tests `if (ret)`, so ~0 sails through,
 * and mips_stub.S mips_indirect_branch_* does `jr $v0` straight into it.  That
 * is the hard PSP crash -- "Bad Execution Address, PC: ffffffff" (or 00000000
 * once the pc is masked).  Verified in the disassembly: the crash RA lands at
 * mips_indirect_branch_arm+0x44, the instruction after the JAL to
 * block_lookup_address_arm.
 *
 * Garbage branch targets are ROUTINE, not exceptional -- 223 in one battle,
 * every one from a block a gate started at a non-instruction boundary.  Almost
 * none are ever executed; the crash is the rare one that is.  The guest has
 * already gone wrong by the time we arrive, so there is nothing to preserve:
 * treat it as a guest fault and soft-reset the GBA instead of taking the
 * console down.  Emulator, frontend and memory stick all survive.
 *
 * This cannot regress anything -- the path it replaces crashes 100% of the
 * time, so there is no working behaviour to lose. */
#ifdef BADJUMP_SAFE
u32 badjump_recoveries = 0;
/* Pointing the CPU at the reset vector is NOT a reset: mode, IRQ enables,
 * timers and sound DMA all carry on, so the BIOS boots in the wrong mode with
 * the game's hardware still live.  Field report 2026-09-24 (H&S, PSP-3000,
 * 3.0.0): a black screen over a stale sound buffer, the "zombie" that before
 * DISPATCH_CYCLE_CHECK spun the console solid.  So the jump to 0 only has to
 * survive to the end of THIS frame; the frontend reads this flag after
 * retro_run() and performs a real reset_gba() between frames. */
volatile u32 badjump_reset_pending = 0;
u32 badjump_last_pc = 0;
#ifdef BADJUMP_REPORT
static void badjump_dump(const char *name, const void *p, unsigned len)
{
  FILE *f = fopen(name, "wb");
  if (f) { fwrite(p, 1, len, f); fclose(f); }
}
#endif
static u8 *badjump_recover(u32 pc)
{
  u8 *r;
  badjump_recoveries++;
  badjump_last_pc = pc;
  badjump_reset_pending = 1;
#ifdef BADJUMP_REPORT
  /* The EXECUTED fault: full context (bypasses the routine-report cap) and,
   * for the first two, the guest RAM exactly as the faulting code saw it --
   * the savestate a player can take afterwards shows only the aftermath. */
  badjump_executed_pc = pc;
  badjump_report(pc);
  if (badjump_recoveries <= 2)
  {
    char name[48];
    snprintf(name, sizeof(name), "ms0:/badjump-%u-iwram.bin",
             (unsigned)badjump_recoveries);
    badjump_dump(name, &iwram[0x8000], 0x8000);   /* data half */
    snprintf(name, sizeof(name), "ms0:/badjump-%u-ewram.bin",
             (unsigned)badjump_recoveries);
    badjump_dump(name, ewram, 0x40000);
    snprintf(name, sizeof(name), "ms0:/badjump-%u-regs.bin",
             (unsigned)badjump_recoveries);
    badjump_dump(name, reg, sizeof(u32) * 64);
  }
#endif
#ifdef BADJUMP_REPORT
  /* DIAGNOSTIC BUILDS ONLY.  This is reached from mips_indirect_branch_* --
   * i.e. from inside a translated block, with the dynarec's register state
   * live -- so fopen/fprintf/fclose here is a synchronous Memory Stick write
   * on the emulation thread.  It also wrote ms0:/badjump.txt out of the
   * shipped 7283f13 candidate, which the release audit's forbidden-string
   * list did not cover. */
  {
    FILE *f = fopen("ms0:/badjump.txt", "a");
    if (f) {
      fprintf(f, "*** RECOVERED #%u: guest pc %08x was unmappable, GBA reset\n",
              (unsigned)badjump_recoveries, (unsigned)pc);
      fclose(f);
    }
  }
#endif
  reg[REG_CPSR] &= ~0x20;            /* ARM mode */
  reg[REG_PC]    = 0x0;              /* GBA reset vector */
  r = block_lookup_translate_arm(0x0);
  /* BADJUMP_GUARD returns this pointer straight out of block_lookup_address_*,
   * skipping the translate_icache_sync() that function does on its normal
   * success path.  After any ROM-cache flush the reset-vector block is newly
   * emitted here, so without a sync the Allegrex can fetch stale I-cache
   * lines / un-written-back D-cache bytes for it.  PPSSPP does not model this,
   * which is why the guard was only ever proven there. */
  translate_icache_sync();
  if (r && r != BLOCK_LOOKUP_UNMAPPABLE) {
    JIT_CODE_CHECK_ENTRY(r);
    return r;
  }
  return bios_swi_entrypoint;        /* last resort: known-good block */
}
#define BADJUMP_GUARD(ret, pc)                                            \
  do { if ((ret) == BLOCK_LOOKUP_UNMAPPABLE) return badjump_recover(pc); } while (0)
#define BADJUMP_EXHAUSTED(pc)  return badjump_recover(pc)
#else
#define BADJUMP_GUARD(ret, pc) do { } while (0)
#define BADJUMP_EXHAUSTED(pc)  return NULL
#endif

#ifdef DISPATCH_CACHE
/* DISPATCH_CACHE (prototype, docs/DYNAREC-PROFILE.md): a direct-mapped
 * {guest pc -> host entry} table probed by mips_indirect_branch_* in asm
 * BEFORE they save the guest registers and call into C.  Filled here, on the
 * success path of the C lookup, so it only ever holds pointers this function
 * itself returned; emptied by every event that can retire or move a
 * translation (all three flush entry points below).  Keys are the exact bits
 * the lookup uses (GBA_PC-masked, aligned, shifted), so a hit returns
 * precisely what the C path would have returned for that pc.  The cycle
 * check (DISPATCH_CYCLE_CHECK) still runs first, unchanged: guest timing is
 * identical by construction, which dr_oracle.py verifies. */
u32 dispatch_cache_arm[2 << DISPATCH_CACHE_BITS] __attribute__((aligned(64)));
u32 dispatch_cache_thumb[2 << DISPATCH_CACHE_BITS] __attribute__((aligned(64)));
#ifdef GBA_PC_MASK
#define DC_KEY_ARM(pc)   ((((pc) & 0x0FFFFFFFu) >> 2))
#define DC_KEY_THUMB(pc) ((((pc) & 0x0FFFFFFFu) >> 1))
#else
#define DC_KEY_ARM(pc)   ((pc) >> 2)
#define DC_KEY_THUMB(pc) ((pc) >> 1)
#endif
#define DC_MASK ((1u << DISPATCH_CACHE_BITS) - 1)
void dispatch_cache_clear(void)
{
  memset(adc_table_arm, 0xFF, sizeof(adc_table_arm));
  memset(adc_table_thumb, 0xFF, sizeof(adc_table_thumb));
}
#define DC_PUT(tbl, key, ptr) do {                                            \
  u32 k_ = (key), i_ = (k_ & DC_MASK) * 2;                                    \
  (tbl)[i_] = k_; (tbl)[i_ + 1] = (u32)(uintptr_t)(ptr);                      \
} while (0)
#else
#define DC_PUT(tbl, key, ptr) do { } while (0)
#endif

#if defined(GPSP_DCACHE) && GPSP_DCACHE
/* Enter a lookup that had no side effects (see GPSP_DCACHE above). */
static void adc_put(u32 thumb, u32 pc, u8 *ret)
{
  u32 key, idx, region;
  uintptr_t *tbl;
  if (!dispatch_cache_on || ret == BLOCK_LOOKUP_UNMAPPABLE)
    return;
  key = GBA_PC(pc) & (thumb ? ~1u : ~3u);
  region = key >> 24;
  if (region == 2 || region == 3) {
    u32 c = key;
    u16 *tagp;
    ramtag_type *te;
#ifdef RAM_ALIAS_BLOCKS
    tagp = ram_tag_at(c, false);
#else
    RAM_MIRROR_CANON(region, c);
    tagp = region == 2 ? (u16 *)(ewram + (c & 0x3FFFF) + 0x40000)
                       : (u16 *)(iwram + (c & 0x7FFF));
#endif
    if (!VALID_TAG(*tagp))
      return;
    te = get_ram_tag(*tagp);
    if (!(thumb ? te->offset_thumb : te->offset_arm))
      return;
  } else if (region != 0 && (region < 5 || region > 0xD || region == 4))
    return;
  tbl = thumb ? adc_table_thumb : adc_table_arm;
  idx = (key >> (thumb ? 1 : 2)) & (ADC_SIZE - 1);
  if (region == 2 || region == 3) {
    u32 prev_reg = (u32)(tbl[idx * 2] >> 24);
    if (prev_reg != 2 && prev_reg != 3) {
      if (adc_ram_n[thumb] < ADC_RAM_TRACK_MAX)
        adc_ram_idx[thumb][adc_ram_n[thumb]++] = (u16)idx;
      else
        adc_ram_over[thumb] = 1;
    }
  }
  tbl[idx * 2 + 1] = (uintptr_t)ret;
  tbl[idx * 2] = key;
  JCTR(15);
}
#define ADC_PUT(thumb, pc, ret) adc_put((thumb), (pc), (ret))
#else
#define ADC_PUT(thumb, pc, ret) do { } while (0)
#endif

u8 function_cc *block_lookup_address_arm(u32 pc)
{
  unsigned i;
  DRPH_SCOPE(DRPH_DISP);
  STALE_SCAN(pc);
  for (i = 0; i < 4; i++) {
    u8 *ret = block_lookup_translate_arm(pc);
    BADJUMP_GUARD(ret, pc);
    if (ret) {
#ifdef JIT_CODE_DISCIPLINE
      translate_icache_sync(); BADJUMP_NOTE_PC(pc);
      JIT_CODE_CHECK_ENTRY(ret);
#else
      translate_icache_sync_ranged(); BADJUMP_NOTE_PC(pc);
#endif
      DC_PUT(dispatch_cache_arm, DC_KEY_ARM(pc), ret);
      ADC_PUT(0, pc, ret);
      return ret;
    }
  }

  /* Same reason as badjump_recover: stdio from the dispatch path blocks the
   * emulation thread on real hardware.  Diagnostic builds only. */
#ifdef BADJUMP_REPORT
  printf("bad jump %x (%x)\n", (unsigned)pc, (unsigned)reg[REG_PC]);
  fflush(stdout);
#endif
  BADJUMP_EXHAUSTED(pc);
}

#if defined(GPSP_LAZY_EXITS)
/* The first execution of a lazy exit (arm_lazy_exit_*): look the target up
 * as an indirect branch would, then point the exit's `b` at it.  Nothing is
 * written when the ROM cache was reset meanwhile (src then lies in a cache
 * that is being refilled), when the answer is not a block of the ROM cache's
 * translated area (BADJUMP recovery answers the BIOS stub), or when the
 * switch has been turned off. */
static void lz_link(u8 *src, u8 *ret, u32 rgen, u32 cgen, u32 vgen)
{
  if (!jit_lazy_exits || !ret || ret == BLOCK_LOOKUP_UNMAPPABLE)
    return;
  if (src >= rom_translation_cache + rom_cache_watermark &&
      src < rom_translation_ptr) {
    if (rgen != rom_flush_gen ||
        ret < rom_translation_cache + rom_cache_watermark ||
        ret >= rom_translation_ptr)
      return;
    JIT_PATCH_BRANCH(src, ret);
    JCTR_SYNC(src, src + 8);
    platform_cache_sync(src, src + 8);
    lz_resolved++;
    return;
  }
  {
    u8 *ram_lo = ram_translation_cache;
    u32 cur_vgen = 0;
#if defined(SMC_RANGE) && SMC_RANGE
    if (smcr_on) {
      ram_lo = smcr_base;
      cur_vgen = smcr_vgen;
    }
#endif
    if (cgen != ram_code_gen || vgen != cur_vgen ||
        src < ram_lo || src >= ram_translation_ptr ||
        ret < ram_lo || ret >= ram_translation_ptr)
      return;
    JIT_PATCH_BRANCH(src, ret);
    JCTR_SYNC(src, src + 8);
    platform_cache_sync(src, src + 8);
    lz_resolved++;
  }
}
u8 function_cc *block_lookup_address_lazy_arm(u32 pc, u8 *src)
{
  u32 rgen = rom_flush_gen;
  u32 cgen = ram_code_gen;
#if defined(SMC_RANGE) && SMC_RANGE
  u32 vgen = smcr_on ? smcr_vgen : 0;
#else
  u32 vgen = 0;
#endif
  u8 *ret = block_lookup_address_arm(pc);
  lz_link(src, ret, rgen, cgen, vgen);
  return ret;
}
u8 function_cc *block_lookup_address_lazy_thumb(u32 pc, u8 *src)
{
  u32 rgen = rom_flush_gen;
  u32 cgen = ram_code_gen;
#if defined(SMC_RANGE) && SMC_RANGE
  u32 vgen = smcr_on ? smcr_vgen : 0;
#else
  u32 vgen = 0;
#endif
  u8 *ret = block_lookup_address_thumb(pc);
  lz_link(src, ret, rgen, cgen, vgen);
  return ret;
}
#endif

u8 function_cc *block_lookup_address_thumb(u32 pc)
{
  unsigned i;
  DRPH_SCOPE(DRPH_DISP);
  STALE_SCAN(pc | 1);
  for (i = 0; i < 4; i++) {
    u8 *ret = block_lookup_translate_thumb(pc);
    BADJUMP_GUARD(ret, pc);
    if (ret) {
      translate_icache_sync(); BADJUMP_NOTE_PC(pc);
      JIT_CODE_CHECK_ENTRY(ret);
      DC_PUT(dispatch_cache_thumb, DC_KEY_THUMB(pc), ret);
      ADC_PUT(1, pc, ret);
      return ret;
    }
  }
  /* Same reason as badjump_recover: stdio from the dispatch path blocks the
   * emulation thread on real hardware.  Diagnostic builds only. */
#ifdef BADJUMP_REPORT
  printf("bad jump %x (%x)\n", (unsigned)pc, (unsigned)reg[REG_PC]);
  fflush(stdout);
#endif
  BADJUMP_EXHAUSTED(pc);
}


// Potential exit point: If the rd field is pc for instructions is 0x0F,
// the instruction is b/bl/bx, or the instruction is ldm with PC in the
// register list.
// All instructions with upper 3 bits less than 100b have an rd field
// except bx, where the bits must be 0xF there anyway, multiplies,
// which cannot have 0xF in the corresponding fields, and msr, which
// has 0x0F there but doesn't end things (therefore must be special
// checked against). Because MSR and BX overlap both are checked for.

#define arm_exit_point                                                        \
 (((opcode < 0x8000000) && ((opcode & 0x000F000) == 0x000F000) &&             \
  ((opcode & 0xDB0F000) != 0x120F000)) ||                                     \
  ((opcode & 0x12FFF10) == 0x12FFF10) ||                                      \
  ((opcode & 0x8108000) == 0x8108000) ||                                      \
  ((opcode >= 0xA000000) && (opcode < 0xF000000)) ||                          \
  ((opcode >= 0xF000000) && (!is_div_swi((opcode >> 16) & 0xFF))))            \

#define arm_opcode_branch                                                     \
  ((opcode & 0xE000000) == 0xA000000)                                         \

#define arm_opcode_swi                                                        \
  ((opcode & 0xF000000) == 0xF000000)                                         \

#define arm_opcode_unconditional_branch                                       \
  (condition == 0x0E)                                                         \

#define arm_load_opcode()                                                     \
  opcode = readaddress32(pc_address_block, (block_end_pc & 0x7FFF));          \
  condition = opcode >> 28;                                                   \
                                                                              \
  opcode &= 0xFFFFFFF;                                                        \
  arm_scan_nv_nop();                                                          \
                                                                              \
  block_end_pc += 4                                                           \

#define arm_branch_target()                                                   \
  branch_target = (block_end_pc + 4 + (((s32)((u32)(opcode << 8))) >> 6))     \

// Contiguous conditional block flags modification - it will set 0x20 in the
// condition's bits if this instruction modifies flags. Taken from the CPU
// switch so it'd better be right this time.

#define arm_set_condition(_condition)                                         \
  block_data[block_data_position].condition = _condition;                     \
  switch((opcode >> 20) & 0xFF)                                               \
  {                                                                           \
    case 0x01:                                                                \
    case 0x03:                                                                \
    case 0x09:                                                                \
    case 0x0B:                                                                \
    case 0x0D:                                                                \
    case 0x0F:                                                                \
      if((((opcode >> 5) & 0x03) == 0) || ((opcode & 0x90) != 0x90))          \
        block_data[block_data_position].condition |= 0x20;                    \
      break;                                                                  \
                                                                              \
    case 0x05:                                                                \
    case 0x07:                                                                \
    case 0x11:                                                                \
    case 0x13:                                                                \
    case 0x15 ... 0x17:                                                       \
    case 0x19:                                                                \
    case 0x1B:                                                                \
    case 0x1D:                                                                \
    case 0x1F:                                                                \
      if((opcode & 0x90) != 0x90)                                             \
        block_data[block_data_position].condition |= 0x20;                    \
      break;                                                                  \
                                                                              \
    case 0x12:                                                                \
      if(((opcode & 0x90) != 0x90) && !(opcode & 0x10))                       \
        block_data[block_data_position].condition |= 0x20;                    \
      break;                                                                  \
                                                                              \
    case 0x21:                                                                \
    case 0x23:                                                                \
    case 0x25:                                                                \
    case 0x27:                                                                \
    case 0x29:                                                                \
    case 0x2B:                                                                \
    case 0x2D:                                                                \
    case 0x2F ... 0x37:                                                       \
    case 0x39:                                                                \
    case 0x3B:                                                                \
    case 0x3D:                                                                \
    case 0x3F:                                                                \
      block_data[block_data_position].condition |= 0x20;                      \
    break;                                                                    \
  }                                                                           \

#define arm_instruction_width 4

#define arm_base_cycles()                                                     \
  cycle_count += def_seq_cycles[pc >> 24][1]                                  \

// For now this just sets a variable that says flags should always be
// computed.

#define arm_dead_flag_eliminate()                                             \
  flag_status = 0xF                                                           \

// The following Thumb instructions can exit:
// b, bl, bx, swi, pop {... pc}, and mov pc, ..., the latter being a hireg
// op only. Rather simpler to identify than the ARM set.

#define thumb_exit_point                                                      \
  (((opcode >= 0xD000) && (opcode < 0xDF00)) ||                               \
   (((opcode & 0xFF00) == 0xDF00) &&                                          \
    (!is_div_swi(opcode & 0xFF))) ||                                          \
   ((opcode >= 0xE000) && (opcode < 0xE800)) ||                               \
   ((opcode & 0xFF00) == 0x4700) ||                                           \
   ((opcode & 0xFF00) == 0xBD00) ||                                           \
   ((opcode & 0xFF87) == 0x4687) ||                                           \
   ((opcode >= 0xF800)))                                                      \

#define thumb_opcode_branch                                                   \
  (((opcode >= 0xD000) && (opcode < 0xDF00)) ||                               \
   ((opcode >= 0xE000) && (opcode < 0xE800)) ||                               \
   (opcode >= 0xF800))                                                        \

#define thumb_opcode_swi                                                      \
  ((opcode & 0xFF00) == 0xDF00)                                               \

#define thumb_opcode_unconditional_branch                                     \
  ((opcode < 0xD000) || (opcode >= 0xDF00))                                   \

#define thumb_load_opcode()                                                   \
  last_opcode = opcode;                                                       \
  opcode = readaddress16(pc_address_block, (block_end_pc & 0x7FFF));          \
                                                                              \
  block_end_pc += 2                                                           \

#define thumb_branch_target()                                                 \
  if(opcode < 0xE000)                                                         \
  {                                                                           \
    branch_target = block_end_pc + 2 + ((s8)(opcode & 0xFF) * 2);             \
  }                                                                           \
  else                                                                        \
                                                                              \
  if(opcode < 0xF800)                                                         \
  {                                                                           \
    branch_target = block_end_pc + 2 + ((s32)((opcode & 0x7FF) << 21) >> 20); \
  }                                                                           \
  else                                                                        \
  {                                                                           \
    if((last_opcode >= 0xF000) && (last_opcode < 0xF800))                     \
    {                                                                         \
      branch_target =                                                         \
       (block_end_pc + ((s32)((last_opcode & 0x07FF) << 21) >> 9) +           \
       ((opcode & 0x07FF) * 2));                                              \
    }                                                                         \
    else                                                                      \
    {                                                                         \
      goto no_direct_branch;                                                  \
    }                                                                         \
  }                                                                           \

#define thumb_set_condition(_condition)                                       \

#define thumb_instruction_width 2

#define thumb_base_cycles()                                                   \
  cycle_count += def_seq_cycles[pc >> 24][0]                                  \

// Here's how this works: each instruction has three different sets of flag
// attributes, each consisiting of a 4bit mask describing how that instruction
// interacts with the 4 main flags (N/Z/C/V).
// The first set, in bits 0:3, is the set of flags the instruction may
// modify. After this pass this is changed to the set of flags the instruction
// should modify - if the bit for the corresponding flag is not set then code
// does not have to be generated to calculate the flag for that instruction.

// The second set, in bits 7:4, is the set of flags that the instruction must
// modify (ie, for shifts by the register values the instruction may not
// always modify the C flag, and thus the C bit won't be set here).

// The third set, in bits 11:8, is the set of flags that the instruction uses
// in its computation, or the set of flags that will be needed after the
// instruction is done. For any instructions that change the PC all of the
// bits should be set because it is (for now) unknown what flags will be
// needed after it arrives at its destination. Instructions that use the
// carry flag as input will have it set as well.

// The algorithm is a simple liveness analysis procedure: It starts at the
// bottom of the instruction stream and sets a "currently needed" mask to
// the flags needed mask of the current instruction. Then it moves down
// an instruction, ANDs that instructions "should generate" mask by the
// "currently needed" mask, then ANDs the "currently needed" mask by
// the 1's complement of the instruction's "must generate" mask, and ORs
// the "currently needed" mask by the instruction's "flags needed" mask.

#define thumb_dead_flag_eliminate()                                           \
{                                                                             \
  u32 needed_mask = 0xff;                                                     \
                                                                              \
  while(--block_data_position >= 0)                                           \
  {                                                                           \
    flag_status = block_data[block_data_position].flag_data;                  \
    block_data[block_data_position].flag_data =                               \
     (flag_status & needed_mask);                                             \
    needed_mask &= ~((flag_status >> 4) & 0x0F);                              \
    needed_mask |= flag_status >> 8;                                          \
  }                                                                           \
}                                                                             \

#define MAX_BLOCK_SIZE   1024   // 2/4KiB blocks max
#define MAX_EXITS          32   // This covers 99% blocks
#if defined(SMC_RANGE) && SMC_RANGE && \
    (MAX_EXITS + 2 > SMCR_XBUF || MAX_BLOCK_SIZE * 4 > SMCR_SWAP)
#error "SMC_RANGE buffers are sized for MAX_EXITS/MAX_BLOCK_SIZE"
#endif

/* SMC_GATE_CHARGE: charge a gated block's tail before its exit.
 *
 * generate_translation_gate ends a block with an indirect jump that neither
 * subtracts the pending cycle_count nor checks the budget, so the instructions
 * between the last cycle-update point and the gate cost the guest nothing.
 * A gate inside a hot loop (the M4A mixer's endpoint gates) therefore makes
 * that loop run partly for free, which moves timer/sound-DMA timing -- the
 * PPSSPP full/control audio divergence.  Charging here restores the cycle
 * total the ungated layout would have charged by the next check point.
 *
 * Scoped to SMC_SCAN_GATE on purpose: blocks that end at MAX_BLOCK_SIZE /
 * MAX_EXITS / the RAM-end clamp keep upstream behaviour, so games that never
 * earn a gate emit byte-identical code. */
#ifdef SMC_GATE_CHARGE
#define SMC_GATE_CHARGE_TAIL()                                                \
  do {                                                                        \
    if (scan_exit_reason == SMC_SCAN_GATE)                                    \
    {                                                                         \
      generate_cycle_update();                                                \
    }                                                                         \
  } while (0)
#else
#define SMC_GATE_CHARGE_TAIL() do { } while (0)
#endif

/* WHERE AN UNMAPPABLE BLOCK EXIT IS SENT, AND WHY IT EMITS NOTHING.
 *
 * The first version of this fix emitted a four-instruction dispatch island per
 * untranslatable exit -- load the guest pc, jump to mips_indirect_branch_*.  It
 * was correct and it was expensive: measured on hardware at +16.4% frame work on
 * heart_soul_light and +8.2% on unbound_double_high, both consoles.  The reason
 * is a feedback loop rather than the loop's own cost.  Every island is 16 bytes
 * of GENERATED code in the RAM translation cache, on workloads that already
 * re-translate constantly; the cache fills sooner, a full flush retires
 * everything, re-translation emits the islands again, and round.  The counter
 * shows it directly: xlat 705 -> 831 in the same window.
 *
 * So exits go to bios_swi_entrypoint instead, and nothing is emitted at all --
 * one patched word per exit.  That block:
 *
 *   * is pre-generated once by init_bios_hooks() BELOW rom_cache_watermark, so
 *     it survives every ROM and RAM cache flush and its address never moves;
 *   * is already designated the safe fallback by this file -- badjump_recover
 *     returns it as its "last resort: known-good block";
 *   * is already patched into RAM blocks by both translate_block_* for a
 *     branch_target of 0x00000008, so a RAM->ROM direct link to it is an
 *     established pattern and not a new hazard.
 *
 * The invariant is unchanged and is the whole point: a translated block never
 * contains a direct jump to an address the translator could not resolve.  An
 * executed garbage branch now enters the BIOS SWI handler, which is defined
 * behaviour for the console even though the guest has already gone wrong -- as
 * against 7283f13, where it fetched from 0x0FFFFFFC and the PSP died.
 *
 * (The emit budget this used to reserve is gone with the islands.  Measured
 * separately: reserving it cost nothing, so it was never the problem -- but
 * with nothing emitted there is nothing to reserve for.) */

block_data_type block_data[MAX_BLOCK_SIZE];
#if defined(SMC_RANGE) && SMC_RANGE
/* smcr_vb: block_data[].update_cycles as the full-flush build would have it
 * now (only the last instruction's flag of a block leaks from one
 * translation into the next, see smcr_translate).  Loaded into block_data
 * before every translation that the full-flush build also makes (ROM, and a
 * RAM block with no kept version) and read back after it. */
static u8 smcr_vb[MAX_BLOCK_SIZE];
static void smcr_vb_load(void)
{
  u32 k;
  for (k = 0; k < MAX_BLOCK_SIZE; k++)
    block_data[k].update_cycles = smcr_vb[k];
}
static void smcr_vb_store(void)
{
  u32 k;
  for (k = 0; k < MAX_BLOCK_SIZE; k++)
    smcr_vb[k] = block_data[k].update_cycles;
}
static u32  smcr_vb_get(u32 k)        { return smcr_vb[k]; }
static void smcr_vb_set(u32 k, u32 v) { smcr_vb[k] = (u8)v; }
static u32  smcr_bd_get(u32 k)        { return block_data[k].update_cycles; }
static void smcr_bd_set(u32 k, u32 v) { block_data[k].update_cycles = (u8)v; }
#endif
block_exit_type block_exits[MAX_EXITS];

#define smc_write_arm_yes() if(!SMCR_REAL()) {                                \
  intptr_t offset = (pc < 0x03000000) ? 0x40000 : -0x8000;                    \
  if(address32(pc_address_block, (block_end_pc & 0x7FFF) + offset) == 0)      \
  {                                                                           \
    address32(pc_address_block, (block_end_pc & 0x7FFF) + offset) =           \
      CODE_TAG_BLOCK32;                                                       \
  }                                                                           \
}

#define smc_write_thumb_yes() if(!SMCR_REAL()) {                              \
  intptr_t offset = (pc < 0x03000000) ? 0x40000 : -0x8000;                    \
  if(address16(pc_address_block, (block_end_pc & 0x7FFF) + offset) == 0)      \
  {                                                                           \
    address16(pc_address_block, (block_end_pc & 0x7FFF) + offset) =           \
      CODE_TAG_BLOCK16;                                                       \
  }                                                                           \
}

#define smc_write_arm_no()                                                    \

#define smc_write_thumb_no()                                                  \


/* A BLOCK THAT STOPS AT A TRANSLATION GATE MUST STILL TAG THE GATE WORD.
 *
 * scan_block tags each address at the top of its loop and tests for a gate
 * only after advancing, so the word AT the gate is left untagged: it becomes
 * "code" only once the block that starts there is itself translated.  Gates
 * are placed at the FINAL word of the block stores that patch code, and that
 * final word is the only one an STM/PUSH checks -- every earlier word goes
 * through execute_aligned_store32, which has no SMC check.  Together that is a
 * hole: while the block ending at the gate is live but the block starting at
 * it has not been translated yet, a store whose earlier words land in the live
 * block and whose checked final word lands on the gate raises NO SMC event,
 * and the live block keeps executing the pre-patch instructions.
 *
 * Measured (PPSSPP, heart_soul_heavy, timing-neutral A/B, 2026-09-24): with
 * only the high endpoint gate 0x0300168c, SoundMainRAM's `stm lr, {r0, r1}`
 * at 0x03001644 rewrites 0x03001688 (unchecked) and 0x0300168c (checked but
 * untagged).  Blocks 030015bc..0300168c and 03001604..0300168c stayed live
 * holding the old `adds sb, r6, sb, asr #23` at 0x03001688 and ran it once
 * per mixer channel: one wrong mixed sample, which is the whole "full vs
 * control" audio divergence.  The low endpoint gate hides it for that one
 * store only -- and not at all when the gate table is full and the low gate
 * cannot be installed.
 *
 * Tagging the gate word as interior code (never as a block start: allocate_tag
 * still happens only when the gate block itself is looked up) makes the final
 * word's check fire whenever a live block precedes it.  Words already tagged
 * are left alone, ROM scans are unaffected, and ungated scans never get here. */
#define smc_tag_gate_arm_yes() if(!SMCR_REAL()) {                             \
  intptr_t offset = (pc < 0x03000000) ? 0x40000 : -0x8000;                    \
  check_pc_region(block_end_pc);                                              \
  if(address16(pc_address_block, (block_end_pc & 0x7FFF) + offset) == 0)      \
    address16(pc_address_block, (block_end_pc & 0x7FFF) + offset) =           \
      CODE_TAG_BLOCK16;                                                       \
  if(address16(pc_address_block, ((block_end_pc + 2) & 0x7FFF) + offset) == 0)\
    address16(pc_address_block, ((block_end_pc + 2) & 0x7FFF) + offset) =     \
      CODE_TAG_BLOCK16;                                                       \
}

#define smc_tag_gate_thumb_yes() if(!SMCR_REAL()) {                           \
  intptr_t offset = (pc < 0x03000000) ? 0x40000 : -0x8000;                    \
  check_pc_region(block_end_pc);                                              \
  if(address16(pc_address_block, (block_end_pc & 0x7FFF) + offset) == 0)      \
    address16(pc_address_block, (block_end_pc & 0x7FFF) + offset) =           \
      CODE_TAG_BLOCK16;                                                       \
}

#define smc_tag_gate_arm_no()
#define smc_tag_gate_thumb_no()

#ifdef NO_GATE_TAG_FIX   /* DIAGNOSTIC A/B only: restore the pre-fix hole */
#undef smc_tag_gate_arm_yes
#undef smc_tag_gate_thumb_yes
#define smc_tag_gate_arm_yes()
#define smc_tag_gate_thumb_yes()
#endif

/* SMC_SCAN_SPCLAMP: stop scanning at the STACK POINTER, not at the top of
 * IWRAM.
 *
 * The stock clamp is block_end_pc == 0x3007FF0 -- the last words of IWRAM --
 * so a scan starting in IWRAM code runs forward through the whole live stack
 * and tags every byte of it as code (SMC_SCAN_RAMEND names exactly this).
 * Once the stack is tagged, ordinary PUSH/STM traffic trips the SMC check and
 * forces a FULL cache flush: one PPSSPP battle measured 10122 SMC flushes,
 * and six of eight gate slots had been spent within a few hundred bytes of SP.
 *
 * Code does not live above SP, so stopping there costs nothing real, and the
 * clamp is safe by construction: worst case is an earlier block boundary,
 * which the translator already handles everywhere.
 *
 * MEASURED: NULL RESULT, do not retry as-is.  The stack grows DOWN, so the
 * live stack sits ABOVE sp and pushes land just BELOW it -- this clamp
 * protects [sp, 0x3008000), which is the wrong side.  The gated stack
 * addresses seen in the field (0x3007a38..0x3007c64) were all below an sp
 * of 0x3007c6c, so the clamp never covered them: s/x were unchanged
 * (s234 x7101 vs s242 x7355) and the crash still landed on b1c9. */
#ifdef SMC_SCAN_SPCLAMP
#define SMC_SCAN_PAST_SP(endpc)                                            \
  ((endpc) >= 0x3000000 && (endpc) < 0x3008000 &&                          \
   reg[REG_SP] >= 0x3000000 && reg[REG_SP] < 0x3008000 &&                  \
   (endpc) >= reg[REG_SP])
#else
#define SMC_SCAN_PAST_SP(endpc) (0)
#endif

#ifdef SMC_WRITE_HISTO
void smc_cover_note(u32 s, u32 e, u32 reason);
#endif

#if defined(SMC_GATE_BITMAP) && defined(SMC_GATES)
/* One bit per RAM halfword. This is a compiled view of the existing gate
 * table: it changes the cost of asking "is this PC gated?", never which PCs
 * are gates or where translated blocks end. */
static u8 smc_gate_iwram[0x8000 >> 4];
static u8 smc_gate_ewram[0x40000 >> 4];

static void smc_gate_map_add(u32 pc)
{
  u32 off;
  u8 *map;
  if ((pc >> 24) == 3) {
    off = (pc & 0x7FFF) >> 1;
    map = smc_gate_iwram;
  } else if ((pc >> 24) == 2) {
    off = (pc & 0x3FFFF) >> 1;
    map = smc_gate_ewram;
  } else {
    return;
  }
  map[off >> 3] |= (u8)(1u << (off & 7));
}

static void smc_gate_map_rebuild(void)
{
  u32 i;
  memset(smc_gate_iwram, 0, sizeof(smc_gate_iwram));
  memset(smc_gate_ewram, 0, sizeof(smc_gate_ewram));
  for (i = 0; i < translation_gate_targets; i++)
    smc_gate_map_add(translation_gate_target_pc[i]);
}

static inline int smc_gate_map_has(u32 pc)
{
  u32 off;
  const u8 *map;
  if ((pc >> 24) == 3) {
    off = (pc & 0x7FFF) >> 1;
    map = smc_gate_iwram;
  } else if ((pc >> 24) == 2) {
    off = (pc & 0x3FFFF) >> 1;
    map = smc_gate_ewram;
  } else {
    return 0;
  }
  return map[off >> 3] & (1u << (off & 7));
}

#ifdef ENTRY_GATES
/* ENTRY_GATES (make ENTRY_GATES=1; needs SMC_GATES + SMC_GATE_BITMAP).  A RAM routine entered at many
 * points (a computed jump into an unrolled loop) is translated once per entry,
 * each block holding the whole rest of the routine: Driver 2's two rasterisers
 * (~4 KB of guest code, ~45 entries each) become ~380 KB of native code and
 * the RAM cache fills every few frames.  When the RAM cache is EXHAUSTED,
 * remember where every block started; from then on a scan stops at those
 * addresses and the block jumps straight to the next one, so each stretch is
 * translated once.  Armed only by an exhaustion flush: a game that never fills
 * the cache never gets one.  One bit per RAM halfword, like the SMC gate map. */
static u8 entry_gate_iwram[0x8000 >> 4];
static u8 entry_gate_ewram[0x40000 >> 4];
u32 entry_gates_armed, entry_gate_count;
static void entry_gates_harvest(void)
{
  const u16 *t = (const u16 *)iwram;
  u32 i, n = 0;
  for (i = 0; i < 0x4000; i++)
    if (VALID_TAG(t[i])) { entry_gate_iwram[i >> 3] |= (u8)(1u << (i & 7)); n++; }
  t = (const u16 *)(ewram + 0x40000);
  for (i = 0; i < 0x20000; i++)
    if (VALID_TAG(t[i])) { entry_gate_ewram[i >> 3] |= (u8)(1u << (i & 7)); n++; }
  entry_gates_armed++;
  entry_gate_count = n;
}
static void entry_gates_reset(void)
{
  memset(entry_gate_iwram, 0, sizeof(entry_gate_iwram));
  memset(entry_gate_ewram, 0, sizeof(entry_gate_ewram));
  entry_gates_armed = entry_gate_count = 0;
}
static inline int entry_gate_has(u32 pc)
{
  u32 off;
  if (!entry_gates_armed)
    return 0;
  if ((pc >> 24) == 3) {
    off = (pc & 0x7FFF) >> 1;
    return entry_gate_iwram[off >> 3] & (1u << (off & 7));
  }
  if ((pc >> 24) == 2) {
    off = (pc & 0x3FFFF) >> 1;
    return entry_gate_ewram[off >> 3] & (1u << (off & 7));
  }
  return 0;
}
#define ENTRY_GATE_SCAN(tag_gate_op)                                         else if (entry_gate_has(block_end_pc)) {                                     tag_gate_op;                                                               scan_exit_reason = SMC_SCAN_GATE;                                          entry_gate_stop = 1;                                                       goto block_end;                                                          }
#else
#define ENTRY_GATE_SCAN(tag_gate_op)
#endif

#define SMC_GATE_MAP_ADD(pc)       smc_gate_map_add(pc)
#define SMC_GATE_MAP_REBUILD()     smc_gate_map_rebuild()
#define SMC_SCAN_GATE_END(tag_gate_op) do {                                \
  if (smc_gate_map_has(block_end_pc)) {                                    \
    tag_gate_op;                                                           \
    scan_exit_reason = SMC_SCAN_GATE;                                      \
    goto block_end;                                                        \
  }                                                                        \
  ENTRY_GATE_SCAN(tag_gate_op)                                             \
} while (0)
#else
#define SMC_GATE_MAP_ADD(pc)       do { } while (0)
#define SMC_GATE_MAP_REBUILD()     do { } while (0)
#define SMC_SCAN_GATE_END(tag_gate_op) do {                                \
  for (i = 0; i < translation_gate_targets; i++) {                          \
    if (block_end_pc == translation_gate_target_pc[i]) {                   \
      tag_gate_op;                                                         \
      scan_exit_reason = SMC_SCAN_GATE;                                    \
      goto block_end;                                                      \
    }                                                                      \
  }                                                                        \
} while (0)
#endif

#define scan_block(type, smc_write_op)                                        \
{                                                                             \
  __label__ block_end;                                                        \
  /* Find the end of the block */                                             \
  do                                                                          \
  {                                                                           \
    check_pc_region(block_end_pc);                                            \
    smc_write_##type##_##smc_write_op();                                      \
    type##_load_opcode();                                                     \
    type##_flag_status();                                                     \
                                                                              \
    if(type##_exit_point)                                                     \
    {                                                                         \
      bool ram_back_branch = false;                                           \
      /* Branch/branch with link */                                           \
      if(type##_opcode_branch)                                                \
      {                                                                       \
        __label__ no_direct_branch;                                           \
        type##_branch_target();                                               \
        block_exits[block_exit_position].branch_target = branch_target;       \
        block_exit_position++;                                                \
        if (ram_region && !type##_opcode_unconditional_branch &&              \
            branch_target < block_end_pc)                                     \
          ram_back_branch = true;                                             \
                                                                              \
        /* Give the branch target macro somewhere to bail if it turns out to  \
           be an indirect branch (ala malformed Thumb bl) */                  \
        no_direct_branch:;                                                    \
      }                                                                       \
                                                                              \
      /* SWI branches to the BIOS, unless it's an HLE call, then it is        \
         not parsed as an exit_point but rather an "instruction" of sorts. */ \
      if(type##_opcode_swi)                                                   \
      {                                                                       \
        block_exits[block_exit_position].branch_target = 0x00000008;          \
        block_exit_position++;                                                \
      }                                                                       \
                                                                              \
      type##_set_condition(condition | 0x10);                                 \
                                                                              \
      /* End RAM blocks at a conditional backward branch (loop backedge) so   \
         self-modifying patching loops (e.g. m4a SoundMainRAM's 16-STM loop)  \
         do not scan past the loop into the code buffer they are rewriting    \
         and re-tag it on every store. */                                     \
      if(ram_back_branch)                                                     \
      {                                                                       \
        scan_exit_reason = SMC_SCAN_MAXEXIT;                                  \
        break;                                                                \
      }                                                                       \
                                                                              \
      /* Only unconditional branches can end the block. */                    \
      if(type##_opcode_unconditional_branch)                                  \
      {                                                                       \
        /* Check to see if any prior block exits branch after here,           \
           if so don't end the block. Starts from the top and works           \
           down because the most recent branch is most likely to              \
           join after the end (if/then form) */                               \
        for(i = block_exit_position - 2; i >= 0; i--)                         \
        {                                                                     \
          if(block_exits[i].branch_target == block_end_pc)                    \
            break;                                                            \
        }                                                                     \
                                                                              \
        if(i < 0)                                                             \
        {                                                                     \
          scan_exit_reason = SMC_SCAN_UNCOND;                                 \
          break;                                                              \
        }                                                                     \
      }                                                                       \
      if(block_exit_position == MAX_EXITS)                                    \
      {                                                                       \
        scan_exit_reason = SMC_SCAN_MAXEXIT;                                  \
        break;                                                                \
      }                                                                       \
    }                                                                         \
    else                                                                      \
    {                                                                         \
      type##_set_condition(condition);                                        \
    }                                                                         \
                                                                              \
    SMC_SCAN_GATE_END(smc_tag_gate_##type##_##smc_write_op());                \
                                                                              \
    block_data[block_data_position].update_cycles = 0;                        \
    block_data_position++;                                                    \
    if((block_data_position == MAX_BLOCK_SIZE) ||                             \
     RAM_SCAN_STOP(block_end_pc) ||                                           \
     SMC_SCAN_PAST_SP(block_end_pc))                                          \
    {                                                                         \
      scan_exit_reason = (block_data_position == MAX_BLOCK_SIZE)              \
                       ? SMC_SCAN_MAXSIZE : SMC_SCAN_RAMEND;                  \
      break;                                                                  \
    }                                                                         \
  } while(1);                                                                 \
                                                                              \
  block_end:;                                                                 \
}                                                                             \

#define arm_fix_pc()                                                          \
  pc &= ~0x03                                                                 \

#define thumb_fix_pc()                                                        \
  pc &= ~0x01                                                                 \

/* A RAM block ends after this much host code.  1024 instructions of data run as
 * code can come to more than the RAM cache holds, and then no flush makes room
 * for them. */
#define MAX_BLOCK_CODE (64 * 1024)
#define BLOCK_CODE_LIMIT()                                                    \
  if (ram_region && pc != block_end_pc &&                                     \
      translation_ptr - block_code > MAX_BLOCK_CODE) {                        \
    block_end_pc = pc;                                                        \
    scan_exit_reason = SMC_SCAN_MAXSIZE;                                      \
  }

/* RAM code that never branches wraps round its region for ever, and only a
 * branch looks at the cycles: a guest that ran wild that way kept the frame from
 * ending.  So the blocks that such code cannot get past look too: those cut off
 * for their length and those at the end of the region. */
#ifndef generate_event_check
#define generate_event_check(type)
#endif

#define update_pc_limits()                                                    \
if (ram_region && !SMCR_REAL()) {                                             \
  if (pc >= 0x3000000) {                                                      \
    iwram_code_min = MIN(pc & 0x7FFF, iwram_code_min);                        \
    iwram_code_max = MAX(pc & 0x7FFF, iwram_code_max);                        \
  } else {                                                                    \
    ewram_code_min = MIN(pc & 0x3FFFF, ewram_code_min);                       \
    ewram_code_max = MAX(pc & 0x3FFFF, ewram_code_max);                       \
  }                                                                           \
}                                                                             \

/* ROM-cache entries for VRAM contain only an immutable PC and a branch to
 * the interpreter bridge. In particular, speculative/direct branch linking
 * must not change reg[PC] while compiling some other block. */
#ifdef HAVE_VRAM_INTERPRETER
#define translate_vram_entry(type)                                           \
  if (GBA_PC_UNCACHED(pc)) {                                                 \
    translation_ptr = rom_translation_ptr;                                   \
    if (translation_ptr > rom_translation_cache + SMCR_ROM_SIZE              \
                          - TRANSLATION_CACHE_LIMIT_THRESHOLD) {             \
      flush_translation_cache_rom();                                         \
      return false;                                                          \
    }                                                                        \
    generate_vram_interpreter(type);                                         \
    rom_translation_ptr = translation_ptr;                                   \
    return true;                                                             \
  }
#else
#define translate_vram_entry(type)
#endif

/* The last blocks the guest asked for that had no translation yet, with their
 * frame (stuck.c): new ground, so the way a guest that ran wild went. */
#define XLAT_TRAIL_N 16
static u32 xlat_trail_pc[XLAT_TRAIL_N], xlat_trail_frame[XLAT_TRAIL_N];
static u32 xlat_trail_n;
#define XLAT_TRAIL(pc)                                                        \
  if (translate_depth == 1) {                                                 \
    xlat_trail_pc[xlat_trail_n % XLAT_TRAIL_N] = (pc);                        \
    xlat_trail_frame[xlat_trail_n++ % XLAT_TRAIL_N] = frame_counter;          \
  }
/* Oldest first; returns how many. */
u32 gpsp_xlat_trail(u32 *pc, u32 *frame, u32 n)
{
  u32 k = MIN(MIN(n, (u32)XLAT_TRAIL_N), xlat_trail_n), i;
  for (i = 0; i < k; i++) {
    pc[i] = xlat_trail_pc[(xlat_trail_n - k + i) % XLAT_TRAIL_N];
    frame[i] = xlat_trail_frame[(xlat_trail_n - k + i) % XLAT_TRAIL_N];
  }
  return k;
}

bool translate_block_arm(u32 pc, bool ram_region)
{
  DRPH_SCOPE(DRPH_XLAT);
  JCTR(0);
  XLAT_TRAIL(pc);
  JD_BLOCK(translate_depth);
  LZ_NOTE_BLOCK();
  u32 opcode = 0;
  u32 last_opcode;
  u32 condition;
  u32 last_condition;
  u32 pc_region = (pc >> 15);
  u32 new_pc_region;
  u8 *pc_address_block = memory_map_read[pc_region];
  u32 block_start_pc = pc;
  u32 block_end_pc = pc;
  u32 block_exit_position = 0;
  s32 block_data_position = 0;
  u32 external_block_exit_position = 0;
  u32 branch_target;
  u32 cycle_count = 0;
  u8 *translation_target;
  u8 *backpatch_address = NULL;
  u8 *translation_ptr = NULL;
  u8 *translation_cache_limit = NULL;
  s32 i;
  u32 flag_status;
  u32 scan_exit_reason = 0;   /* phase 5g diagnostic: why the scan stopped */
#ifdef ENTRY_GATES
  u32 entry_gate_stop = 0;
  u8 *entry_gate_branch_source = NULL;
  u32 entry_gate_branch_target = 0;
#endif
#ifdef SMC_PARTIAL_DIRECT_GATE
  u8 *smc_gate_branch_source = NULL;
  u32 smc_gate_branch_target = 0;
#endif
  block_exit_type external_block_exits[MAX_EXITS];
  generate_block_extra_vars_arm();
  arm_fix_pc();
  translate_vram_entry(arm);

  if(!pc_address_block)
    pc_address_block = load_gamepak_page(pc_region & 0x3FF);

  if (ram_region) {
    SMCR_COUNT_FW_XLAT();
    translation_ptr = ram_translation_ptr;
    translation_cache_limit = &ram_translation_cache[
       ram_translation_cache_size - TRANSLATION_CACHE_LIMIT_THRESHOLD
       - (0x10000 - ram_block_tag) / 2 * sizeof(ramtag_type)];
  } else {
    translation_ptr = rom_translation_ptr;
    translation_cache_limit =
     rom_translation_cache + SMCR_ROM_SIZE -
     TRANSLATION_CACHE_LIMIT_THRESHOLD;
  }

#ifdef JIT_CODE_DISCIPLINE
  /* Everything this block emits lies in [jit_emit_start, the committed
   * translation_ptr); it is recorded as one span at commit. */
  u8 *jit_emit_start = translation_ptr;
#endif
  u8 *block_code = translation_ptr;
  DRPROF_NOTE(translation_ptr, DRC_PROLOGUE);
  generate_block_prologue();

  /* This is a function because it's used a lot more than it might seem (all
     of the data processing functions can access it), and its expansion was
     massacreing the compiler. */

  if(ram_region)
  {
    scan_block(arm, yes);
    /* scan_block has just tagged exactly [block_start_pc, block_end_pc). */
    smc_blk_note_block(block_start_pc, block_end_pc, 0, scan_exit_reason);
    STALE_NOTE(block_start_pc, block_end_pc, 0);
#ifdef SMC_WRITE_HISTO
    smc_cover_note(block_start_pc, block_end_pc, scan_exit_reason);
#endif
  }
  else
  {
    scan_block(arm, no);
  }

  for(i = 0; i < block_exit_position; i++)
  {
    branch_target = block_exits[i].branch_target;

    if((branch_target > block_start_pc) &&
     (branch_target < block_end_pc))
    {
      block_data[(branch_target - block_start_pc) /
       arm_instruction_width].update_cycles = 1;
      /* A conditional entry point needs its own condition check.  The
       * translator emits one header per run of same-condition instructions,
       * so a branch landing mid-run executed the rest of the run
       * unconditionally (Mario Golf's stack-resident loop: bne back into
       * ANDEQ words with Z clear).  0x40, like the flag-setting 0x20, makes
       * translate_arm_instruction close the run here (its skip lands on the
       * entry) and open a fresh header.  (GBAdhoc 4.5.0 COND_ENTRY_FIX.) */
      if((block_data[(branch_target - block_start_pc) /
          arm_instruction_width].condition & 0x0F) != 0x0E)
        block_data[(branch_target - block_start_pc) /
         arm_instruction_width].condition |= 0x40;
    }
  }

  arm_dead_flag_eliminate();

  block_exit_position = 0;
  block_data_position = 0;

  last_condition = 0x0E;

  while(pc != block_end_pc)
  {
    block_data[block_data_position].block_offset = translation_ptr;
    arm_base_cycles();

    if (pc == cheat_master_hook)
    {
      DRPROF_NOTE(translation_ptr, DRC_CHEAT);
      arm_process_cheats();
    }

    update_pc_limits();
    DRPROF_NOTE(translation_ptr, drprof_class_arm(
      readaddress32(pc_address_block, (pc & 0x7FFF)), 0xF));
    translate_arm_instruction();
    block_data_position++;
    BLOCK_CODE_LIMIT();

    /* If it went too far the cache needs to be flushed and the process
       restarted. Because we might already be nested several stages in
       a simple recursive call here won't work, it has to pedal out to
       the beginning. */

    if(translation_ptr > translation_cache_limit ||
       (!ram_region && ARM_ROM_MEM_PC_NEAR_FULL())) {
      if (ram_region) {
        SMCR_REAL_OVERFLOW();
        flush_ram_full++;
#ifdef ENTRY_GATES
        entry_gates_harvest();
#endif
        flush_translation_cache_ram();
      }
      else
        flush_translation_cache_rom();
      return false;
    }

    /* If the next instruction is a block entry point update the
       cycle counter and update */
    if (pc != block_end_pc &&
        block_data[block_data_position].update_cycles)
    {
      DRPROF_NOTE(translation_ptr, DRC_CYCLE_UPD);
      generate_cycle_update();
    }
  }

  SMCR_NOTE_BODY();

  /* This can happen if the last instruction is *not* inconditional */
  if ((last_condition & 0x0F) != 0x0E) {
    generate_branch_patch_conditional(backpatch_address, translation_ptr);
  }

  /* Unconditionally generate translation targets. In case we hit one or
     in the unlikely case that block was too big (and not finalized) */
#ifdef ENTRY_GATES
  if (ram_region && entry_gate_stop && block_exit_position < MAX_EXITS) {
    generate_cycle_update();
    entry_gate_branch_target = pc;
    mips_emit_j_filler(entry_gate_branch_source);
    mips_emit_nop();
  } else
#endif
#ifdef SMC_PARTIAL_DIRECT_GATE
  if (ram_region && smc_partial_active && scan_exit_reason == SMC_SCAN_GATE) {
    smc_gate_branch_target = pc;
    mips_emit_j_filler(smc_gate_branch_source);
    mips_emit_nop();
  } else
#endif
  {
    /* Braced: generate_translation_gate is several statements, so the bare
     * `else` above used to guard only its first one. */
    DRPROF_NOTE(translation_ptr, DRC_TAIL);
    SMC_GATE_CHARGE_TAIL();
    if (ram_region && (scan_exit_reason == SMC_SCAN_MAXSIZE ||
                       RAM_SCAN_STOP(block_end_pc))) {
      generate_event_check(arm);
    }
    generate_translation_gate(arm);
  }

  for(i = 0; i < block_exit_position; i++)
  {
    branch_target = block_exits[i].branch_target;

    if((branch_target >= block_start_pc) && (branch_target < block_end_pc))
    {
      /* Internal branch, patch to recorded address */
      translation_target =
       block_data[(branch_target - block_start_pc) /
        arm_instruction_width].block_offset;

      generate_branch_patch_unconditional(block_exits[i].branch_source,
       translation_target);
    }
    else
    {
      /* External branch, save for later */
      external_block_exits[external_block_exit_position].branch_target =
       branch_target;
      external_block_exits[external_block_exit_position].branch_source =
       block_exits[i].branch_source;
      external_block_exit_position++;
    }
  }

#ifdef ENTRY_GATES
  if (entry_gate_branch_source) {
    external_block_exits[external_block_exit_position].branch_target =
     entry_gate_branch_target;
    external_block_exits[external_block_exit_position].branch_source =
     entry_gate_branch_source;
    external_block_exit_position++;
  }
#endif
#ifdef SMC_PARTIAL_SAFE
  /* ROM survives a RAM-cache flush, so a direct ROM->RAM jump could later
   * enter an overwritten cache slot. Route only those persistent links
   * through a local island. RAM->RAM links stay direct on the normal path;
   * their source disappears whenever the RAM cache is fully reset. */
  for(i = 0; i < external_block_exit_position; i++)
  {
    branch_target = external_block_exits[i].branch_target;
    if (smc_partial_active &&
        SMC_RAM_LINK_NEEDS_DISPATCH(ram_region, branch_target) &&
        (((GBA_PC(branch_target) >> 24) == 2) ||
         ((GBA_PC(branch_target) >> 24) == 3)))
    {
      translation_target = translation_ptr;
      generate_load_pc(reg_a0, GBA_PC(branch_target));
      mips_emit_j(mips_absolute_offset(mips_indirect_branch_arm));
      mips_emit_nop();
      generate_branch_patch_unconditional(
        external_block_exits[i].branch_source, translation_target);
      external_block_exits[i].branch_source = NULL;
    }
  }
#endif

  /* AN UNTRANSLATABLE EXIT MUST NOT BE PATCHED IN AS A DIRECT JUMP.
   *
   * block_lookup_translate_* answers BLOCK_LOOKUP_UNMAPPABLE -- (u8 *)(~0) --
   * for a target outside the regions it handles, and the eager patch loop
   * below only ever tested for NULL.  The sentinel therefore reached
   * generate_branch_patch_unconditional, which emits
   *
   *     j ((0xFFFFFFFF / 4) & 0x3FFFFFF)   ==   j 0x3FFFFFF
   *
   * and MIPS `j` keeps the delay slot's top four PC bits, so the first
   * execution of that branch fetches from 0x0FFFFFFC.  Nothing is mapped
   * there on a PSP: the console takes an instruction-fetch fault with no
   * handler and freezes hard, with no dispatcher call anywhere in the path --
   * which is why BADJUMP_SAFE, which guards block_lookup_address_*, never saw
   * it and why the freeze survived that fix.
   *
   * Speculatively scanned blocks produce these targets routinely -- 223 in one
   * Heart & Soul battle, every one from a block a translation gate started at
   * a non-instruction boundary, and almost none ever executed.  So the rule is
   * containment rather than prediction: send the branch through the runtime
   * dispatcher.  That is lazy (an exit that is never taken costs nothing at
   * all) and it puts the fault back inside BADJUMP_SAFE's reach, where an
   * unmappable guest pc resets the GBA instead of the console.
   *
   * It runs HERE, before translation_ptr is published, because the island has
   * to come out of this block's emit budget; the region test is a pure
   * function of the target address, so nothing needs translating to decide.
   * Worst case is MAX_EXITS islands of 16 bytes = 512 B, and the loop above
   * can only claim an exit this one would (their region sets are disjoint), so
   * the two together stay inside TRANSLATION_CACHE_LIMIT_THRESHOLD's 2 KB. */
  RAM_STRAY_EXITS(arm);
  for(i = 0; i < external_block_exit_position; i++)
  {
    if (!external_block_exits[i].branch_source)
      continue;
    branch_target = external_block_exits[i].branch_target;
    if (branch_target == 0x00000008 || gba_pc_translatable(branch_target))
      continue;
    badjump_contained++;
    generate_branch_patch_unconditional(
      external_block_exits[i].branch_source, bios_swi_entrypoint);
    external_block_exits[i].branch_source = NULL;
  }

  if (ram_region)
    ram_translation_ptr = translation_ptr;
  else
    rom_translation_ptr = translation_ptr;
#ifdef JIT_CODE_DISCIPLINE
  JIT_CODE_EMITTED(jit_emit_start, translation_ptr);
#endif

#ifdef SMC_PARTIAL_DIRECT_GATE
  if (smc_gate_branch_source) {
    translation_target = block_lookup_translate_arm(smc_gate_branch_target);
    if (!translation_target || translation_target == BLOCK_LOOKUP_UNMAPPABLE)
      return false;
    JIT_PATCH_BRANCH(smc_gate_branch_source, translation_target);
  }
#endif

#ifdef XLAT_ITERATIVE
  SMCR_RECORD_EXITS();
  /* Queued in reverse: the end of the queue is popped first, so the exits are
   * resolved in their own order (see XLAT_ITERATIVE above). */
  for(i = (s32)external_block_exit_position - 1; i >= 0; i--)
  {
    if (!external_block_exits[i].branch_source)
      continue;
    if (!defer_external_exit(external_block_exits[i].branch_source,
                             external_block_exits[i].branch_target, 0))
      return false;
  }
  return true;
#else
  for(i = 0; i < external_block_exit_position; i++)
  {
    if (!external_block_exits[i].branch_source)
      continue;
    branch_target = external_block_exits[i].branch_target;
    if(branch_target == 0x00000008)
      translation_target = bios_swi_entrypoint;
    else
      translation_target = block_lookup_translate_arm(branch_target);
    /* Backstop for the classifier above: the sentinel must never reach
     * generate_branch_patch_unconditional.  Aborting the translation is the
     * already-established safe path -- the caller retries, then BADJUMP_SAFE
     * resets the guest. */
    if (!translation_target || translation_target == BLOCK_LOOKUP_UNMAPPABLE)
      return false;
    JIT_PATCH_BRANCH(external_block_exits[i].branch_source,
                     translation_target);
  }
  return true;
#endif
}

bool translate_block_thumb(u32 pc, bool ram_region)
{
  DRPH_SCOPE(DRPH_XLAT);
  JCTR(1);
  XLAT_TRAIL(pc | 1);
  JD_BLOCK(translate_depth);
  LZ_NOTE_BLOCK();
  u32 opcode = 0;
  u32 last_opcode;
  u32 condition;
  u32 pc_region = (pc >> 15);
  u32 new_pc_region;
  u8 *pc_address_block = memory_map_read[pc_region];
  u32 block_start_pc = pc;
  u32 block_end_pc = pc;
  u32 block_exit_position = 0;
  s32 block_data_position = 0;
  u32 external_block_exit_position = 0;
  u32 branch_target;
  u32 cycle_count = 0;
  u8 *translation_target;
  u8 *backpatch_address = NULL;
  u8 *translation_ptr = NULL;
  u8 *translation_cache_limit = NULL;
  s32 i;
  u32 flag_status;
  u32 scan_exit_reason = 0;   /* phase 5g diagnostic: why the scan stopped */
#ifdef ENTRY_GATES
  u32 entry_gate_stop = 0;
  u8 *entry_gate_branch_source = NULL;
  u32 entry_gate_branch_target = 0;
#endif
#ifdef SMC_PARTIAL_DIRECT_GATE
  u8 *smc_gate_branch_source = NULL;
  u32 smc_gate_branch_target = 0;
#endif
  block_exit_type external_block_exits[MAX_EXITS];
  generate_block_extra_vars_thumb();
  thumb_fix_pc();
  translate_vram_entry(thumb);

  if(!pc_address_block)
    pc_address_block = load_gamepak_page(pc_region & 0x3FF);

  if (ram_region) {
    SMCR_COUNT_FW_XLAT();
    translation_ptr = ram_translation_ptr;
    translation_cache_limit = &ram_translation_cache[
       ram_translation_cache_size - TRANSLATION_CACHE_LIMIT_THRESHOLD
       - (0x10000 - ram_block_tag) / 2 * sizeof(ramtag_type)];
  } else {
    translation_ptr = rom_translation_ptr;
    translation_cache_limit = &rom_translation_cache[
       SMCR_ROM_SIZE - TRANSLATION_CACHE_LIMIT_THRESHOLD];
  }

#ifdef JIT_CODE_DISCIPLINE
  /* Everything this block emits lies in [jit_emit_start, the committed
   * translation_ptr); it is recorded as one span at commit. */
  u8 *jit_emit_start = translation_ptr;
#endif
  u8 *block_code = translation_ptr;
  DRPROF_NOTE(translation_ptr, DRC_PROLOGUE);
  generate_block_prologue();

  /* This is a function because it's used a lot more than it might seem (all
     of the data processing functions can access it), and its expansion was
     massacreing the compiler. */

  if(ram_region)
  {
    scan_block(thumb, yes);
    smc_blk_note_block(block_start_pc, block_end_pc, 1, scan_exit_reason);
    STALE_NOTE(block_start_pc, block_end_pc, 1);
#ifdef SMC_WRITE_HISTO
    smc_cover_note(block_start_pc, block_end_pc, scan_exit_reason);
#endif
  }
  else
  {
    scan_block(thumb, no);
  }

  for(i = 0; i < block_exit_position; i++)
  {
    branch_target = block_exits[i].branch_target;

    if((branch_target > block_start_pc) &&
     (branch_target < block_end_pc))
    {
      block_data[(branch_target - block_start_pc) /
       thumb_instruction_width].update_cycles = 1;
    }
  }

  thumb_dead_flag_eliminate();

  block_exit_position = 0;
  block_data_position = 0;

  while(pc != block_end_pc)
  {
    block_data[block_data_position].block_offset = translation_ptr;
    thumb_base_cycles();

    if (pc == cheat_master_hook)
    {
      DRPROF_NOTE(translation_ptr, DRC_CHEAT);
      thumb_process_cheats();
    }

    update_pc_limits();
    DRPROF_NOTE(translation_ptr, drprof_class_thumb(
      readaddress16(pc_address_block, (pc & 0x7FFF)),
      block_data[block_data_position].flag_data));
#ifdef DRPROF_NEGCTL
    /* The oracle's NEGATIVE control (twin only): one extra cycle per Thumb
     * instruction is a real timing change and dr_oracle.py must flag it. */
    cycle_count++;
#endif
    translate_thumb_instruction();
    block_data_position++;
    BLOCK_CODE_LIMIT();

    /* If it went too far the cache needs to be flushed and the process
       restarted. Because we might already be nested several stages in
       a simple recursive call here won't work, it has to pedal out to
       the beginning. */

    if(translation_ptr > translation_cache_limit ||
       (!ram_region && ARM_ROM_MEM_PC_NEAR_FULL()))
    {
      if (ram_region) {
        SMCR_REAL_OVERFLOW();
        flush_ram_full++;
#ifdef ENTRY_GATES
        entry_gates_harvest();
#endif
        flush_translation_cache_ram();
      }
      else
        flush_translation_cache_rom();
      return false;
    }

    /* If the next instruction is a block entry point update the
       cycle counter and update */
    if (pc != block_end_pc &&
        block_data[block_data_position].update_cycles)
    {
      DRPROF_NOTE(translation_ptr, DRC_CYCLE_UPD);
      generate_cycle_update();
    }
  }

  SMCR_NOTE_BODY();

  /* Unconditionally generate translation targets. In case we hit one or
     in the unlikely case that block was too big (and not finalized) */
#ifdef ENTRY_GATES
  if (ram_region && entry_gate_stop && block_exit_position < MAX_EXITS) {
    generate_cycle_update();
    entry_gate_branch_target = pc;
    mips_emit_j_filler(entry_gate_branch_source);
    mips_emit_nop();
  } else
#endif
#ifdef SMC_PARTIAL_DIRECT_GATE
  if (ram_region && smc_partial_active && scan_exit_reason == SMC_SCAN_GATE) {
    smc_gate_branch_target = pc;
    mips_emit_j_filler(smc_gate_branch_source);
    mips_emit_nop();
  } else
#endif
  {
    DRPROF_NOTE(translation_ptr, DRC_TAIL);
    SMC_GATE_CHARGE_TAIL();   /* braced for the same reason as the ARM side */
    if (ram_region && (scan_exit_reason == SMC_SCAN_MAXSIZE ||
                       RAM_SCAN_STOP(block_end_pc))) {
      generate_event_check(thumb);
    }
    generate_translation_gate(thumb);
  }

  for(i = 0; i < block_exit_position; i++)
  {
    branch_target = block_exits[i].branch_target;

    if((branch_target >= block_start_pc) && (branch_target < block_end_pc))
    {
      /* Internal branch, patch to recorded address */
      translation_target =
       block_data[(branch_target - block_start_pc) /
        thumb_instruction_width].block_offset;

      generate_branch_patch_unconditional(block_exits[i].branch_source,
       translation_target);
    }
    else
    {
      /* External branch, save for later */
      external_block_exits[external_block_exit_position].branch_target =
       branch_target;
      external_block_exits[external_block_exit_position].branch_source =
       block_exits[i].branch_source;
      external_block_exit_position++;
    }
  }

#ifdef ENTRY_GATES
  if (entry_gate_branch_source) {
    external_block_exits[external_block_exit_position].branch_target =
     entry_gate_branch_target;
    external_block_exits[external_block_exit_position].branch_source =
     entry_gate_branch_source;
    external_block_exit_position++;
  }
#endif
#ifdef SMC_PARTIAL_SAFE
  for(i = 0; i < external_block_exit_position; i++)
  {
    branch_target = external_block_exits[i].branch_target;
    if (smc_partial_active &&
        SMC_RAM_LINK_NEEDS_DISPATCH(ram_region, branch_target) &&
        (((GBA_PC(branch_target) >> 24) == 2) ||
         ((GBA_PC(branch_target) >> 24) == 3)))
    {
      translation_target = translation_ptr;
      generate_load_pc(reg_a0, GBA_PC(branch_target));
      mips_emit_j(mips_absolute_offset(mips_indirect_branch_thumb));
      mips_emit_nop();
      generate_branch_patch_unconditional(
        external_block_exits[i].branch_source, translation_target);
      external_block_exits[i].branch_source = NULL;
    }
  }
#endif

  /* AN UNTRANSLATABLE EXIT MUST NOT BE PATCHED IN AS A DIRECT JUMP.
   *
   * block_lookup_translate_* answers BLOCK_LOOKUP_UNMAPPABLE -- (u8 *)(~0) --
   * for a target outside the regions it handles, and the eager patch loop
   * below only ever tested for NULL.  The sentinel therefore reached
   * generate_branch_patch_unconditional, which emits
   *
   *     j ((0xFFFFFFFF / 4) & 0x3FFFFFF)   ==   j 0x3FFFFFF
   *
   * and MIPS `j` keeps the delay slot's top four PC bits, so the first
   * execution of that branch fetches from 0x0FFFFFFC.  Nothing is mapped
   * there on a PSP: the console takes an instruction-fetch fault with no
   * handler and freezes hard, with no dispatcher call anywhere in the path --
   * which is why BADJUMP_SAFE, which guards block_lookup_address_*, never saw
   * it and why the freeze survived that fix.
   *
   * Speculatively scanned blocks produce these targets routinely -- 223 in one
   * Heart & Soul battle, every one from a block a translation gate started at
   * a non-instruction boundary, and almost none ever executed.  So the rule is
   * containment rather than prediction: send the branch through the runtime
   * dispatcher.  That is lazy (an exit that is never taken costs nothing at
   * all) and it puts the fault back inside BADJUMP_SAFE's reach, where an
   * unmappable guest pc resets the GBA instead of the console.
   *
   * It runs HERE, before translation_ptr is published, because the island has
   * to come out of this block's emit budget; the region test is a pure
   * function of the target address, so nothing needs translating to decide.
   * Worst case is MAX_EXITS islands of 16 bytes = 512 B, and the loop above
   * can only claim an exit this one would (their region sets are disjoint), so
   * the two together stay inside TRANSLATION_CACHE_LIMIT_THRESHOLD's 2 KB. */
  RAM_STRAY_EXITS(thumb);
  for(i = 0; i < external_block_exit_position; i++)
  {
    if (!external_block_exits[i].branch_source)
      continue;
    branch_target = external_block_exits[i].branch_target;
    if (branch_target == 0x00000008 || gba_pc_translatable(branch_target))
      continue;
    badjump_contained++;
    generate_branch_patch_unconditional(
      external_block_exits[i].branch_source, bios_swi_entrypoint);
    external_block_exits[i].branch_source = NULL;
  }

  if (ram_region)
    ram_translation_ptr = translation_ptr;
  else
    rom_translation_ptr = translation_ptr;
#ifdef JIT_CODE_DISCIPLINE
  JIT_CODE_EMITTED(jit_emit_start, translation_ptr);
#endif

#ifdef SMC_PARTIAL_DIRECT_GATE
  if (smc_gate_branch_source) {
    translation_target = block_lookup_translate_thumb(smc_gate_branch_target);
    if (!translation_target || translation_target == BLOCK_LOOKUP_UNMAPPABLE)
      return false;
    JIT_PATCH_BRANCH(smc_gate_branch_source, translation_target);
  }
#endif

#ifdef XLAT_ITERATIVE
  SMCR_RECORD_EXITS();
  /* Queued in reverse: the end of the queue is popped first, so the exits are
   * resolved in their own order (see XLAT_ITERATIVE above). */
  for(i = (s32)external_block_exit_position - 1; i >= 0; i--)
  {
    if (!external_block_exits[i].branch_source)
      continue;
    if (!defer_external_exit(external_block_exits[i].branch_source,
                             external_block_exits[i].branch_target, 1))
      return false;
  }
  return true;
#else
  for(i = 0; i < external_block_exit_position; i++)
  {
    if (!external_block_exits[i].branch_source)
      continue;
    branch_target = external_block_exits[i].branch_target;
    if(branch_target == 0x00000008)
      translation_target = bios_swi_entrypoint;
    else
      translation_target = block_lookup_translate_thumb(branch_target);
    /* Backstop for the classifier above: the sentinel must never reach
     * generate_branch_patch_unconditional.  Aborting the translation is the
     * already-established safe path -- the caller retries, then BADJUMP_SAFE
     * resets the guest. */
    if (!translation_target || translation_target == BLOCK_LOOKUP_UNMAPPABLE)
      return false;
    JIT_PATCH_BRANCH(external_block_exits[i].branch_source,
                     translation_target);
  }
  return true;
#endif
}

void init_bios_hooks(void)
{
  /* init_emitter has just written the handler stubs into
   * [rom_translation_cache, watermark), and nothing else ever syncs that
   * range: translate_icache_sync only covers [last, ptr), and last is set
   * past the stubs right below.  Emitted code reaches them by `j`/`b`, so
   * they must be visible to instruction fetch.  With the cache in the
   * EBOOT's .bss this held by luck (the stubs are re-emitted identically at
   * the same address on every load); with a heap-allocated cache the bytes
   * under them were ordinary data a moment ago, so make it explicit.  Cost:
   * one writeback + invalidate of a few KiB per ROM load / emitter rebuild. */
#ifdef JIT_CODE_DISCIPLINE
  /* An emitter rebuild is an ownership change: the STUB zone was just
   * rewritten (and with a heap-allocated cache it may have held data).  The
   * stubs are recorded and published, with a whole I-cache invalidate, by
   * the lookup of the BIOS entry below -- before any of them can run. */
  jit_code_owner_changed(JOWN_REBUILD);
  JIT_CODE_WROTE(rom_translation_cache,
                 &rom_translation_cache[rom_cache_watermark]);
#else
  platform_cache_sync(rom_translation_cache,
                      &rom_translation_cache[rom_cache_watermark]);
#endif

  // Pre-generate this entry point so that we can safely invoke fast
  // SWI calls from ROM and RAM regardless of cache flushes.
  rom_translation_ptr = &rom_translation_cache[rom_cache_watermark];
  last_rom_translation_ptr = rom_translation_ptr;
#ifdef DRPROF_TWIN
  drprof_stub_end = rom_translation_ptr;   /* emitter stubs end here */
#endif
  {
    /* Permanent BIOS SWI hook lives below rom_cache_watermark: always link
     * its exits eagerly so a ROM flush can never invalidate its target. */
    u32 saved_lazy = jit_lazy_exits;
    jit_lazy_exits = 0;
    bios_swi_entrypoint = block_lookup_address_arm(0x8);
    jit_lazy_exits = saved_lazy;
  }
  rom_cache_watermark = (u32)(rom_translation_ptr - rom_translation_cache);
#ifdef JIT_CODE_DISCIPLINE
  /* The STUB zone now ends here and is immutable until the next rebuild. */
  jit_code_publish();
  jit_stub_zone_sealed = 1;
#endif
}

void flush_translation_cache_ram(void)
{
  DRPH_SCOPE(DRPH_FLUSH);
  SMCR_FULL_FLUSH_HOOK();
  JCTR(4);
  DRPROF_ZONE_ENTER(DRZ_FLUSH);
#ifdef JIT_CODE_DISCIPLINE
  /* The RAM zone's addresses are about to hold a new generation of code. */
  jit_code_owner_changed(JOWN_RAM_FLUSH);
#endif
#ifdef DRPROF_TWIN
  drprof_forget_ram();
#endif
#ifdef DISPATCH_CACHE
  dispatch_cache_clear();
#endif
  ADC_CLEAR_RAM();
  /* Flushes RAM caches avoiding doing too much work (ie. wiping unused memory) */
  flush_ram_count++;
  flush_ram_total++;
  /*printf("ram flush %d (pc %x), %x to %x, %x to %x\n",
   flush_ram_count, reg[REG_PC], iwram_code_min, iwram_code_max,
   ewram_code_min, ewram_code_max);*/

  /* Phase 5g: price the flush directly instead of inferring it from a frame
   * spike.  Two clock reads on a path that is already the expensive one. */
  u32 flush_t0 = smc_prof_clock ? smc_prof_clock() : 0;

#ifdef SMC_PARTIAL_SAFE
  smc_retired_tag_count = 0;
  smc_partial_wrap_live = 0;
#endif
#ifdef SMC_RETIRE_WINDOW
  smc_max_extent[0] = smc_max_extent[1] = 0;
#endif

  ARM_MEM_PC_RESET_RAM();
#if defined(GPSP_LAZY_EXITS)
  ram_island_ptr = ram_island_sync_ptr = ram_island_base;
  ram_code_gen++;
#endif
  last_ram_translation_ptr = ram_translation_cache;
  ram_translation_ptr = ram_translation_cache;

  // Proceed to clean the SMC area if needed
  // (also try to memset as little as possible for performance)
  if (iwram_code_max) {
    if(iwram_code_max > iwram_code_min) {
      iwram_code_min &= ~15U;
      iwram_code_max = MIN(iwram_code_max + SMC_TAG_SLACK, 0x8000);
      memset(&iwram[iwram_code_min], 0, iwram_code_max - iwram_code_min);
      smc_flush_bytes += iwram_code_max - iwram_code_min;
    } else {
      memset(iwram, 0, 0x8000);
      smc_flush_bytes += 0x8000;
      smc_flush_wide++;
    }
  }

  if (ewram_code_max) {
    if(ewram_code_max > ewram_code_min) {
      ewram_code_min &= ~15U;
      ewram_code_max = MIN(ewram_code_max + SMC_TAG_SLACK, 0x40000);
      memset(&ewram[0x40000 + ewram_code_min], 0, ewram_code_max - ewram_code_min);
      smc_flush_bytes += ewram_code_max - ewram_code_min;
    } else {
      memset(&ewram[0x40000], 0, 0x40000);
      smc_flush_bytes += 0x40000;
      smc_flush_wide++;
    }
  }

  if (smc_prof_clock)
    smc_flush_us += smc_prof_clock() - flush_t0;

  iwram_code_min = ~0U;
  iwram_code_max =  0U;
  ewram_code_min = ~0U;
  ewram_code_max =  0U;
  ram_block_tag = INITIAL_TOP_TAG;
  RAM_ALIAS_RESET();
#ifdef SMC_RETIRE_WINDOW
  /* Every RAM block is gone; from here on each one is noted iff partial
   * retirement is active. */
  smc_window_armed = smc_partial_active ? 1 : 0;
#endif
  DRPROF_ZONE_LEAVE(DRZ_FLUSH);
}

/* Self-modifying-code entry points: identical behaviour to
 * flush_translation_cache_ram(), separate counters.  The cache-exhaustion
 * path in translate_block_{arm,thumb} calls the plain one directly after
 * bumping flush_ram_full; the dynarec stubs call one of these two.  Splitting
 * them tells a "the JIT cache is too small" problem (a bigger cache is the
 * lever) apart from a "this game keeps writing over its own code" problem
 * (only finer-grained invalidation is), and then tells the two SMC *sources*
 * apart, which want different mitigations:
 *   _smc  a single CPU store from translated code landed on a tagged
 *         halfword (smc_write in the store stubs).
 *   _dma  a DMA transfer wrote into tagged IWRAM/EWRAM.  CPU_ALERT_SMC is
 *         raised ONLY by dma_write_iwram/dma_write_ewram (gba_memory.c), so
 *         the write_io_epilogue path is exactly and only the DMA case.  A
 *         DMA knows its whole destination range up front, so this is the
 *         source a range-invalidate could actually address. */
#ifdef SMC_PARTIAL_SAFE
/* Selective SMC invalidation used by the current hardware experiment.
 * Tags identify block starts, while per-mode end addresses record exact
 * source ranges. */
/* Record a block's source extent in CANONICAL addresses.
 *
 * start_pc/end_pc are the raw pcs the scan walked, so a block translated from
 * a mirror (0x0300xxxx + k*0x8000, 0x02xxxxxx + k*0x40000) used to store a
 * raw end that the canonical overlap test in flush_translation_cache_ram_range
 * compares against canonical write addresses -- a block starting at canonical
 * S but recorded with a mirror end could be judged "not overlapping" a write
 * it really covers.  Tags are already canonical (they index by offset), so
 * rebasing the end onto base + offset(start) + length makes the extent exact
 * for every non-wrapping block; wrapping ones set smc_partial_wrap_live. */
#ifdef SMC_RETIRE_WINDOW
/* SMC_RETIRE_WINDOW (prototype, docs/DYNAREC-PROFILE.md): the longest source
 * extent recorded for a live RAM block since the last full RAM flush, per
 * region ([0] IWRAM, [1] EWRAM).  No block can start further than this below
 * a write and still cover it, so flush_translation_cache_ram_range scans
 * from lo - max_extent instead of lo - MAX_BLOCK_SIZE*4 (4 KiB): the twin
 * measured that tag walk at ~41k instructions per SMC event on Heart & Soul. */
#endif

void ramtag_note_extent(u32 start_pc, u32 end_pc, u32 thumb)
{
  u16 *tagp;
  u32 off, base, size, len, canon_end;

  if (!smc_partial_active)
    return;

  if (start_pc >= 0x03000000 && start_pc < 0x04000000) {
    tagp = (u16 *)iwram;
    base = 0x03000000;
    size = 0x8000;
  } else if (start_pc >= 0x02000000 && start_pc < 0x03000000) {
    tagp = (u16 *)(ewram + 0x40000);
    base = 0x02000000;
    size = 0x40000;
  } else {
    return;
  }
  off = start_pc & (size - 1);
  len = end_pc - start_pc;          /* > 0 and <= MAX_BLOCK_SIZE * 4 */
#ifdef SMC_RETIRE_WINDOW
  if (len > smc_max_extent[base == 0x02000000])
    smc_max_extent[base == 0x02000000] = len;
#endif
  if (off + len > size) {
    smc_partial_wrap_live = 1;
    canon_end = base + size;
  } else {
    canon_end = base + off + len;
  }

  if (VALID_TAG(tagp[off >> 1])) {
    ramtag_type *te = get_ram_tag(tagp[off >> 1]);
    if (thumb)
      te->blk_end_thumb = canon_end;
    else
      te->blk_end_arm = canon_end;
  }
}

/* Retire every translation whose source overlaps [low, high). Cross-block
 * branches into RAM are indirect under this flag, so clearing an offset
 * cannot leave a generated jump pointing at the retired cache entry. */
static void flush_translation_cache_ram_range(u32 low, u32 high)
{
  u16 *tagp;
  u32 base, bytes, lo_off, hi_off, first, last, i, target_slot, domain_end;

#ifdef DISPATCH_CACHE
  /* A retired block's stable thunk jumps straight back into
   * mips_indirect_branch_*: a surviving {pc -> thunk} entry would loop. */
  dispatch_cache_clear();
#endif

  if (smc_partial_wrap_live ||
      high <= low || (low >> 24) != ((high - 1) >> 24)) {
    flush_translation_cache_ram();
    return;
  }

  if ((low >> 24) == 3) {
    tagp = (u16 *)iwram;
    base = 0x03000000;
    bytes = 0x8000;
  } else if ((low >> 24) == 2) {
    tagp = (u16 *)(ewram + 0x40000);
    base = 0x02000000;
    bytes = 0x40000;
  } else {
    flush_translation_cache_ram();
    return;
  }

  lo_off = low - base;
  hi_off = high - base;
  if (lo_off >= bytes || hi_off > bytes) {
    flush_translation_cache_ram();
    return;
  }

  /* The first STM in SoundMainRAM is followed by three more stores that
   * patch the same generated mixer block. A full flush naturally clears all
   * of their tags on the first trap. Preserve that atomic behavior by
   * extending retirement through the gated block beginning at the reported
   * final word; later stores in the batch then see no live tags. */
  target_slot = (hi_off - 4) >> 1;
  if (!VALID_TAG(tagp[target_slot])) {
    flush_translation_cache_ram();
    return;
  }
  {
    ramtag_type *target = get_ram_tag(tagp[target_slot]);
    domain_end = target->blk_end_arm;
    if (target->blk_end_thumb > domain_end)
      domain_end = target->blk_end_thumb;
  }
  if (domain_end <= high || domain_end > base + bytes) {
    flush_translation_cache_ram();
    return;
  }
  high = domain_end;
  hi_off = high - base;

  /* ARM is the wider ISA, so this is the hard maximum source span for
   * either mode. Exact extents filter unrelated starts inside the window. */
#ifdef SMC_RETIRE_WINDOW
  {
    u32 span = smc_max_extent[base == 0x02000000] + 4;
    u32 full = (lo_off > MAX_BLOCK_SIZE * 4)
             ? (lo_off - MAX_BLOCK_SIZE * 4) >> 1 : 0;
    if (!smc_window_armed || span > MAX_BLOCK_SIZE * 4)
      span = MAX_BLOCK_SIZE * 4;
    first = (lo_off > span) ? (lo_off - span) >> 1 : 0;
#ifdef SMC_RETIRE_WINDOW_CHECK
    /* The assumption, checked: nothing live between the full window's start
     * and the short one's may overlap the write.  A block there without an
     * extent, or with one reaching `low`, would be missed. */
    for (i = full; i < first; i++) {
      if (VALID_TAG(tagp[i])) {
        ramtag_type *te = get_ram_tag(tagp[i]);
        if ((SMC_RAM_LIVE_OFFSET(te, arm) &&
             (!te->blk_end_arm || te->blk_end_arm > low)) ||
            (SMC_RAM_LIVE_OFFSET(te, thumb) &&
             (!te->blk_end_thumb || te->blk_end_thumb > low))) {
          smc_window_violations++;
#ifdef DRPROF_TWIN
          fprintf(stderr, "SMC_RETIRE_WINDOW VIOLATION: live block at %08x "
                  "overlaps write %08x but lies outside the %u-byte window\n",
                  base + (i << 1), low, span);
          abort();
#endif
          first = full;        /* fall back to the proven walk */
          break;
        }
      }
    }
#else
    (void)full;
#endif
  }
#else
  first = (lo_off > MAX_BLOCK_SIZE * 4)
        ? (lo_off - MAX_BLOCK_SIZE * 4) >> 1 : 0;
#endif
  last = (hi_off + 1) >> 1;
  if (last > (bytes >> 1))
    last = bytes >> 1;

  /* Validate the complete retirement set before changing any entry. */
  for (i = first; i < last; i++) {
    if (VALID_TAG(tagp[i])) {
      ramtag_type *te = get_ram_tag(tagp[i]);
      u32 start = base + (i << 1);

      if ((SMC_RAM_LIVE_OFFSET(te, arm) && (!te->blk_end_arm ||
#ifndef SMC_PARTIAL_SAFE_NO_TRAMP
           (start < high && te->blk_end_arm > low &&
            te->code_bytes_arm < 8) ||
#endif
           0)) ||
          (SMC_RAM_LIVE_OFFSET(te, thumb) && (!te->blk_end_thumb ||
#ifndef SMC_PARTIAL_SAFE_NO_TRAMP
           (start < high && te->blk_end_thumb > low &&
            te->code_bytes_thumb < 8) ||
#endif
           0))) {
        flush_translation_cache_ram();
        return;
      }
    }
  }

  for (i = first; i < last; i++) {
    if (VALID_TAG(tagp[i])) {
      ramtag_type *te = get_ram_tag(tagp[i]);
      u32 start = base + (i << 1);

      if (SMC_RAM_LIVE_OFFSET(te, arm) &&
          start < high && te->blk_end_arm > low) {
#ifdef SMC_PARTIAL_STABLE_THUNK
        smc_stable_thunk_dispatch(SMC_RAM_PUBLIC_ENTRY(te, arm), start, 0);
        te->code_bytes_arm = 0;
#else
#ifndef SMC_PARTIAL_SAFE_NO_TRAMP
        u8 *entry = &ram_translation_cache[te->offset_arm];
        u8 *translation_ptr = entry - 16;
        generate_load_imm(reg_a0, start);
        mips_emit_j(mips_absolute_offset(mips_indirect_branch_arm));
        mips_emit_nop();
        generate_branch_patch_unconditional(entry, entry - 16);
        address32(entry, 4) = 0;
#ifdef JIT_CODE_DISCIPLINE
        JIT_CODE_WROTE(entry - 16, entry + 8);
#else
        platform_cache_sync(entry - 16, entry + 8);
#endif
#endif
        te->offset_arm = 0;
#endif
        flush_ram_partial++;
      }
      if (SMC_RAM_LIVE_OFFSET(te, thumb) &&
          start < high && te->blk_end_thumb > low) {
#ifdef SMC_PARTIAL_STABLE_THUNK
        smc_stable_thunk_dispatch(SMC_RAM_PUBLIC_ENTRY(te, thumb), start, 1);
        te->code_bytes_thumb = 0;
#else
#ifndef SMC_PARTIAL_SAFE_NO_TRAMP
        u8 *entry = &ram_translation_cache[te->offset_thumb];
        u8 *translation_ptr = entry - 16;
        generate_load_imm(reg_a0, start);
        mips_emit_j(mips_absolute_offset(mips_indirect_branch_thumb));
        mips_emit_nop();
        generate_branch_patch_unconditional(entry, entry - 16);
        address32(entry, 4) = 0;
#ifdef JIT_CODE_DISCIPLINE
        JIT_CODE_WROTE(entry - 16, entry + 8);
#else
        platform_cache_sync(entry - 16, entry + 8);
#endif
#endif
        te->offset_thumb = 0;
#endif
        flush_ram_partial++;
      }
    }
  }

#ifdef JIT_CODE_DISCIPLINE
  /* Every retirement above patched existing code: publish it now, once for
   * the whole batch, before anything can run (the store stub's next stop
   * is the lookup, but the rule is not allowed to depend on that). */
  jit_code_publish();
#endif

  /* Suppress the other stores in this patch iteration, as a full flush does,
   * but keep the trapping STM's FINAL word tagged. Only that highest-address
   * store uses execute_store_u32 and performs an SMC check; retaining the low
   * word instead lets a later channel iteration escape when the generated
   * target has not run yet to reconstruct its tags. The other three STMs in
   * this iteration target different final words and remain atomic with it. */
  {
    u16 trigger_tag = tagp[target_slot];
    for (i = lo_off >> 1; i < (hi_off >> 1); i++)
      if (VALID_TAG(tagp[i]) &&
          !smc_remember_retired_tag(base + (i << 1), tagp[i])) {
        flush_translation_cache_ram();
        return;
      }
    memset(&tagp[lo_off >> 1], 0, hi_off - lo_off);
    tagp[target_slot] = trigger_tag;
  }
}

#elif defined(SMC_PARTIAL)
/* Record a freshly scanned block's source extent against its tag.  Called
 * from smc_blk_note_block() the moment scan_block settles block_end_pc — and
 * crucially BEFORE the external-exit resolution that can recursively
 * translate other blocks, so no nested translation can clobber it.  The tag
 * itself is already allocated: block_lookup_translate() does that before it
 * ever calls translate_block. */
u32 smc_max_blk_len = 64;   /* longest RAM block seen, bytes (bounds the scan) */

/* UNCONDITIONAL-BRANCH BARRIERS — one bit per halfword.
 *
 * TempGBA's insight (cpu.c partial_clear_metadata): no translated block can
 * span an unconditional branch, because nothing falls through one.  So every
 * block that could possibly cover an address lies between the nearest
 * barriers around it — a bound that comes from code GEOMETRY and therefore
 * cannot be invalidated by our own bookkeeping, which is what defeated every
 * tag-adjacency scheme (v1-v6).
 *
 * gpSP already knows where these are: scan_block reports SMC_SCAN_UNCOND
 * when it stops on one.  It simply never recorded the position.
 * IWRAM 32 KiB -> 2 KiB of bits, EWRAM 256 KiB -> 16 KiB. */
static u8 uncond_iw[0x8000 >> 4];
static u8 uncond_ew[0x40000 >> 4];

static u8 *uncond_map(u32 gba_addr, u32 *hw_off, u32 *hw_lim)
{
  if (gba_addr >= 0x03000000) {
    *hw_off = (gba_addr & 0x7FFF) >> 1;  *hw_lim = 0x8000 >> 1;
    return uncond_iw;
  }
  *hw_off = (gba_addr & 0x3FFFF) >> 1;   *hw_lim = 0x40000 >> 1;
  return uncond_ew;
}

void ramtag_note_extent(u32 start_pc, u32 end_pc, u32 thumb)
{
  u16 *tagp;
  u32  off;

  if (end_pc > start_pc && (end_pc - start_pc) > smc_max_blk_len)
    smc_max_blk_len = end_pc - start_pc;

  if (start_pc >= 0x03000000 && start_pc < 0x04000000) {
    tagp = (u16 *)iwram;   off = (start_pc & 0x7FFF) >> 1;
  } else if (start_pc >= 0x02000000 && start_pc < 0x03000000) {
    tagp = (u16 *)(ewram + 0x40000); off = (start_pc & 0x3FFFF) >> 1;
  } else {
    return;                              /* ROM block: no RAM tag to annotate */
  }

  if (VALID_TAG(tagp[off])) {
    ramtag_type *te = get_ram_tag(tagp[off]);
    te->blk_start = start_pc;
    te->blk_end   = end_pc;
  }
  (void)thumb;
}

/* Record "no block spans this point" at a block end that stopped on an
 * unconditional branch.  Called only for SMC_SCAN_UNCOND. */
void ramtag_note_barrier(u32 end_pc)
{
  u32 h, lim;
  u8 *map;
  if (end_pc < 0x02000000 || end_pc >= 0x04000000)
    return;
  map = uncond_map(end_pc, &h, &lim);
  if (h < lim)
    map[h >> 3] |= (u8)(1u << (h & 7));
}

/* Partial RAM invalidation (experiment).
 *
 * Measured on Pokemon Unbound: one self-modifying ARM block in IWRAM
 * (030061e4-03006358) patches four words of its own body ~1450x/second, and
 * every one of those writes wipes the ENTIRE RAM translation cache.  The
 * telemetry priced the collateral at ~5 block re-translations per write
 * (xlat ~37000 for ~7040 writes), and dynarec compilation then eats 40-61%
 * of the frame.
 *
 * The tag array doubles as a block map: 0 = no code, CODE_TAG_BLOCK16
 * (0x0101) = an instruction inside a block, anything greater = a block START
 * whose value indexes the ramtag table.  So the block covering an address is
 * found by walking back to the nearest block-start tag and forward to the
 * end of the tagged run.  Clearing just those tags retires exactly one block;
 * everything else keeps its translation.
 *
 * NOTE ON SAFETY — this is why it is behind a flag and lives in the lab.
 * translate_block patches DIRECT branches between blocks
 * (generate_branch_patch_unconditional at the end of translate_block_arm).
 * If another block already holds a patched jump into the block we retire, it
 * will keep jumping to the stale translation.  The deterministic frame-dump
 * oracle in the harness is what decides whether that happens in practice for
 * this game: identical dump = safe here, different dump = this needs
 * back-reference bookkeeping before it can ever ship.
 *
 * ram_translation_ptr is deliberately NOT rewound — the retired code is
 * simply abandoned.  The cache-exhaustion path in translate_block already
 * calls the full flush when it fills, so the leak is self-limiting. */
static void flush_translation_cache_ram_block(u32 gba_addr)
{
  u16 *tagbase, *tagp;
  u32 off, lim;

  if (gba_addr >= 0x03000000) {          /* IWRAM: tags live 32 KiB below */
    tagbase = (u16 *)(iwram);
    off     = (gba_addr & 0x7FFF) >> 1;
    lim     = 0x8000 >> 1;
  } else {                               /* EWRAM: tags live at +0x40000 */
    tagbase = (u16 *)(ewram + 0x40000);
    off     = (gba_addr & 0x3FFFF) >> 1;
    lim     = 0x40000 >> 1;
  }

  tagp = tagbase;
  if (!tagp[off])                        /* not code after all — nothing to do */
    return;

  /* WHY A WINDOW AND NOT JUST "THE" BLOCK.
   *
   * v1 walked back to the nearest block start and retired that one block.
   * It ran Unbound at 59.9 fps with a byte-identical video frame — and
   * silently corrupted audio (hash e9c60c3e vs baseline 358b532f, proven
   * deterministic by a repeat run).  A trampoline at the retired entry point
   * changed nothing, which ruled out stale jumps.
   *
   * The real flaw: gpSP starts a block at every branch target, so SEVERAL
   * blocks can span one address.  A block starting further back can reach
   * across the written word, and its own start tag halts the backward walk,
   * so v1 never found it.  That block stays live holding stale code — which
   * is why the M4A sound driver kept playing outdated mixer code while
   * graphics were unaffected.  The full flush was correct precisely because
   * it killed every block regardless of overlap.
   *
   * A block is at most MAX_BLOCK_SIZE (1024) instructions = 4 KiB, so any
   * block covering this address must START within 4 KiB behind it.  Retire
   * every block starting in that window.  Over-invalidation is safe (it only
   * costs re-translation); under-invalidation is the bug above. */
  {
    /* v2 used a flat 4 KiB window (MAX_BLOCK_SIZE) and was CORRECT but slow:
     * 26.9 fps, worse than the 29.4 baseline, because it retired every block
     * in the window whether or not it reached the write.
     *
     * Tighter and still exact: scan_block tags EVERY instruction slot of a
     * block, so a block that spans this address has an unbroken run of tags
     * from its own start all the way through it.  Walking back only while the
     * tags stay non-zero therefore reaches every block that can possibly
     * cover the write, and stops dead at the first untagged byte — no block
     * spans a gap.  A fixed window can only be larger than this, never more
     * correct. */
    /* Window bounded by the LONGEST BLOCK SEEN SO FAR, not by tag adjacency.
     *
     * Each earlier attempt failed in its own way and this combines what they
     * proved.  Following the tag run (v3/v5) is fragile: retiring punches
     * holes in it (v4 -> wrong audio) and never clearing lets the run grow
     * until the scan covers all of IWRAM (v5 -> the emulator stalled before
     * its first heartbeat).  A flat 4 KiB window (v2) was correct but retired
     * everything in it and ran slower than the full flush.
     *
     * Any block spanning this address must START no earlier than
     * smc_max_blk_len bytes behind it — that is a hard bound, independent of
     * the tag map's shape, so fragmentation cannot defeat it and the scan can
     * never run away.  Measured blocks here are ~400 bytes, far below the
     * 4 KiB MAX_BLOCK_SIZE ceiling, so the window stays small.  Coverage is
     * then tested EXACTLY against each candidate's recorded extent.
     * Tags are never cleared: they mean "code lives here", which stays true,
     * and clearing them would blind the SMC check to future writes. */
    u32 bh, blim;
    u8 *bmap = uncond_map(gba_addr, &bh, &blim);
    u32 cap  = (smc_max_blk_len >> 1) + 2;      /* hard ceiling, in slots */
    u32 lo = off, hi = off, i, steps = 0;

    /* This write may have edited the very instruction a barrier stands on,
     * so drop barriers across the written word before trusting them. */
    if (bh < blim) {
      bmap[bh >> 3]       &= (u8)~(1u << (bh & 7));
      if (bh + 1 < blim)
        bmap[(bh+1) >> 3] &= (u8)~(1u << ((bh+1) & 7));
    }

    /* Walk back to the nearest barrier — provably past every block that can
     * reach this address.  The cap is a safety valve: if no barrier turns up
     * within the longest block ever seen, fall back to the full flush rather
     * than scan further.  Correctness never depends on the walk being short. */
    while (lo > 0 && steps < cap &&
           !(bmap[(lo - 1) >> 3] & (1u << ((lo - 1) & 7)))) {
      lo--; steps++;
    }
    if (steps >= cap) {
      flush_translation_cache_ram();
      return;
    }

    while (hi + 1 < lim && tagp[hi + 1] == CODE_TAG_BLOCK16)
      hi++;                              /* forward to the end of this block */

    for (i = lo; i <= hi; i++) {
      if (VALID_TAG(tagp[i])) {
        ramtag_type *te = get_ram_tag(tagp[i]);
        /* Retire only blocks that genuinely span the written address.  With
         * a recorded extent this is exact: no missed overlaps (v1's audio
         * corruption) and no needless retirements (v2 being slower than the
         * full flush).  Blocks with no extent recorded are retired anyway —
         * unknown means assume guilty. */
        if (!te->blk_end ||
            (gba_addr >= te->blk_start && gba_addr < te->blk_end)) {
          /* Retire by clearing the CACHE OFFSETS only — never the tags.
           *
           * v4 zeroed the retired block's tags and was still wrong (a third
           * audio hash, 50bdf44f).  Reason: the walk-back above relies on an
           * unbroken run of tags from a block's start through the written
           * address, and zeroing tags punches holes in runs that OTHER,
           * overlapping blocks still depend on — so the next write stops
           * early at the hole and misses blocks starting before it.  Our own
           * bookkeeping was destroying the map we navigate by.
           *
           * The tag only needs to mean "code lives at this halfword", which
           * stays true.  block_lookup_translate reuses the existing tag when
           * VALID_TAG holds and re-translates whenever the offset is 0, so
           * clearing the offset alone is a complete retirement — and the tag
           * map stays contiguous forever. */
          /* LEAVE A TRAMPOLINE AT THE OLD ENTRY POINT.
           *
           * Retiring by clearing offsets is enough only while nothing holds a
           * patched direct jump into this block.  Translation gates break that
           * assumption on purpose: they make the self-modified addresses into
           * block STARTS, and block starts are the only thing
           * generate_branch_patch_unconditional ever targets.  So the gates
           * manufacture inbound jumps pointing exactly at the words the sound
           * driver rewrites — and a retired block still gets entered through
           * them, running the stale translation.  Audible as music that plays
           * correctly, screeches, recovers, screeches: dispatcher entry is
           * fine, stale-jump entry is garbage.
           *
           * Overwriting the entry with a jump to the block-lookup dispatcher
           * makes every stale jump land somewhere that re-translates the
           * modified code.  (Tried once before against a DIFFERENT bug —
           * missed overlapping blocks — where it correctly changed nothing.) */
          /* SIZE GUARD.  The trampoline is 4 instructions = 16 bytes.  A block
           * whose translation is shorter than that would have the trampoline
           * spill into whatever was emitted next — and translation gates make
           * short blocks common by design, because they deliberately split at
           * the self-modified words.  Corrupting a neighbouring block is
           * exactly the kind of damage that shows up as intermittently
           * mangled audio, so refuse to write one that does not fit and take
           * the safe full flush instead. */
          if (te->blk_start && te->code_bytes >= 16) {
            unsigned k;
            for (k = 0; k < 2; k++) {
              u32 coff = k ? te->offset_thumb : te->offset_arm;
              if (coff) {
                u8 *entry = &ram_translation_cache[coff];
                u8 *translation_ptr = entry;
                mips_emit_lui(reg_a0, (te->blk_start >> 16) & 0xFFFF);
                mips_emit_ori(reg_a0, reg_a0, te->blk_start & 0xFFFF);
                mips_emit_j(((u32)(k ? &mips_indirect_branch_thumb
                                     : &mips_indirect_branch_arm)) >> 2);
                mips_emit_nop();
#ifdef JIT_CODE_DISCIPLINE
                JIT_CODE_WROTE(entry, translation_ptr);
#else
                platform_cache_sync(entry, translation_ptr);
#endif
              }
            }
          }
          te->offset_arm   = 0;
          te->offset_thumb = 0;
          flush_ram_partial++;
        }
      }
    }

    /* MAKE THE RE-TRANSLATION CHEAP, not just rare.
     *
     * Measured: correct invalidation alone gets 31.5 fps vs 29.4 baseline —
     * only 7%.  Retiring the right blocks was never the expensive part; the
     * cost is recompiling ONE 372-byte self-modifying routine ~1450 times a
     * second.  The 59.9 fps variants were fast only because they skipped
     * that necessary work.
     *
     * gpSP already supports translation gates (scan_block stops when
     * block_end_pc hits one) but nothing ever populates the list.  Adding a
     * gate at the written address splits future blocks there, so the word
     * being patched sits on a block boundary and only a SMALL block has to be
     * rebuilt each time instead of the whole routine.  This is what TempGBA's
     * partial_flush_ram_stub does after its partial clear.
     *
     * 8 slots, and Unbound's storm is 4 addresses, so they fit. */
    /* (gate insertion now lives in flush_translation_cache_ram_smc, behind
     * SMC_GATES, so gates and partial invalidation can be A/B'd separately) */
#ifdef JIT_CODE_DISCIPLINE
    jit_code_publish();   /* the trampolines patched existing code */
#endif
    return;
  }
#if 0  /* v1, kept for the record — see the comment above for why it is wrong */
  while (off > 0 && tagp[off] == CODE_TAG_BLOCK16)
    off--;

  if (!VALID_TAG(tagp[off])) {
    flush_translation_cache_ram();
    return;
  }

  {
    ramtag_type *trentry = get_ram_tag(tagp[off]);
    /* THE CORRECTNESS PIECE.  Clearing the tag alone is NOT enough: other
     * blocks hold patched DIRECT jumps into this block's entry point, and
     * they would keep running the stale translation.  Measured consequence:
     * Unbound's video stayed byte-identical while its audio hash changed
     * (e9c60c3e vs 358b532f) because the M4A sound driver in IWRAM is
     * exactly the self-modifying code being retired.
     *
     * So leave a TRAMPOLINE at the old entry point instead of abandoning it.
     * gpSP only ever patches branches to block STARTS, so every stale jump
     * lands here and gets re-dispatched through the normal lookup, which
     * re-translates the modified code.  4 instructions, written once per
     * retirement. */
    u32 blk_pc = ((gba_addr >= 0x03000000) ? 0x03000000 : 0x02000000)
               + (off << 1);
    unsigned k;
    for (k = 0; k < 2; k++)
    {
      u32 coff = k ? trentry->offset_thumb : trentry->offset_arm;
      if (coff)
      {
        u8 *entry = &ram_translation_cache[coff];
        u8 *translation_ptr = entry;
        mips_emit_lui(reg_a0, (blk_pc >> 16) & 0xFFFF);
        mips_emit_ori(reg_a0, reg_a0, blk_pc & 0xFFFF);
        mips_emit_j(((u32)(k ? &mips_indirect_branch_thumb
                             : &mips_indirect_branch_arm)) >> 2);
        mips_emit_nop();
        platform_cache_sync(entry, translation_ptr);
      }
    }
    trentry->offset_arm   = 0;
    trentry->offset_thumb = 0;
  }

  tagp[off++] = 0;                       /* retire the start ... */
  while (off < lim && tagp[off] == CODE_TAG_BLOCK16)
    tagp[off++] = 0;                     /* ... and its instruction run */

  flush_ram_partial++;
#endif  /* v1 */
}
#endif

#ifdef SMC_GATES
/* Split future blocks at the self-modified address, so each rebuild is a small
 * block instead of the whole routine.  Hoisted OUT of the partial-invalidation
 * path so the two can be tested independently: gates alone change block
 * boundaries (and therefore when timers/DMA get serviced), which is the
 * remaining suspect for Unbound's mangled audio now that stale jumps are
 * ruled out. */
/* WHICH ADDRESSES GET A GATE.
 *
 * A gate is not free.  It ends a block with an indirect branch, so every
 * pass through it is a dispatcher lookup; its only benefit is that a write
 * there retires a small block instead of a large one.  Measured per gate
 * (SMC hits vs lookups at that PC), two rules came out of it:
 *
 *  1. ONE GATE PER PATCHED REGION.  A self-modifying routine patches several
 *     words a few bytes apart -- the M4A sound mixer rewrites 4 words within
 *     56 bytes, in two copies of its loop 152 bytes apart.  The first gate
 *     already makes every later write in the region retire a short block;
 *     further gates there saved no translation at all and each added ~25k
 *     lookups a second, because they sit in the mixer's inner loop.  So a
 *     write within SMC_GATE_CLUSTER bytes after an existing gate counts as a
 *     hit on that gate.  128 keeps the mixer's two loop copies apart.
 *
 *  2. REPLACE GATES THAT HAVE GONE QUIET.  The 8 slots fill with whatever is
 *     written first.  Pokemon Heart & Soul spends all of them at boot on
 *     stack and copy writes that never recur, so its music engine never got
 *     one: 457 KB/s re-translated, and a PSP-1000 dropped to 37 fps whenever
 *     music played.  Once the table is full, a gate not hit for
 *     SMC_GATE_IDLE_FRAMES is replaced.  Gates from the game table
 *     (gba_over.h) carry no stamp and are never replaced.
 *
 * Hardware A/B, Heart & Soul on a PSP-1000 with music on: 37-60 fps -> a
 * locked 60; re-translation 457 -> 48 KB/s, full flushes 8.0 -> 1.7/s.
 * PPSSPP, Unbound: lookups -49%, translation unchanged, core time -10%.
 * Unbound never fills the table, so rule 2 never fires there. */
/* Overridable from the root make as CLUSTER_BYTES=N.  Sized to the GAME's
 * layout, not picked for roundness: H&S's M4A mixer patches two loop copies
 * 152 bytes apart, so a window under that gates each copy separately while
 * anything over it merges them and leaves the second ungated.  64 was too
 * small (slots wasted inside one region: 105k dispatcher lookups vs 59k). */
#ifndef SMC_GATE_CLUSTER
#define SMC_GATE_CLUSTER      128
#endif
#define SMC_GATE_IDLE_FRAMES  60

/* frame_counter + 1 at the gate's last hit; 0 = loaded from the game table */
static u32 smc_gate_last_hit[MAX_TRANSLATION_GATES];
#if defined(SMC_GATES) && !defined(SMC_GATES_SIMPLE) && !defined(SMC_GATES_CLUSTER)
static u32 smc_gate_prev_now;   /* detects savestate clock rewind */
#endif

#ifdef SMC_GATES_RANKED
static void smc_cand_forget(void);   /* defined with the candidate table below */
#endif

/* Clear ROM-specific gate learning after a new cartridge is loaded.
 *
 * Ranked candidates contain addresses, write counts, and the last value seen
 * at each address.  Reusing those observations across ROMs could let one
 * game's evidence promote a gate in another game.  This function is called
 * from gba_memory.c after the new cartridge's fixed gate table is populated.
 * It is intentionally NOT called by dynarec reset or cache-flush paths:
 * clearing candidates during a same-ROM reset or savestate load discarded
 * useful learning and caused a measured performance loss.  See the withdrawn
 * reset-boundary experiment below (around flush_dynarec_caches). */
void smc_gates_reset(void)
{
  memset(smc_gate_last_hit, 0, sizeof(smc_gate_last_hit));
#if defined(SMC_GATES) && !defined(SMC_GATES_SIMPLE) && !defined(SMC_GATES_CLUSTER)
  /* Savestate-rewind re-anchor: a stale stamp against a fresh frame_counter is
   * the underflow that made eviction fire on every write. */
  smc_gate_prev_now = 0;
#endif
#ifdef SMC_GATES_RANKED
  smc_cand_forget();
#endif
  SMC_GATE_MAP_REBUILD();
#ifdef ENTRY_GATES
  /* Same rule as the SMC gates (gbalink_core.c lk_cold_start): entry gates
   * move block boundaries, so a new cartridge and a link session's cold
   * start both begin with none. */
  entry_gates_reset();
#endif
}

/* SMC_GATES_CODED: only gate an address that is ALREADY the start of a
 * translated block.
 *
 * Gates are placed at smc_last_write_addr -- a DATA write address -- but a
 * gate is then used as a CODE entry: it forces blocks to end there, so the
 * next block STARTS there.  Nothing guarantees a write address is an
 * instruction boundary, and mid-copy it is not even finished code.  Scanning
 * from such an address yields nonsense: one PPSSPP battle logged 223 bad
 * branch targets (into OAM/VRAM/SRAM) and every one came from the block at
 * the gated address 0x03001404.  Most are never executed; when one is, the
 * dispatcher jumps to it and the console dies.
 *
 * A VALID_TAG at the address means a block was translated starting exactly
 * there, which is proof it is a real instruction boundary.  Gating it still
 * pays: it stops OTHER blocks from spanning the address, which is the
 * overlap the one-slot-per-halfword tag map cannot represent. */
/* SMC_GATES_SNAP: gate the START OF THE BLOCK containing the write, not the
 * write address itself.
 *
 * Gates are harvested from smc_last_write_addr -- a DATA address -- but a
 * gate is consumed as a CODE entry: it forces blocks to end there, so the
 * next block STARTS there.  Nothing makes a data-write address an
 * instruction boundary, and mid-copy it is not finished code either.  That
 * is the whole crash: one battle logged 223 garbage branch targets, every
 * one from the block at the gated address 0x03001404.
 *
 * A VALID_TAG exists at an address ONLY because allocate_tag_* ran with that
 * exact pc, i.e. a block was translated starting there -- so it is a proven
 * instruction boundary, in the right mode.  Walk back over the interior
 * (CODE_TAG_BLOCK16) run to find it.
 *
 * This is what SMC_GATES_CODED should have been.  That one demanded the
 * write address ITSELF be a block start, which rejected 0x0300168c -- the
 * address behind 97.8% of all flushes, interior to its block -- and cost
 * 59.9 -> 46-58 fps.  Snapping keeps that gate, just anchored to the head of
 * its block, so scans still stop before the self-modifying region.
 *
 * Bonus: every write inside one block snaps to the same gate, so the table
 * stops churning through near-duplicates.  That is SMC_GATE_CLUSTER grouping
 * done by real block boundaries instead of a fixed byte window. */
/* SMC_GATES_SNAPF: snap FORWARD to the first proven instruction boundary at
 * or after the write address.
 *
 * A gate address has to satisfy TWO things, and SMC_GATES_SNAP only got one:
 *   (1) validity  -- it is used as a code entry, so it must be a real
 *                    instruction boundary, else the block scanned from it is
 *                    garbage (223 bad jumps, all from gated 0x03001404);
 *   (2) isolation -- it must be at/after the write, so the previous block
 *                    ENDS before the self-modifying region instead of
 *                    spanning it.  That is the entire speed mechanism.
 * SNAP walked BACKWARDS to the block head: valid, but the block starting at
 * that head still covers the SMC region, so isolation was lost -- measured
 * 1,428,000 flushes and 31-48 fps, against 116,000 and a locked 59.9 for
 * add-only.  Snapping forward keeps the anchor AND the isolation.
 *
 * Stride is 4, unconditionally: start+4k is a valid boundary for ARM (whose
 * instructions are 4 bytes) and for Thumb (2 bytes, so every even offset is
 * one), which sidesteps needing the block mode.  A Thumb block that starts on
 * a BL second half is safe -- translate_block_thumb inits opcode = 0, so
 * last_opcode is 0 on the first instruction and thumb_branch_target takes the
 * no_direct_branch path instead of computing a target from stale bits. */
#ifdef SMC_GATES_SNAPF
static u32 smc_gate_snapf(u32 gba_addr)
{
  u8 *base; u32 off, region, mask, k, delta;
  if (gba_addr >= 0x3000000) {
    base = iwram;           mask = 0x7FFF;  region = 0x3000000;
  } else {
    base = ewram + 0x40000; mask = 0x3FFFF; region = 0x2000000;
  }
  off = (gba_addr & mask) & ~1u;
  for (k = 0; k < 512; k++) {              /* find the enclosing block head */
    u16 t = *(u16 *)(base + off);
    if (VALID_TAG(t)) break;                /* proven instruction boundary */
    if (t != CODE_TAG_BLOCK16) return 0;    /* data -- nothing to gate */
    if (off < 2) return 0;
    off -= 2;
  }
  if (k == 512) return 0;                   /* gave up; do not guess */
  delta = ((gba_addr & mask) & ~1u) - off;  /* write, relative to the head */
  return region + off + ((delta + 3u) & ~3u);
}
#define SMC_GATE_PICK(a) smc_gate_snapf(a)
#elif defined(SMC_GATES_SNAP)

#define SMC_GATE_SNAP_MAX 512        /* halfword slots (1 KB) before giving up */
static u32 smc_gate_snap(u32 gba_addr)
{
  u8 *base; u32 off, region, k;
  if (gba_addr >= 0x3000000) {
    base = iwram;            off = gba_addr & 0x7FFF;  region = 0x3000000;
  } else {
    base = ewram + 0x40000;  off = gba_addr & 0x3FFFF; region = 0x2000000;
  }
  off &= ~1u;                          /* tags are one u16 per halfword */
  for (k = 0; k < SMC_GATE_SNAP_MAX; k++) {
    u16 t = *(u16 *)(base + off);
    if (VALID_TAG(t))            return region + off;  /* proven block start */
    if (t != CODE_TAG_BLOCK16)   return 0;   /* data -- nothing to gate */
    if (off < 2)                 return 0;
    off -= 2;
  }
  return 0;                              /* run too long; do not guess */
}
#define SMC_GATE_PICK(a) smc_gate_snap(a)
#else
#define SMC_GATE_PICK(a) ((a) & ~3u)
#endif

#ifdef SMC_GATES_CODED
static int smc_gate_addr_is_block_start(u32 gba_addr)
{
  const u16 *tagp = (gba_addr >= 0x3000000)
    ? (const u16 *)(iwram + (gba_addr & 0x7FFF))
    : (const u16 *)(ewram + (gba_addr & 0x3FFFF) + 0x40000);
  u16 t = *tagp;
  return VALID_TAG(t);
}
#define SMC_GATE_REJECT(gpc) (!smc_gate_addr_is_block_start(gpc))
#else
#define SMC_GATE_REJECT(gpc) (0)
#endif

/* SMC_GATES_RANKED: promote an address to a gate only once it has proven
 * itself HOT.  Both shipped rules pick gates blind -- add-only takes the
 * first eight addresses it ever sees, eviction cycles round-robin -- and
 * neither asks how much a gate would actually buy.
 *
 * Measured on the H&S rival battle, over one 8000-flush window:
 *
 *   0300168c   7723 writes   real code, value CHANGES (62953 vs 120 same)
 *              a block starts here and runs 030016 8c..030017c4
 *              -> the gate that matters; this is 97.8% of all flushes
 *
 *   03001404     67 writes   DATA inside a code block, value IDEMPOTENT
 *              (66 same, 1 changed).  No block starts here; TWO overlapping
 *              blocks span it (030013e8..03001414 and 030013f8..03001414).
 *              Gating it forces a block to start ON THE DATA WORD, which
 *              then scans garbage -- 223 bad branch targets in one battle,
 *              and the crash when one of them is executed.
 *
 * The two differ by ~115x in hit count, so ranking separates them cleanly:
 * gate the hot one, never spend a slot on the cold one.  Add-only semantics
 * are kept -- once promoted a gate is never moved -- so the table cannot
 * churn onto a bad address later, which is what made eviction unsafe. */
#ifdef SMC_GATES_RANKED
#ifndef SMC_GATE_RATIO
#define SMC_GATE_RATIO 4            /* within 1/4 of the hottest */
#endif
#define SMC_GATE_MIN_SAMPLE 64     /* writes before judging an address */
/* WITHDRAWN: A STALENESS RULE ON THE CANDIDATE ROWS.
 *
 * A gap over ~60 frames restarted a row's statistics, the reasoning being that
 * an address hot in one role (a boot copy destination, the previous
 * soundtrack's mixer body) should not promote on one write when the game later
 * uses it in another.
 *
 * REMOVED after a hardware session on 2026-09-18 showed degraded performance.
 * The rule and the thing it gates are the same order of magnitude: earning a
 * gate needs SMC_GATE_MIN_SAMPLE writes AT ONE ADDRESS, and if that takes
 * longer than the window the row restarts forever and the gate is NEVER
 * earned -- which is the documented 457 KB/s re-translation, 37 fps regime.
 * I never measured writes-per-frame at a single address before choosing 60,
 * so the window may well have been inside the accumulation time.
 *
 * It was also the only change on this branch with no demonstrated defect
 * behind it -- unlike the cross-ROM leak, the role-change case was a
 * hypothesis.  And it is defence in depth rather than the guard: with the
 * containment fix, a wrongly promoted gate is no longer fatal, it is a
 * dispatcher lookup.  That is what makes this safe to drop.
 *
 * If it is ever wanted back, the window has to be derived from measured
 * writes-per-frame at the gate address, with a wide margin -- not chosen.
 *
 * An absolute floor on `chg` was tried first and was worse than useless: at
 * SMC_GATE_MIN_SAMPLE 64 a floor of 32 is exactly what `chg * 2 >= hits`
 * already requires. */
#define SMC_GATE_CAND 32            /* candidates tracked before promotion */
static u32 smc_cand_addr[SMC_GATE_CAND];
static u32 smc_cand_hits[SMC_GATE_CAND];
static u32 smc_cand_used;

/* Returns 1 when this address has earned a gate. */
static u32 smc_cand_val[SMC_GATE_CAND];   /* last value seen at the address */
static u32 smc_cand_chg[SMC_GATE_CAND];   /* times it actually CHANGED */

/* Gate only addresses whose writes genuinely MODIFY memory.
 *
 * Frequency was the wrong discriminator and failed twice: an absolute
 * threshold is outgrown by any cold address (crash b2c8), and a ratio to the
 * hottest candidate silently degenerates into one, because a promoted gate
 * stops counting and the max freezes (crash b3c8).  Counting only ever
 * delays the bad promotion.
 *
 * The real property is structural and measured:
 *     0300168c   120 same / 62953 changed  -> code being patched. SAFE, and
 *                a block legitimately starts here once gated.
 *     03001404    66 same /     1 changed  -> a constant being re-stored.
 *                DATA inside a code block, spanned by two overlapping
 *                blocks, no block starts here.  Gating it puts a block on a
 *                data word, which scans garbage and crashes.
 *
 * An idempotent store did not modify anything, so the address is not
 * self-modifying code in any useful sense -- it is data, and data must never
 * become a code entry point.  1 vs 62953 is a structural gap, not a tuned
 * constant.  Still add-only: promotion is permanent. */
static u32 *smc_gba_ptr(u32 addr)
{
  return (addr >= 0x3000000)
    ? (u32 *)(iwram + 0x8000 + (addr & 0x7FFF))
    : (u32 *)(ewram + (addr & 0x3FFFF));
}

/* A savestate restores guest RAM but intentionally preserves the ranked
 * candidate hit/change counts: discarding them costs thousands of frames of
 * mixer learning.  Rebase only the remembered words so the first write after
 * load is compared with the restored memory, not the pre-load timeline. */
void smc_gates_refresh_values(void)
{
  u32 k;
  for (k = 0; k < smc_cand_used; k++)
    smc_cand_val[k] = *smc_gba_ptr(smc_cand_addr[k]);
}

static int smc_gate_earned(u32 gpc)
{
  u32 k, coldest = 0, cur = *smc_gba_ptr(gpc);
  for (k = 0; k < smc_cand_used; k++)
    if (smc_cand_addr[k] == gpc) {
      smc_cand_hits[k]++;
      if (cur != smc_cand_val[k]) smc_cand_chg[k]++;
      smc_cand_val[k] = cur;
      /* enough evidence, and the writes really do rewrite the bytes */
      return smc_cand_hits[k] >= SMC_GATE_MIN_SAMPLE &&
             smc_cand_chg[k] * 2 >= smc_cand_hits[k];
    }
  if (smc_cand_used >= SMC_GATE_CAND) {
    for (k = 1; k < SMC_GATE_CAND; k++)
      if (smc_cand_hits[k] < smc_cand_hits[coldest]) coldest = k;
  } else coldest = smc_cand_used++;
  smc_cand_addr[coldest] = gpc;
  smc_cand_hits[coldest] = 1;
  smc_cand_chg[coldest]  = 0;
  smc_cand_val[coldest]  = cur;
  return 0;
}
static void smc_cand_forget(void)
{
  memset(smc_cand_addr, 0, sizeof(smc_cand_addr));
  memset(smc_cand_hits, 0, sizeof(smc_cand_hits));
  memset(smc_cand_val,  0, sizeof(smc_cand_val));
  memset(smc_cand_chg,  0, sizeof(smc_cand_chg));
  smc_cand_used = 0;
}

#define SMC_GATE_EARNED(gpc) smc_gate_earned(gpc)
#else
#define SMC_GATE_EARNED(gpc) (1)
void smc_gates_refresh_values(void) {}
#endif

#ifdef SMC_GATES_CLUSTER
/* Add-only, PLUS 2.0.2's cluster grouping -- and deliberately WITHOUT its idle
 * eviction, which is the part that crashed Heart & Soul.
 *
 * 2.0.2's rule did two separable things.  Clustering declines to spend a slot
 * on a write within SMC_GATE_CLUSTER bytes of an existing gate, because extra
 * gates inside one patched region save no translation and cost a dispatcher
 * lookup on every pass (measured: lookups 196k -> 59k).  Eviction reassigns a
 * quiet gate's ADDRESS, which is what let already-translated blocks disagree
 * with the table.  Only the second one moves a gate, so clustering can be kept
 * and eviction dropped.  Once a gate is placed here it is never moved.  */
static void smc_add_gate(u32 gba_addr)
{
  u32 gpc = SMC_GATE_PICK(gba_addr), g;
#if defined(SMC_GATES_SNAP) || defined(SMC_GATES_SNAPF)
  if (!gpc) return;   /* no proven code entry for this write */
#endif
  if (SMC_GATE_REJECT(gpc)) return;   /* not a proven code entry */

  for (g = 0; g < translation_gate_targets; g++)
    if (translation_gate_target_pc[g] == gpc)
      return;                       /* already gated */

  for (g = 0; g < translation_gate_targets; g++)
  {
    u32 gp = translation_gate_target_pc[g];
    if (gpc > gp && gpc - gp <= SMC_GATE_CLUSTER)
      return;                       /* same patched region -- covered already */
  }

  if (!SMC_GATE_EARNED(gpc)) return;   /* not hot enough yet */
  if (translation_gate_targets < MAX_TRANSLATION_GATES) {
    translation_gate_target_pc[translation_gate_targets++] = gpc;
    SMC_GATE_MAP_ADD(gpc);
  }
  /* Table full: leave every existing gate exactly where it is. */
}
#elif defined(SMC_GATES_SIMPLE)
/* The 2.0.1 gate rule: ADD ONLY.  An address either already has a gate or
 * takes a free slot; once written, a gate's address is NEVER changed.
 *
 * 2.0.2 replaced this with cluster-128 + idle eviction, which measured better
 * in PPSSPP.  But eviction means the gate table MUTATES while blocks compiled
 * against the old layout are still live, and gpSP's tag map holds one slot per
 * halfword — it cannot represent the overlapping blocks that creates.  On
 * 2026-09-12 a stock build (no gates at all) survived a full rival battle and
 * four Growls at the highest flush rate we have ever measured (~1900/s), while
 * every gated build died.  That puts the gate rule itself under suspicion, and
 * this is the variable to eliminate first: Heart & Soul has never run on the
 * simple rule, because it did not boot at all before 2.0.2.
 *
 * There is also a concrete defect in the evicting version: `now` derives from
 * frame_counter, which savestates restore, while smc_gate_last_hit[] does not.
 * Loading a state with a lower frame count underflows the idle comparison to
 * ~4.29e9, so every gate reads as infinitely idle and churns constantly. */
static void smc_add_gate(u32 gba_addr)
{
  u32 gpc = SMC_GATE_PICK(gba_addr), g;
#if defined(SMC_GATES_SNAP) || defined(SMC_GATES_SNAPF)
  if (!gpc) return;   /* no proven code entry for this write */
#endif
  if (SMC_GATE_REJECT(gpc)) return;   /* not a proven code entry */

  for (g = 0; g < translation_gate_targets; g++)
    if (translation_gate_target_pc[g] == gpc)
      return;                       /* already gated — nothing to do */

  if (!SMC_GATE_EARNED(gpc)) return;   /* not hot enough yet */
  if (translation_gate_targets < MAX_TRANSLATION_GATES) {
    translation_gate_target_pc[translation_gate_targets++] = gpc;
    SMC_GATE_MAP_ADD(gpc);
  }
  /* Table full: leave every existing gate exactly where it is. */
}
#else
static void smc_add_gate(u32 gba_addr)
{
  u32 gpc = SMC_GATE_PICK(gba_addr), now = frame_counter + 1, g, victim;
#if defined(SMC_GATES_SNAP) || defined(SMC_GATES_SNAPF)
  if (!gpc) return;   /* no proven code entry for this write */
#endif

  /* frame_counter is RESTORED by savestates (main.c "frame-count") but
   * smc_gate_last_hit[] is not, so loading a state made earlier drags `now`
   * backwards while the hit stamps stay large.  The idle test below is an
   * unsigned subtraction, so it then underflows to ~4.29e9 -- always >=
   * SMC_GATE_IDLE_FRAMES -- and eviction fires on EVERY smc write instead of
   * on genuinely idle gates.  At ~11k smc writes a battle that churns the
   * table thousands of times, and every fresh address is another chance to
   * gate something that is not an instruction boundary.  Measured: 223 bad
   * jumps and a crash in battle 1, every run.  Re-anchor on a backwards
   * jump so eviction stays what it was meant to be. */
  if (now < smc_gate_prev_now)
    for (g = 0; g < MAX_TRANSLATION_GATES; g++)
      if (smc_gate_last_hit[g])
        smc_gate_last_hit[g] = now;
  smc_gate_prev_now = now;

  if (SMC_GATE_REJECT(gpc)) return;   /* not a proven code entry */

  for (g = 0; g < translation_gate_targets; g++)
    if (translation_gate_target_pc[g] == gpc)
    {
      if (smc_gate_last_hit[g])
        smc_gate_last_hit[g] = now;
      return;
    }

  for (g = 0; g < translation_gate_targets; g++)
  {
    u32 gp = translation_gate_target_pc[g];
    if (gpc > gp && gpc - gp <= SMC_GATE_CLUSTER)
    {
      if (smc_gate_last_hit[g])
        smc_gate_last_hit[g] = now;
      return;
    }
  }

  if (!SMC_GATE_EARNED(gpc)) return;   /* not hot enough yet */
  if (translation_gate_targets < MAX_TRANSLATION_GATES)
  {
    smc_gate_last_hit[translation_gate_targets] = now;
    translation_gate_target_pc[translation_gate_targets++] = gpc;
    SMC_GATE_MAP_ADD(gpc);
    return;
  }

  victim = MAX_TRANSLATION_GATES;
  for (g = 0; g < translation_gate_targets; g++)
    if (smc_gate_last_hit[g] &&
        (victim == MAX_TRANSLATION_GATES ||
         smc_gate_last_hit[g] < smc_gate_last_hit[victim]))
      victim = g;
  if (victim < MAX_TRANSLATION_GATES &&
      now - smc_gate_last_hit[victim] >= SMC_GATE_IDLE_FRAMES)
  {
    translation_gate_target_pc[victim] = gpc;
    smc_gate_last_hit[victim] = now;
    SMC_GATE_MAP_REBUILD();
  }
}
#endif  /* SMC_GATES_SIMPLE */
#else
/* No gate machinery (every non-PSP build): savestate.c still calls this.
 * (Ported from claude/gba-link-bench: the host core did not link.) */
void smc_gates_refresh_values(void) {}
#endif

#ifdef SMC_PARTIAL_SAFE
/* Describe the complete write that led to the SMC trap. ARM STM emits
 * unchecked stores for every word except the highest address.
 * A non-writeback STM is still safe to retire selectively once we decode the
 * register count and cover that full range. Advancing copies retain the full
 * flush: an earlier iteration can have written code without its final word
 * landing on a tag, and the later full flush is what makes that sequence safe.
 * Thumb block stores always write back, so they follow the same fallback. */
/* WITHDRAWN: HARDENING OF THIS FINGERPRINT.
 *
 * The predicate below is narrow but not sound: an ARM STMIA lr,{r0,r1} whose
 * highest written word sits 0x3c bytes past the writer is a 32-bit opcode match
 * plus an offset, and nothing in it is specific to a sound engine.  I added
 * three requirements -- writer and target both in IWRAM, one latched writer pc,
 * and N repetitions before activating -- on the reasoning that all three are
 * structurally true of M4A's SoundMainRAM.
 *
 * REMOVED after a hardware session on 2026-09-18 showed degraded performance.
 * This function is the gate on selective invalidation, so any extra condition
 * that turns out not to hold for the ROM in hand costs the FULL FLUSH on every
 * mixer write -- which is a large, load-dependent slowdown and exactly what was
 * reported.  I had not verified on hardware that Unbound's writer satisfies the
 * IWRAM assumption, and a regression hunt is the wrong moment to be carrying an
 * unverified extra condition on the hot path.
 *
 * The risk it was addressing remains real but theoretical: a false match hands
 * a game selective retirement on a store whose earlier words bypassed the SMC
 * check.  Re-introducing it needs the writer pc and its region CONFIRMED from a
 * diagnostic build on hardware first -- ms0:/smchisto.txt reports storing pcs.
 *
 * Anything uncertain keeps the established full flush, which is the whole
 * point: this function's job is to say yes to one known routine, not to
 * classify stores in general. */
#ifdef SMC_WRITER_PROBE
/* DIAGNOSTIC ONLY, and in no build profile.  Record the distinct writer shapes
 * this function sees, so the fingerprint can be extended from measurement rather
 * than from a source comment.  Writes once, when the table first fills or at the
 * sample cap, then goes quiet -- this runs on the emulation thread and must not
 * turn into per-write file I/O. */
#define SWP_MAX 24
static u32 swp_pc[SWP_MAX], swp_addr[SWP_MAX], swp_op[SWP_MAX];
static u32 swp_hits[SWP_MAX], swp_used, swp_dumped, swp_seen;

static void swp_note(u32 pc, u32 addr, u32 op, int admitted)
{
  u32 i;
  FILE *f;
  swp_seen++;
  for (i = 0; i < swp_used; i++)
    if (swp_pc[i] == pc && swp_op[i] == op &&
        (swp_addr[i] - swp_pc[i]) == (addr - pc)) {
      swp_hits[i]++;
      goto maybe_dump;
    }
  if (swp_used < SWP_MAX) {
    i = swp_used++;
    swp_pc[i] = pc; swp_addr[i] = addr; swp_op[i] = op; swp_hits[i] = 1;
    /* `admitted` is folded into the opcode slot's sign bit-free companion via
     * hits; the dump prints the decode, which makes admission obvious. */
    (void)admitted;
  }
maybe_dump:
  if (swp_dumped || (swp_used < SWP_MAX && swp_seen < 20000))
    return;
  swp_dumped = 1;
  f = fopen("ms0:/PSP/GAME/GBADHOC-PERF/log/writer.txt", "w");
  if (!f)
    return;
  fprintf(f, "SMC writer shapes seen by smc_writer_safe_range\n");
  fprintf(f, "total traps=%u distinct=%u\n\n", (unsigned)swp_seen,
          (unsigned)swp_used);
  fprintf(f, "  writer_pc  target    delta  opcode    rlist base wb up pre  hits\n");
  for (i = 0; i < swp_used; i++) {
    u32 op = swp_op[i];
    fprintf(f,
      "  %08x   %08x  %5x  %08x  %04x  r%-3u %u  %u  %u   %u\n",
      (unsigned)swp_pc[i], (unsigned)swp_addr[i],
      (unsigned)(swp_addr[i] - swp_pc[i]), (unsigned)op,
      (unsigned)(op & 0xFFFF), (unsigned)((op >> 16) & 0xF),
      (unsigned)((op >> 21) & 1), (unsigned)((op >> 23) & 1),
      (unsigned)((op >> 24) & 1), (unsigned)swp_hits[i]);
  }
  fprintf(f, "\nUnbound admits: rlist=0003 base=r14 wb=0 up=1 pre=0 delta=3c\n");
  fclose(f);
}
#endif

/* How far past its own pc an M4A mixer patch store may reach and still be
 * recognised.  Measured maximum on Heart & Soul is 0x148; Unbound's is 0x3c. */
#define SMC_MIXER_PATCH_SPAN 0x200

static int smc_writer_safe_range(u32 *low, u32 *high)
{
  u32 pc = GBA_PC(reg[REG_PC]);
  u32 addr = smc_last_write_addr;
  u32 op;
  u8 *blk;

#ifdef SMC_PARTIAL_SAFE_CONTROL
  (void)low;
  (void)high;
  return 0;
#endif

  /* The first correctness oracle proved that selectively retiring arbitrary
   * single stores is still too broad for Heart & Soul. Only admit the exact
   * class needed by Unbound; all Thumb and non-STM writes keep full flushes. */
  if (reg[REG_CPSR] & 0x20)
    return 0;

  pc -= 4;
  blk = memory_map_read[pc >> 15];
  if (!blk)
    blk = load_gamepak_page((pc >> 15) & 0x3FF);
  op = readaddress32(blk, pc & 0x7FFF);
#ifdef SMC_WRITER_PROBE
  if ((op & 0x0E000000) == 0x08000000)
    swp_note(pc, addr, op, 0);
#endif
  if ((op & 0x0E000000) == 0x08000000) {
    u32 list, count = 0;
    /* Loads cannot raise this store trap; treat an inconsistent decode as a
     * reason to use the established full flush. */
    if ((op & 0x00100000) || (op & 0x00200000))
      return 0;
    /* Admit M4A's SoundMainRAM patch stores: a non-writeback ARM STMIA through
     * LR into the nearby generated mixer body.
     *
     * This used to require the checked word to sit EXACTLY 0x3c bytes past the
     * writer, which is CFRU's (Unbound's) layout, and to be exactly {r0,r1}.
     * Heart & Soul runs the same routine family elsewhere and therefore kept the
     * coarse path on every mixer write.  Measured with SMC_WRITER_PROBE on
     * heart_soul_heavy, 2815 traps: FOUR writer sites across SIXTEEN deltas
     * (0x48..0x148), two storing two words and two storing four, the dominant
     * one matching CFRU's shape on every field except the delta and accounting
     * for 66% of traps.
     *
     * The delta was never a correctness condition.  The range returned below is
     * derived from the decoded register count and covers every word the store
     * writes, which is precisely the hazard a wider match is feared to expose --
     * see the note above this function.  For STMIA with U=1 and P=0 the trapping
     * address is the highest word, which is what makes that subtraction right for
     * any count.  So the exact offset was conservatism: one known routine rather
     * than one known routine FAMILY.
     *
     * WRITEBACK (bit 21) IS NOW CHECKED, and that is not cosmetic.  The old
     * condition never tested it because the exact delta already excluded every
     * writeback store it could have met; with a range that accident is gone.  The
     * safety argument holds only for non-writeback stores, because an advancing
     * copy can write code whose final word never lands on a tag.  The probe found
     * exactly those -- base r0, list 07f8, W set -- copying into the stack, and
     * they must keep the full flush.
     *
     * The delta stays bounded: a self-patching mixer writes near itself, and a
     * store reaching far past its own pc is a different shape.  That bound is
     * identity conservatism, not correctness, but it limits what a false match
     * could reach. */
    if (((op >> 16) & 0xF) != REG_LR ||
        (op & 0x01000000) || !(op & 0x00800000) || (op & 0x00400000) ||
        (op & 0x00200000) ||                 /* W: writeback must be clear */
        addr <= pc || addr - pc > SMC_MIXER_PATCH_SPAN)
      return 0;
    list = op & 0xFFFF;
    while (list) {
      count += list & 1;
      list >>= 1;
    }
    if (!count)
      return 0;
    *low = addr - (count - 1) * 4;
    *high = addr + 4;
    return 1;
  }
  return 0;
}

#ifdef SMC_PARTIAL_SAFE_FRAMEFULL
static u32 smc_partial_last_full_frame = ~0u;
#endif

#ifdef SMC_GATES
/* The ordinary gate is harvested from smc_last_write_addr, which is the
 * highest word written by an ARM STM.  SoundMainRAM's checked store writes
 * two words, so placing the boundary there still lets a translated block
 * span the first modified instruction.  The exact writer decoder above gives
 * us the complete range; for that proven layout, anchor the gate at the first
 * word instead.
 *
 * Keep the established high-word gate as well.  It is part of the existing
 * block/timing layout; the deterministic audio oracle detects removing it
 * even when both reference video frames remain identical.  The caller still
 * performs a full RAM-cache flush immediately after adding this one-time
 * boundary, so no block translated without it survives. */
static int smc_partial_install_range_gate(u32 low, u32 high)
{
  u32 i, found_high = 0, found_low = 0;
  int changed = 0;

  low &= ~3u;
  high = (high - 4) & ~3u;

  for (i = 0; i < translation_gate_targets; i++) {
    found_high |= translation_gate_target_pc[i] == high;
    found_low  |= translation_gate_target_pc[i] == low;
  }

  /* Preserve the original checked-word boundary first, then add the range
   * start.  Installing both in one event lets the mandatory full flush below
   * establish a single, deterministic block layout. */
  if (!found_high && translation_gate_targets < MAX_TRANSLATION_GATES) {
    translation_gate_target_pc[translation_gate_targets++] = high;
    SMC_GATE_MAP_ADD(high);
    changed = 1;
  }
#ifdef GATE_HIGH_ONLY
  found_low = 1;   /* DIAGNOSTIC: one-gate layout (checked word only) */
#endif
  if (!found_low && translation_gate_targets < MAX_TRANSLATION_GATES) {
    translation_gate_target_pc[translation_gate_targets++] = low;
    SMC_GATE_MAP_ADD(low);
    changed = 1;
  }

  return changed;
}
#endif

#elif defined(SMC_PARTIAL)
/* Was the store that raised this SMC a BLOCK COPY -- a multi-word store
 * that advances its base register through memory?
 *
 * Partial invalidation assumes every write into translated code is
 * reported.  Block stores break that: every word but the last goes through
 * execute_aligned_store32, which has no SMC check, and only the final word
 * reaches execute_store_u32.  A copy loop therefore overwrites code in
 * chunks, and a chunk whose final word lands on data is never reported at
 * all.  Upstream's full flush hides this -- any later event in the same copy
 * wipes everything -- but retiring single blocks leaves the unreported
 * chunks running their old translations.
 *
 * Pokemon Heart & Soul copies a routine into IWRAM with STMIA r0!, {r3-r10}.
 * SMC_GATES splits the routine at the reported addresses, so the unreported
 * words sit in blocks that are never retired; the routine runs a mix of new
 * and old code, computes a garbage length and fills the whole address space
 * (a white screen for ~12 s, then corrupted memory).  Either flag alone
 * boots the game.
 *
 * A copy loop moves its base (ARM STM with writeback, Thumb STMIA/PUSH);
 * those get the full flush, exactly as before partial invalidation existed.
 * An in-place patch does not -- Unbound's sound driver rewrites its own code
 * with STMIA lr, {r0,r1} -- and keeps the fast path unchanged.
 *
 * reg[REG_PC] was set by the smc_write stub from the store emitter's reg_a2:
 * the writer's PC + 4 (ARM) or + 2 (Thumb), for single and block stores
 * alike.  The opcode is fetched the way the translator fetches it. */
/* Did the instruction that triggered this SMC check write a whole register
 * list?  If so its earlier words bypassed the check entirely (see below), so
 * the partial flush is not safe and the caller must wipe the RAM cache. */
static int smc_writer_is_block_copy(void)
{
  u32 pc = reg[REG_PC];
  u32 op;
  u8 *blk;

  if (reg[REG_CPSR] & 0x20)
  {
    pc -= 2;
    blk = memory_map_read[pc >> 15];
    if (!blk)
      blk = load_gamepak_page((pc >> 15) & 0x3FF);
    op = readaddress16(blk, pc & 0x7FFF);
    return (op & 0xF800) == 0xC000 ||    /* STMIA rb!, {rlist} */
           (op & 0xFE00) == 0xB400;      /* PUSH {rlist[, lr]} */
  }

  pc -= 4;
  blk = memory_map_read[pc >> 15];
  if (!blk)
    blk = load_gamepak_page((pc >> 15) & 0x3FF);
  op = readaddress32(blk, pc & 0x7FFF);
  /* ANY ARM block store, writeback or not.
   *
   * 2.0.2 tested for writeback (W=1, mask 0x0E300000 / 0x08200000) because
   * the Heart & Soul boot hang was a register-list copy loop that used it.
   * That was too narrow and shipped the same bug in a second form: EVERY
   * non-final word of an ARM STM is emitted as execute_aligned_store32
   * (mips_emit.h arm_block_memory_store), which carries no SMC check at all,
   * regardless of writeback.  Only the final word reaches execute_store_u32
   * and lands here.  So `STMIA r0, {r1-r8}` over code answered "not a block
   * copy", took the partial flush around the last word alone, and left the
   * earlier words' stale translations live — executing freed code, which on
   * hardware is an unhandled exception and an instant power-off.
   *
   * Bits 27-25 == 100 selects block data transfer; L (bit 20) == 0 selects
   * store.  P/U/S/W are all irrelevant to whether the copy skipped the check.
   * Over-detecting only costs a full flush instead of a partial one, which is
   * slower but never wrong; under-detecting corrupts the cache. */
  return (op & 0x0E100000) == 0x08000000; /* any ARM STM, any cond */
}
#endif

/* THE OPTIMISATION THAT LOOKS OBVIOUS HERE AND IS WRONG.
 *
 * Full-flushing on every block copy costs real speed: battle entry and saving
 * in Heart & Soul hammer IWRAM, so the flushes land in bursts and the frame
 * pacer visibly over-corrects afterwards (59 -> 65 fps, the player character
 * speeds up, then it settles).  The tempting fix is that only the words THIS
 * copy wrote can hold stale translations, and the opcode names exactly how
 * many there were -- so retire just [last - (n-1)*4, last] and leave the rest
 * of the cache alone.  The geometry is right: both drivers in mips_emit.h
 * walk the register list ascending and mark the HIGHEST set register as the
 * final store, the only one that reaches execute_store_u32, so the address
 * recorded in smc_last_write_addr is the top of the copy.
 *
 * Implementing it as a LOOP over flush_translation_cache_ram_block() does not
 * work, and was tried on hardware 2026-09-11: Heart & Soul went back to a
 * white screen on boot, the exact pre-2.0.2 symptom.  That routine ZEROES the
 * block's tag run as its last act, so the first call blinds every later one --
 * they read tag 0, conclude "no code here", return early, and leave live
 * blocks that still cover the range holding stale translations.  This is the
 * v1/v4 failure already in the SMC notes ("retiring punches holes in runs
 * other blocks depend on"), rediscovered by not reading them.
 *
 * A range retire has to be ONE pass: walk back once from the low end, retire
 * through the high end, clear tags once at the finish.  Until that exists,
 * flush everything -- the speed is worth nothing if the game does not boot. */

#ifdef SMC_WRITE_HISTO
/* Where do the SMC flushes actually COME from?  A battle measured 10122 of
 * them and six of eight gate slots sat near sp, which looked like stack
 * traffic -- but clamping the scan at sp changed nothing, so the guess was
 * wrong.  Bucket both the WRITE address and the PC of the storing
 * instruction (mips_stub.S smc_write stores it to REG_PC before calling in)
 * so the next change is aimed at measured hot spots instead of a hunch. */
/* Word-granular view of the hot region.  256B buckets cannot tell "copies a
 * routine" from "updates one data word that happens to sit inside a block
 * scan_block tagged as code" -- and those want opposite fixes. */
/* WHICH block scan covers the hot data word?  The SMC check fires on any
 * non-zero tag, including the interior CODE_TAG_BLOCK16 that scan_block
 * writes for every address it scans -- so 0x0300168c need not be a block
 * START to cause flushes, it only has to fall inside some block's scanned
 * range.  Record the distinct blocks whose [start,end) spans it. */
#define SMC_COVER_ADDR 0x3001404u
#define SMC_COVER_MAX 24
static u32 smc_cov_s[SMC_COVER_MAX], smc_cov_e[SMC_COVER_MAX];
static u32 smc_cov_r[SMC_COVER_MAX], smc_cov_n[SMC_COVER_MAX];
static u32 smc_cov_used;
/* Does the hot word actually CHANGE?  SMC_SKIP_SAME (skip the flush when the
 * store writes an identical value) white-screened H&S, but its premise was
 * never tested on this game.  If the value is the same every time, all these
 * flushes are unnecessary and fixing that filter recovers everything; if it
 * genuinely changes, the whole avenue is dead.  The store has already landed
 * by the time we get here, so compare against what we saw last flush. */
static u32 smc_val_prev, smc_val_seen, smc_val_same, smc_val_diff;
void smc_cover_note(u32 s, u32 e, u32 reason)
{
  u32 k;
  if (!(s <= SMC_COVER_ADDR && SMC_COVER_ADDR < e)) return;
  for (k = 0; k < smc_cov_used; k++)
    if (smc_cov_s[k] == s && smc_cov_e[k] == e) { smc_cov_n[k]++; return; }
  if (smc_cov_used >= SMC_COVER_MAX) return;
  smc_cov_s[smc_cov_used] = s; smc_cov_e[smc_cov_used] = e;
  smc_cov_r[smc_cov_used] = reason; smc_cov_n[smc_cov_used] = 1;
  smc_cov_used++;
}

#define SMC_FINE_BASE 0x3001400u
#define SMC_FINE_WORDS 256                 /* covers 0x3001400..0x30017ff */
static u32 smc_h_fine_w[SMC_FINE_WORDS];   /* write address */
static u32 smc_h_fine_p[SMC_FINE_WORDS];   /* storing pc */
static u32 smc_h_addr_iw[128], smc_h_addr_ew[1024];
static u32 smc_h_pc_iw[128], smc_h_pc_other;
static u32 smc_h_n;
static void smc_histo_note(u32 addr, u32 storepc)
{
  if (addr >= 0x3000000) smc_h_addr_iw[(addr & 0x7FFF) >> 8]++;
  else                   smc_h_addr_ew[(addr & 0x3FFFF) >> 8]++;
  if (storepc >= 0x3000000 && storepc < 0x3008000)
    smc_h_pc_iw[(storepc & 0x7FFF) >> 8]++;
  else smc_h_pc_other++;
  if (addr - SMC_FINE_BASE < SMC_FINE_WORDS * 4u)
    smc_h_fine_w[(addr - SMC_FINE_BASE) >> 2]++;
  if (storepc - SMC_FINE_BASE < SMC_FINE_WORDS * 4u)
    smc_h_fine_p[(storepc - SMC_FINE_BASE) >> 2]++;
  if (addr == SMC_COVER_ADDR) {
    u32 cur = *(u32 *)(iwram + 0x8000 + (SMC_COVER_ADDR & 0x7FFF));
    if (smc_val_seen && cur == smc_val_prev) smc_val_same++; else smc_val_diff++;
    smc_val_prev = cur; smc_val_seen = 1;
  }
  if (++smc_h_n % 4000) return;
  {
    FILE *f = fopen("ms0:/smchisto.txt", "w");
    unsigned k;
    if (!f) return;
    /* Every counter here is a u32, which is `unsigned long` on this ABI while
     * %u/%x name `unsigned int`.  Same width on a PSP, undefined anywhere else;
     * cast rather than switch to %lu, which would be wrong on a target where
     * u32 is `unsigned int`. */
    fprintf(f, "smc flushes: %u\n", (unsigned)smc_h_n);
    fprintf(f, "unmappable block exits contained: %u\n",
            (unsigned)badjump_contained);
    fprintf(f, "-- WRITE addr, IWRAM 256B buckets --\n");
    for (k = 0; k < 128; k++) if (smc_h_addr_iw[k])
      fprintf(f, "  %08x %u\n", 0x3000000 + (k << 8),
              (unsigned)smc_h_addr_iw[k]);
    fprintf(f, "-- WRITE addr, EWRAM 256B buckets --\n");
    for (k = 0; k < 1024; k++) if (smc_h_addr_ew[k])
      fprintf(f, "  %08x %u\n", 0x2000000 + (k << 8),
              (unsigned)smc_h_addr_ew[k]);
    fprintf(f, "-- STORING pc, IWRAM 256B buckets --\n");
    for (k = 0; k < 128; k++) if (smc_h_pc_iw[k])
      fprintf(f, "  %08x %u\n", 0x3000000 + (k << 8),
              (unsigned)smc_h_pc_iw[k]);
    fprintf(f, "  (storing pc outside IWRAM: %u)\n", (unsigned)smc_h_pc_other);
    fprintf(f, "-- hot word %08x: same=%u changed=%u --\n",
            (unsigned)SMC_COVER_ADDR, (unsigned)smc_val_same,
            (unsigned)smc_val_diff);
    fprintf(f, "-- blocks whose scan COVERS %08x --\n",
            (unsigned)SMC_COVER_ADDR);
    for (k = 0; k < smc_cov_used; k++)
      fprintf(f, "  %08x..%08x  reason=%u  seen=%u\n",
              (unsigned)smc_cov_s[k], (unsigned)smc_cov_e[k],
              (unsigned)smc_cov_r[k], (unsigned)smc_cov_n[k]);
    fprintf(f, "-- FINE 0x%08x.. : word  writes  storing-pc --\n",
            (unsigned)SMC_FINE_BASE);
    for (k = 0; k < SMC_FINE_WORDS; k++)
      if (smc_h_fine_w[k] || smc_h_fine_p[k])
        fprintf(f, "  %08x  w=%-8u pc=%u\n",
                (unsigned)(SMC_FINE_BASE + (k << 2)),
                (unsigned)smc_h_fine_w[k], (unsigned)smc_h_fine_p[k]);
    fclose(f);
  }
}
#define SMC_HISTO_NOTE(a, p) smc_histo_note((a), (p))
#else
#define SMC_HISTO_NOTE(a, p) do { } while (0)
#endif

void flush_translation_cache_ram_smc(void)
{
  DRPH_SCOPE(DRPH_FLUSH);
  JCTR(6);
#ifdef SMC_PARTIAL_SAFE
  u32 partial_low = 0, partial_high = 0;
  int range_safe = smc_writer_safe_range(&partial_low, &partial_high);
  int range_gate_changed = 0;
#ifdef GATE_ONLY_FULLFLUSH
  /* DIAGNOSTIC: install the endpoint gates but never activate partial
   * retirement -- every SMC event is a full RAM flush. */
  int activating = 0;
#else
  int activating = range_safe && !smc_partial_active;
#endif
#endif
  DRPROF_ZONE_ENTER(DRZ_FLUSH);
  flush_ram_smc++;
  SMC_HISTO_NOTE(smc_last_write_addr, reg[REG_PC]);
#ifdef UPDATE_TRACE_LO
  { void utrace_note(const char *, u32, u32);
    utrace_note("smc", reg[REG_PC], smc_last_write_addr); }
#endif
#ifdef SMC_GATES
#ifdef SMC_PARTIAL_SAFE
  if (range_safe)
    range_gate_changed = smc_partial_install_range_gate(partial_low,
                                                        partial_high);
  else
#endif
    smc_add_gate(smc_last_write_addr);
#endif
#ifdef SMC_PARTIAL_SAFE
  {
    if (activating) {
      /* ROM translations survive a RAM flush and may contain direct links
       * into RAM. Rebuild them once under the active indirect-link policy
       * before any selective retirement can occur. */
      smc_partial_active = 1;
      flush_translation_cache_rom();
    }
    /* The event that installs or moves the range-start gate gets a full
     * flush.  Subsequent events can retire selectively only after every live
     * block has therefore been scanned with that exact boundary. */
    int partial_ready = smc_partial_active && range_safe && !activating &&
                        !range_gate_changed &&
                        smc_partial_target_is_gated(partial_low & ~3u) &&
                        /* Retirement also requires the final written word to
                         * begin at its established block boundary.  If the
                         * gate table filled after low was learned but before
                         * this range's high endpoint was added, low alone is
                         * not enough to prove the block layout. */
                        smc_partial_target_is_gated((partial_high - 4) & ~3u);
#ifdef SMC_PARTIAL_SAFE_FRAMEFULL
    if (partial_ready && smc_partial_last_full_frame != frame_counter) {
      smc_partial_last_full_frame = frame_counter;
      flush_translation_cache_ram();
    } else
#endif
    if (partial_ready)
      flush_translation_cache_ram_range(partial_low, partial_high);
    else
      flush_translation_cache_ram();
  }
#elif defined(SMC_PARTIAL)
  if (smc_writer_is_block_copy())
    flush_translation_cache_ram();
  else
    flush_translation_cache_ram_block(smc_last_write_addr);
#else
  SMCR_CODE_WRITE_FLUSH('S');
#endif
  DRPROF_ZONE_LEAVE(DRZ_FLUSH);
}

/* Pure ARMv4T ALU instruction that cannot branch, write PC/CPSR, or touch memory. */
static inline int is_safe_prefetch_alu(u32 op)
{
  return ((op >> 26) & 3) == 0 &&
         (op & 0x02000090u) != 0x00000090u && /* no LDRH/STRH/LDRSB/LDRSH/SWP/MUL */
         (op & 0x01900000u) != 0x01000000u && /* no MRS/MSR/BX/misc */
         ((op >> 12) & 0xF) != 15;            /* no write to PC */
}

static inline u32 smc_ram_read32(u32 region, u32 off)
{
  return (region == 3)
    ? readaddress32(&iwram[0x8000], off)
    : readaddress32(ewram, off);
}

/* Flush the RAM translation cache after a code-modifying store.
 * Returns 1 when a single-transfer ARM store landed strictly inside the
 * ARM7TDMI's 3-stage pipeline prefetch window (next_pc or next_pc + 4 in ARM
 * mode), both the overwritten prefetched instruction (old_op) and any
 * intervening instruction are pure ALU ops, and they are followed immediately
 * by an unconditional BX Rm (Rm != PC), so executing the prefetched pipeline
 * instructions before exiting via block_lookup_address_dual is hardware-exact
 * and cannot hit stale branches or wiped RAM metadata. */
u32 function_cc smc_write_flush(u32 write_addr, u32 old_op)
{
  flush_translation_cache_ram_smc();
  if (!(reg[REG_CPSR] & 0x20) && is_safe_prefetch_alu(old_op))
  {
    u32 next_pc = reg[REG_PC];
    u32 region = next_pc >> 24;
    if ((region == 2 || region == 3) && (write_addr >> 24) == region)
    {
      u32 mask = (region == 3) ? 0x7FFCu : 0x3FFFCu;
      u32 next_off = next_pc & mask;
      u32 write_off = write_addr & mask;
      if (next_off >= 4)
      {
        u32 store_op = smc_ram_read32(region, next_off - 4);
        /* Reject STM (earlier words could have overwritten next_pc before trapping). */
        if ((store_op & 0x0E100000u) != 0x08000000u)
        {
          if (write_off == next_off && next_off + 4 <= mask)
          {
            u32 exit_op = smc_ram_read32(region, next_off + 4);
            if ((exit_op & 0xFFFFFFF0u) == 0xE12FFF10u && (exit_op & 0xFu) != 15u)
              return 1;
          }
          else if (next_off + 8 <= mask && write_off == next_off + 4)
          {
            u32 mid_op = smc_ram_read32(region, next_off);
            u32 exit_op = smc_ram_read32(region, next_off + 8);
            if (is_safe_prefetch_alu(mid_op) &&
                (exit_op & 0xFFFFFFF0u) == 0xE12FFF10u && (exit_op & 0xFu) != 15u)
              return 1;
          }
        }
      }
    }
  }
  return 0;
}

void flush_translation_cache_ram_dma(void)
{
  flush_ram_dma++;
  SMCR_CODE_WRITE_FLUSH('D');
}

void flush_translation_cache_rom(void)
{
  DRPH_SCOPE(DRPH_FLUSH);
  /* We flush the generated code except for everything below the watermark. */
  DRPROF_ZONE_ENTER(DRZ_FLUSH);
  flush_rom_total++;
  JCTR(5);
#ifdef JIT_CODE_DISCIPLINE
  /* The ROM zone's addresses are about to hold a new generation of code
   * (state load, ROM load, cheats, a full cache, SMC partial activation). */
  jit_code_owner_changed(JOWN_ROM_FLUSH);
#endif
  LZ_FLUSHED();
  ARM_MEM_PC_TRUNCATE_ROM(rom_cache_watermark);
  last_rom_translation_ptr = &rom_translation_cache[rom_cache_watermark];
  rom_translation_ptr      = &rom_translation_cache[rom_cache_watermark];

  memset(rom_branch_hash, 0, sizeof(rom_branch_hash));
#ifdef DISPATCH_CACHE
  dispatch_cache_clear();
#endif
  ADC_CLEAR();
#ifdef DRPROF_TWIN
  drprof_forget_rom(rom_translation_ptr);
#endif
  DRPROF_ZONE_LEAVE(DRZ_FLUSH);
}

#ifdef REWIND
/* Rewind measurement only (docs/REWIND.md): bytes of translated code in each
 * cache right now, so the frontend can say how much a restore made the
 * translator emit again. */
void gpsp_rewind_jit_used(u32 *rom, u32 *ram);
void gpsp_rewind_jit_used(u32 *rom, u32 *ram)
{
  *rom = (u32)(rom_translation_ptr - rom_translation_cache);
  *ram = (u32)(ram_translation_ptr - ram_translation_cache);
}
#endif

void init_dynarec_caches(void)
{
  /* Initialize caches so that we can start initalizing the emitter. */
#ifdef JIT_CODE_DISCIPLINE
  jit_code_owner_changed(JOWN_INIT);
#endif
  LZ_FLUSHED();
  ARM_MEM_PC_RESET_ROM();
  ARM_MEM_PC_RESET_RAM();
  rom_translation_ptr = last_rom_translation_ptr = &rom_translation_cache[0];
  memset(rom_branch_hash, 0, sizeof(rom_branch_hash));

  ram_translation_ptr = last_ram_translation_ptr = &ram_translation_cache[0];
#ifdef SMC_PARTIAL_SAFE
  smc_partial_active = 0;
#endif
#ifdef SMC_RETIRE_WINDOW
  smc_window_armed = 0;
#endif
#ifdef DISPATCH_CACHE
  dispatch_cache_clear();   /* bss zero would be key 0 -> entry NULL */
#endif
  memset(iwram, 0, 0x8000);
  memset(&ewram[0x40000], 0, 0x40000);
  RAM_ALIAS_RESET();

  ewram_code_min = 0;
  ewram_code_max = 0x40000;
  iwram_code_min = 0;
  iwram_code_max = 0x8000;
  SMCR_APPLY();
  ADC_CLEAR();
  /* NO smc_gates_reset() HERE.  See flush_dynarec_caches below: a reset keeps
   * the same ROM, and ROM load already resets the table. */
}

#if defined(RUNTIME_JIT_CACHE)
/* ---- startup-sized translation caches -----------------------------------
 *
 * ONE EBOOT, TWO BUDGETS.  A PSP-1000 has 32 MiB and runs at its limit: the
 * ROM page cache (init_gamepak_buffer) takes 1 MiB blocks until malloc fails,
 * and the frontend lives on what is left.  A 2000/3000/Go running the 64 MiB
 * layout stops at the ROM_BUFFER_SIZE cap with ~30 MiB unused -- the memory
 * that CFRU-class hacks (Unbound) need for a translation cache that does not
 * flush-storm.  So: the SMALL tier is static (.bss, exactly where the fixed
 * arrays always were), and the LARGE tier is one heap block taken here, in
 * retro_init, BEFORE init_gamepak_buffer, only when the heap can afford it.
 *
 * WHAT DECIDES IT: the heap, not the model number.  The quantity at stake is
 * the memory this process was actually given, and the model is only a proxy
 * for it -- a 2000 whose launcher did not grant MEMSIZE, or any 64 MiB
 * console running a 32 MiB layout, reports a big-memory model and has a small
 * heap.  So the test is one malloc of the large tier PLUS everything that
 * must still fit after it (JIT_LARGE_HEADROOM).  A PSP-1000's whole user
 * partition is ~24 MiB, below the ~31 MiB asked for, so the 1000 can never
 * pass it, whatever the model register says and however the binary grows.
 * (sceKernelGetModel is a kernel export; kuKernelGetModel needs a CFW bridge
 * PRX.  Neither is worth a boot-time import that can fail to resolve.)
 *
 * ON THE SMALL PATH THE HEAP IS UNTOUCHED: the only thing that happens is a
 * malloc that fails, which moves no break and allocates nothing.  The static
 * arrays are where they were, so the 1000's post-load budget is what it was.
 *
 * ON THE LARGE PATH the static SMALL arrays are simply left unused (2.4 MiB
 * of a 64 MiB console's ~30 MiB spare).  The block is never freed: it lives
 * for the process, like the static arrays it replaces, so retro_deinit /
 * retro_init cycles keep the first decision. */
u32 jit_cache_tier = JIT_CACHE_UNDECIDED;
u32 jit_cache_force_small = 0;
/* A frontend reloading the SAME game in the same process (GBA-LINK-MIRROR.md
 * 19, a link session's start and end) sets this: the tier is the one the
 * last load chose, without the probe.  The probe asks for one contiguous
 * block far larger than the tier; with the frontend's own allocations from
 * the first load still standing it can fail where the boot passed, and a
 * 64 MiB console would come back from a session on the SMALL tier. */
u32 jit_cache_replay = 0;
static u32 jit_cache_last_tier = JIT_CACHE_UNDECIDED;
const char *jit_cache_reason = "undecided";

/* What the heap must STILL hold once the large tier is taken, or the large
 * tier costs more than it buys: the full ROM page cache (ROM_BUFFER_SIZE
 * blocks of 1 MiB), the 1 MiB post-load reserve init_gamepak_buffer holds
 * across its loop, and 4 MiB for what the frontend allocates after the load
 * (frame buffer, sound ring, ME stages -- each a few hundred KiB). */
#define JIT_LARGE_HEADROOM  ((u32)(ROM_BUFFER_SIZE + 1 + 4) * 1024u * 1024u)
#define JIT_LARGE_BYTES     ((u32)(ROM_TRANSLATION_CACHE_SIZE_LARGE + \
                                   RAM_TRANSLATION_CACHE_SIZE_LARGE))
/* Cache-line alignment.  The emitter itself only needs 4 (the static arrays
 * are .align 2); 64 keeps every sync range line-exact.
 * LAYOUT_PIN (gpsp_config.h): align to the I-cache WAY instead and start the
 * cache JIT_PIN_OFFSET into it, so the emitted stubs land in the same sets on
 * every build, whatever the heap looked like before this call. */
#if defined(LAYOUT_PIN)
#define JIT_CACHE_ALIGN     ((u32)JIT_PIN_WAY)
#define JIT_PIN_SKIP        ((u32)JIT_PIN_OFFSET)
#else
#define JIT_CACHE_ALIGN     64u
#define JIT_PIN_SKIP        0u
#endif

#if defined(LAYOUT_PIN) && defined(GBA_LINK)
/* GBA_LINK (docs/GBA-LINK-MIRROR.md 17.5, 20): where THIS instance's
 * translation cache starts, mod JIT_PIN_WAY, on EITHER tier; -1 =
 * JIT_PIN_OFFSET like every other build (single player).  Set by the
 * frontend before retro_init: a cable session's start reloads instance A
 * with its session offset and loads B with its own (fe_host.c
 * gba_session_mem; B's copy is gbab_jit_pin_at), and the session's end
 * reloads A with -1.  SMALL: the static arrays carry one way of slack
 * (mips_stub.S), so the capacity is unchanged.  LARGE: the block is taken
 * one way larger.  Only the code's addresses move, which the guest cannot
 * see. */
s32 jit_pin_at = -1;
static void jit_small_rebase(void)
{
  u32 skip;
  if (jit_pin_at < 0)
    return;
  skip = ((u32)jit_pin_at - (u32)JIT_PIN_OFFSET) & (JIT_PIN_WAY - 1);
  skip &= ~63u;                       /* keep the zones line-exact */
  rom_translation_cache = rom_translation_cache_static + skip;
  ram_translation_cache = ram_translation_cache_static + skip;
  LZ_FLUSHED();
  ARM_MEM_PC_RESET_ROM();
  ARM_MEM_PC_RESET_RAM();
  rom_translation_ptr = last_rom_translation_ptr = rom_translation_cache;
  ram_translation_ptr = last_ram_translation_ptr = ram_translation_cache;
}
/* The LARGE block's skip and size for this load. */
static u32 jit_large_skip(void)
{
  if (jit_pin_at < 0)
    return JIT_PIN_SKIP;
  return ((u32)jit_pin_at & (JIT_PIN_WAY - 1)) & ~63u;
}
static u32 jit_large_extra(void)
{
  return jit_pin_at < 0 ? JIT_PIN_SKIP : (u32)JIT_PIN_WAY;
}
#else
#define jit_small_rebase() do { } while (0)
#define jit_large_skip()   JIT_PIN_SKIP
#define jit_large_extra()  JIT_PIN_SKIP
#endif
/* The LARGE tier's block as allocated (what release frees). */
static u8 *jit_large_block;

void dynarec_select_translation_caches(void)
{
  /* VOLATILE, OR THERE IS NO PROBE.  A malloc whose result only reaches
   * free() is dead code to GCC: it deletes the pair and folds the NULL test
   * to "succeeded".  The first build of this function did exactly that (no
   * malloc call in the ELF, only the memalign), and in PPSSPP's 32 MiB layout
   * it chose the LARGE tier and left the ROM page cache 3 blocks.  That is
   * the PSP-1000 failure this function exists to prevent.  Same trap as
   * init_gamepak_buffer's post_load_reserve. */
  void * volatile probe;
  u8 *blk;

  if (jit_cache_tier != JIT_CACHE_UNDECIDED)
    return;

  /* Every early return below leaves the static SMALL tier in place. */
  jit_cache_tier = JIT_CACHE_SMALL;
  jit_small_rebase();
  if (gpsp_heap_census)
    gpsp_heap_census("pre_jit");

  if (jit_cache_force_small)
  {
    jit_cache_reason = "forced";
    return;
  }

  if (jit_cache_replay && jit_cache_last_tier == JIT_CACHE_SMALL)
  {
    jit_cache_reason = "replay";
    return;
  }
  if (!(jit_cache_replay && jit_cache_last_tier == JIT_CACHE_LARGE))
  {
    /* The decision.  Freed at once: newlib hands the top of the heap
     * straight back, so the block below lands where this probe was. */
    probe = malloc(JIT_LARGE_BYTES + jit_large_extra() + JIT_CACHE_ALIGN +
                   JIT_LARGE_HEADROOM);
    if (!probe)
    {
      jit_cache_reason = "heap_short";
      return;
    }
    free(probe);
  }

  blk = (u8 *)memalign(JIT_CACHE_ALIGN, JIT_LARGE_BYTES + jit_large_extra());
  if (!blk)
  {
    jit_cache_reason = "alloc_failed";
    return;
  }

#if defined(MIPS_ARCH)
  /* Generated code reaches the stubs and C handlers in the EBOOT's .text with
   * `j`/`jal`, which keep the top four bits of the PC: code and target must
   * share a 256 MiB segment.  The PSP's user memory is all in 0x08xxxxxx,
   * so this cannot fail on a real console -- which is exactly why it is
   * checked rather than assumed: if it ever does, a wrong jump is silent. */
  {
    uintptr_t text = (uintptr_t)&flush_translation_cache_rom;
    uintptr_t lo   = (uintptr_t)blk;
    uintptr_t hi   = lo + JIT_LARGE_BYTES + jit_large_extra() - 1;
    if ((lo >> 28) != (text >> 28) || (hi >> 28) != (text >> 28))
    {
      free(blk);
      jit_cache_reason = "segment";
      return;
    }
  }
#endif

  /* (blk itself is never freed after this point; JIT_PIN_SKIP is 0 unless
   * LAYOUT_PIN.) */
  jit_large_block            = blk;
  rom_translation_cache      = blk + jit_large_skip();
  ram_translation_cache      = rom_translation_cache +
                               ROM_TRANSLATION_CACHE_SIZE_LARGE;
  rom_translation_cache_size = ROM_TRANSLATION_CACHE_SIZE_LARGE;
  ram_translation_cache_size = RAM_TRANSLATION_CACHE_SIZE_LARGE;
  LZ_FLUSHED();
  ARM_MEM_PC_RESET_ROM();
  ARM_MEM_PC_RESET_RAM();
  rom_translation_ptr = last_rom_translation_ptr = rom_translation_cache;
  ram_translation_ptr = last_ram_translation_ptr = ram_translation_cache;
  jit_cache_tier   = JIT_CACHE_LARGE;
  jit_cache_reason = "heap_ok";
#ifdef JIT_CODE_DISCIPLINE
  /* The zones move into the heap block (memory that was data until now) and
   * the SMALL array below becomes cart data: both directions of a lend. */
  jit_code_owner_changed(JOWN_TIER);
#endif

  /* The static SMALL ROM array is now idle for the life of the process (the
   * tier never changes back), so lend it to the ROM page cache: 2 MiB the
   * heap does not have to supply.  That is what lets a 32 MiB cart sit beside
   * this tier on a real PSP Go, whose heap is 5 MiB smaller than PPSSPP's
   * 64 MiB model (docs/ROM-RESIDENCY.md).  The RAM array (384 KiB) is not a
   * whole block and stays idle.  Only the ROM cache's DATA lands here; no
   * code is ever emitted into it again. */
  {
    extern u8 *gamepak_spare_pool;
    extern u32 gamepak_spare_pool_bytes;
    gamepak_spare_pool       = rom_translation_cache_static;
    gamepak_spare_pool_bytes = ROM_TRANSLATION_CACHE_SIZE;
  }
}

/* THE OTHER HALF, for a frontend that unloads a ROM and stays in the process:
 * the in-process return to the game list (psp/main_psp.c,
 * docs/INPROC-RETURN.md) and a GBA link session's reload
 * (docs/GBA-LINK-MIRROR.md 19).  The LARGE block above was taken in
 * retro_init BEFORE init_gamepak_buffer, so once retro_deinit has freed the
 * page cache, the frame buffer and the audio buffer it is the last allocation
 * of the load still standing.  Freeing it, pointing the caches back at the
 * static arrays, withdrawing the spare pool and putting the tier back to
 * UNDECIDED returns the heap to what it was before retro_init, and the next
 * retro_init decides afresh on the heap it finds (a session reload instead
 * replays the remembered tier: jit_cache_replay).
 *
 * Only after retro_deinit: the spare pool may hold page-cache blocks until
 * memory_term has dropped them.  A no-op on the SMALL tier, which owns no
 * memory. */
void dynarec_release_translation_caches(void)
{
  extern u8 *gamepak_spare_pool;
  extern u32 gamepak_spare_pool_bytes;
  if (jit_cache_tier == JIT_CACHE_LARGE)
  {
    free(jit_large_block);
    jit_large_block = NULL;
#ifdef JIT_CODE_DISCIPLINE
    /* The zones move back into the static arrays. */
    jit_code_owner_changed(JOWN_TIER);
#endif
  }
  rom_translation_cache      = rom_translation_cache_static;
  ram_translation_cache      = ram_translation_cache_static;
  rom_translation_cache_size = ROM_TRANSLATION_CACHE_SIZE;
  ram_translation_cache_size = RAM_TRANSLATION_CACHE_SIZE;
  LZ_FLUSHED();
  ARM_MEM_PC_RESET_ROM();
  ARM_MEM_PC_RESET_RAM();
  rom_translation_ptr = last_rom_translation_ptr = rom_translation_cache;
  ram_translation_ptr = last_ram_translation_ptr = ram_translation_cache;
  gamepak_spare_pool       = NULL;
  gamepak_spare_pool_bytes = 0;
  jit_cache_last_tier = jit_cache_tier;
  jit_cache_tier   = JIT_CACHE_UNDECIDED;
  jit_cache_reason = "released";
}
#endif

/* WITHDRAWN: CLEARING THE GATE CANDIDATE TABLE HERE, AND IN
 * init_dynarec_caches.  This cost 2-16% of frame time on hardware.
 *
 * The proven defect was CROSS-ROM: a candidate saturated by one game promotes on
 * a single write from the next, because the stale remembered value counts as a
 * change.  That happens at ROM load, and gba_memory.c already calls
 * smc_gates_reset() there.  Extending it to savestate load, emulator reset,
 * cheat install and config change was my inference, and it is the expensive
 * kind of wrong.
 *
 * WHY IT COSTS SO MUCH.  Earning a gate needs SMC_GATE_MIN_SAMPLE observations
 * at ONE address, and smc_gate_earned runs once per SMC flush event -- not once
 * per store.  Measured on heart_soul_light, the hot mixer address 0300168c
 * produces about 12 events per 600 frames, so re-earning its gate from scratch
 * takes roughly 3200 frames.  Boot supplies those samples cheaply; a savestate
 * load at frame 30 threw them away and left the rest of the run in the no-gate
 * regime, which is the documented 457 KB/s re-translation behaviour.
 *
 * It shows up as MORE SMC EVENTS, not merely more CPU: hardware measured the
 * window count 33 -> 51, xlat 705 -> 831, and mean core time +21%.  The penalty
 * scales inversely with the mixer's write rate, which is why it was +16% on
 * heart_soul_light, +8% on unbound_double_high and +2% on unbound_rival_medium
 * -- the busier the mixer, the sooner the gate comes back.
 *
 * A savestate load does not change ROM, so the candidates remain evidence about
 * the right game.  What a state load DOES invalidate is smc_cand_val, the
 * remembered word at each address -- a real but much smaller hazard, and one
 * that cannot be closed by throwing away the hit counts that cost thousands of
 * frames to collect.  If it is ever worth closing, refresh the VALUES and keep
 * the counts. */
void flush_dynarec_caches(void)
{
  IRQCHK_RESET();
  SMCR_APPLY();
  SMCR_TRACE('X');
  /* Flush ROM and RAM caches. */
  flush_translation_cache_rom();
  ewram_code_min = 0;
  ewram_code_max = 0x40000;
  iwram_code_min = 0;
  iwram_code_max = 0x8000;
  flush_translation_cache_ram();
}

/* The RAM caches only: after the memory was replaced by a state of the SAME
 * cartridge (savestate.c state_load_keeps_rom).  Translations of cartridge
 * code depend on the cartridge alone, and never link into RAM blocks (those
 * are flushed on their own at any time). */
void flush_dynarec_caches_ram(void)
{
  IRQCHK_RESET();
  SMCR_TRACE('X');
  ewram_code_min = 0;
  ewram_code_max = 0x40000;
  iwram_code_min = 0;
  iwram_code_max = 0x8000;
  flush_translation_cache_ram();
}

#ifdef JIT_CODE_DISCIPLINE
/* ---- JIT_CODE_DISCIPLINE: the writer API and the publish point -----------
 * docs/JIT-CODE-DISCIPLINE.md; the contract is at the top of jit_code.h. */
#define JIT_LINE   64u     /* Allegrex D and I line (measured: icprobe) */
#define JIT_SPANS  32u     /* spans between publishes; full = publish early */
#define JIT_KERNEL_RANGE_MAX 16384u  /* never pass the kernel a range this big */
#define JIT_KERNEL_CHUNK      8192u  /* D writeback piece size */

typedef struct { u8 *lo, *hi; } jit_span_type;
static jit_span_type jit_spans[JIT_SPANS];
u32 jit_dirty_n;
u32 jit_owner_pending;
u32 jit_stub_zone_sealed;   /* set by init_bios_hooks, cleared by any
                               ownership change */
jit_code_stats_type jit_code_stats;
#ifdef JIT_CODE_AB
#ifndef JIT_CODE_MODE_DEFAULT
#define JIT_CODE_MODE_DEFAULT JCM_DISCIPLINE   /* twin variants override */
#endif
u32 jit_code_mode = JIT_CODE_MODE_DEFAULT;   /* harness key jit_code_mode */
#define JIT_AB_LEGACY() (jit_code_mode < JCM_DISCIPLINE)
#else
#define JIT_AB_LEGACY() 0
#endif

#if defined(JIT_CODE_AUDIT) || defined(JIT_CODE_CHECK)
#include <stdio.h>
#include <stdlib.h>
u32 jit_check_violations;
static void jit_check_fail(const char *what, const void *a, const void *b)
{
  if (jit_check_violations++ < 32)
    fprintf(stderr, "JIT_CODE_CHECK VIOLATION: %s %p..%p (rom %p+%x wm %x ptr %p, "
            "ram %p+%x ptr %p)\n", what, a, b, (void *)rom_translation_cache,
            (unsigned)rom_translation_cache_size, (unsigned)rom_cache_watermark,
            (void *)rom_translation_ptr, (void *)ram_translation_cache,
            (unsigned)ram_translation_cache_size, (void *)ram_translation_ptr);
}

/* ZONES, asserted.  A recorded write must lie in the ROM or RAM allocation;
 * below the watermark only while the stubs are being rebuilt; in the RAM
 * allocation, never in the tag table that grows down from its top. */
static void jit_zone_check(u8 *lo, u8 *hi)
{
  u8 *rom_end = rom_translation_cache + rom_translation_cache_size;
  u8 *ram_end = ram_translation_cache + ram_translation_cache_size;
  u8 *tags = ram_end - (0x10000 - ram_block_tag) / 2 * sizeof(ramtag_type);
  if (((uintptr_t)rom_translation_cache | (uintptr_t)ram_translation_cache |
       rom_translation_cache_size | ram_translation_cache_size) & (JIT_LINE - 1))
    jit_check_fail("a zone does not own whole cache lines", rom_translation_cache,
                   ram_translation_cache);
  if (lo >= rom_translation_cache && hi <= rom_end) {
    if (jit_stub_zone_sealed &&
        lo < rom_translation_cache + rom_cache_watermark)
      jit_check_fail("write into the sealed STUB zone", lo, hi);
  } else if (lo >= ram_translation_cache && hi <= ram_end) {
    if (hi > tags)
      jit_check_fail("RAM code reaches the tag table", lo, hi);
  } else {
    jit_check_fail("code written outside every zone", lo, hi);
  }
}

/* A pointer about to leave a lookup: inside a zone's committed code, and
 * nothing recorded is still unpublished. */
void jit_code_check_entry_(u8 *p)
{
  if (!((p >= rom_translation_cache && p < rom_translation_ptr) ||
        (p >= ram_translation_cache && p < ram_translation_ptr)))
    jit_check_fail("lookup returned code outside the zones", p, p);
  if (jit_dirty_n || jit_owner_pending)
    jit_check_fail("lookup returned with unpublished code", p, p);
}
#define JIT_ZONE_CHECK(lo, hi) jit_zone_check((lo), (hi))
#else
#define JIT_ZONE_CHECK(lo, hi) do { } while (0)
#endif

#ifdef JIT_CODE_AUDIT
/* THE AUDIT (twin): proves the writer API is complete.  A shadow of each
 * zone's committed code is kept; at every publish (and once a frame, from
 * the host) every word that differs from the shadow must lie in a span being
 * published, be zone metadata (a ROM hash header), or be the patch handler's
 * jal-for-jal swap.  Anything else is a write that bypassed the API -- the
 * exact bug class this discipline exists to make impossible. */
static u8 *jit_shadow[2];
static u32 *jit_hdrmap;            /* 1 bit per ROM-zone word: hash header */
static u32 jit_shadow_ready;
u32 jit_audit_violations, jit_audit_checks, jit_audit_phand;

static void jit_audit_alloc(void)
{
  if (jit_shadow_ready)
    return;
  jit_shadow[0] = (u8 *)malloc(rom_translation_cache_size);
  jit_shadow[1] = (u8 *)malloc(ram_translation_cache_size);
  jit_hdrmap = (u32 *)calloc(rom_translation_cache_size / 4 / 32 + 1, 4);
  if (!jit_shadow[0] || !jit_shadow[1] || !jit_hdrmap)
    abort();
  memcpy(jit_shadow[0], rom_translation_cache, rom_translation_cache_size);
  memcpy(jit_shadow[1], ram_translation_cache, ram_translation_cache_size);
  jit_shadow_ready = 1;
}

void jit_code_meta_(u8 *lo, u8 *hi)
{
  u8 *p;
  if (lo < rom_translation_cache ||
      hi > rom_translation_cache + rom_translation_cache_size) {
    if (!(lo >= (u8 *)rom_branch_hash &&
          hi <= (u8 *)(rom_branch_hash + ROM_BRANCH_HASH_SIZE)))
      jit_check_fail("metadata outside the ROM zone", lo, hi);
    return;
  }
  jit_audit_alloc();
  for (p = lo; p < hi; p += 4) {
    u32 w = (u32)(p - rom_translation_cache) >> 2;
    jit_hdrmap[w >> 5] |= 1u << (w & 31);
  }
}

static int jit_in_spans(u8 *p)
{
  u32 i;
  for (i = 0; i < jit_dirty_n; i++)
    if (p >= jit_spans[i].lo && p < jit_spans[i].hi)
      return 1;
  return 0;
}

static int jit_is_stub_jal(u32 op, u8 *at)
{
  u32 tgt;
  if ((op >> 26) != 3)              /* jal */
    return 0;
  tgt = (((u32)(uintptr_t)at + 4) & 0xF0000000u) | ((op & 0x03FFFFFFu) << 2);
  return tgt >= (u32)(uintptr_t)rom_translation_cache &&
         tgt < (u32)(uintptr_t)rom_translation_cache + rom_cache_watermark;
}

static void jit_audit_zone(u32 z, u8 *base, u8 *end)
{
  u32 *m = (u32 *)base, *sh = (u32 *)jit_shadow[z];
  u32 n = (u32)(end - base) >> 2, i, j;
  for (i = 0; i < n; i += 256) {
    u32 len = (n - i < 256) ? n - i : 256;
    if (!memcmp(m + i, sh + i, len * 4))
      continue;
    for (j = i; j < i + len; j++) {
      u8 *at;
      if (m[j] == sh[j])
        continue;
      at = base + j * 4;
      if (jit_in_spans(at))
        ;
      else if (z == 0 && (jit_hdrmap[j >> 5] & (1u << (j & 31))))
        ;
      else if (jit_is_stub_jal(sh[j], at) && jit_is_stub_jal(m[j], at))
        jit_audit_phand++;
      else if (jit_audit_violations++ < 32)
        fprintf(stderr, "JIT_CODE_AUDIT VIOLATION: unrecorded write in the %s "
                "zone at %p (+%x): %08x -> %08x\n", z ? "RAM" : "ROM",
                (void *)at, (unsigned)(at - base), (unsigned)sh[j],
                (unsigned)m[j]);
      sh[j] = m[j];
    }
  }
}

static void jit_audit(void)
{
  jit_audit_alloc();
  jit_audit_checks++;
  jit_audit_zone(0, rom_translation_cache, rom_translation_ptr);
  jit_audit_zone(1, ram_translation_cache, ram_translation_ptr);
}

/* Called by the twin host once a frame: catches a write that no later
 * publish would ever look at. */
void jit_code_audit_now(void)
{
  if (jit_shadow_ready)
    jit_audit();
}
#endif /* JIT_CODE_AUDIT */

/* Record [lo, hi) as written.  Rounded out to whole lines (the unit both
 * caches operate on) and merged into an overlapping or touching span; the
 * table is tiny because a translation writes one contiguous run per zone and
 * patches are rare. */
void jit_code_wrote_(u8 *lo, u8 *hi, u32 cls)
{
  u32 i;
  if (hi <= lo)
    return;
  if (JIT_AB_LEGACY()) {
    /* The original model: a patch synced its own range on the spot; an
     * emission waited for translate_icache_sync's [last, ptr). */
    if (cls == JW_PATCH)
      platform_cache_sync(lo, hi);
    return;
  }
  (void)cls;
  JIT_ZONE_CHECK(lo, hi);
  lo = (u8 *)((uintptr_t)lo & ~(uintptr_t)(JIT_LINE - 1));
  hi = (u8 *)(((uintptr_t)hi + JIT_LINE - 1) & ~(uintptr_t)(JIT_LINE - 1));
  for (i = jit_dirty_n; i-- > 0; ) {
    jit_span_type *s = &jit_spans[i];
    if (lo <= s->hi && hi >= s->lo) {
      if (lo < s->lo) s->lo = lo;
      if (hi > s->hi) s->hi = hi;
      return;
    }
  }
  if (jit_dirty_n == JIT_SPANS) {
    /* Publishing early is always safe: it only makes written code visible
     * sooner.  Nothing has run from these spans yet. */
    jit_code_stats.early++;
    jit_code_publish_();
  }
  jit_spans[jit_dirty_n].lo = lo;
  jit_spans[jit_dirty_n].hi = hi;
  jit_dirty_n++;
}

/* Code memory changed owner: whatever the I-cache holds for it may be a
 * previous generation's code (or never code at all).  The next publish
 * invalidates the whole I-cache -- before any code can run, since every
 * entry into translated code passes a publish. */
void jit_code_owner_changed(u32 why)
{
  if (why < JOWN_COUNT)
    jit_code_stats.owner[why]++;
  jit_stub_zone_sealed = 0;
  if (JIT_AB_LEGACY())
    return;
#ifdef JIT_CODE_AB
  if (jit_code_mode != JCM_NOOWNER)
#endif
  jit_owner_pending = 1;
#ifdef JIT_CODE_AUDIT
  if (why == JOWN_TIER || why == JOWN_INIT) {
    /* The zones moved or were re-initialised: start the shadow afresh. */
    if (jit_shadow_ready) {
      free(jit_shadow[0]); free(jit_shadow[1]); free(jit_hdrmap);
      jit_shadow_ready = 0;
    }
  } else if (why == JOWN_ROM_FLUSH && jit_shadow_ready) {
    /* Headers above the watermark are gone with the code. */
    u32 w = rom_cache_watermark >> 2;
    u32 words = rom_translation_cache_size >> 2, k;
    for (k = w; k < words && (k & 31); k++)
      jit_hdrmap[k >> 5] &= ~(1u << (k & 31));
    if (k < words)
      memset(&jit_hdrmap[k >> 5], 0, (words - k) / 8);
  }
#endif
}

/* THE PUBLISH POINT.  All recorded lines are written back from the D-cache
 * first, then the I-cache forgets them: line by line normally, or entirely
 * when code memory changed owner since the last publish. */
void jit_code_publish_(void)
{
  u32 i, n, k;

#ifdef JIT_CODE_AUDIT
  jit_audit();
#endif

  /* Sort by start and merge: spans that grew into each other while being
   * recorded are synced once. */
  n = jit_dirty_n;
  for (i = 1; i < n; i++) {
    jit_span_type t = jit_spans[i];
    k = i;
    while (k > 0 && jit_spans[k - 1].lo > t.lo) {
      jit_spans[k] = jit_spans[k - 1];
      k--;
    }
    jit_spans[k] = t;
  }
  for (i = 0, k = 0; i < n; i++) {
    if (k && jit_spans[i].lo <= jit_spans[k - 1].hi) {
      if (jit_spans[i].hi > jit_spans[k - 1].hi)
        jit_spans[k - 1].hi = jit_spans[i].hi;
    } else {
      jit_spans[k++] = jit_spans[i];
    }
  }
  n = k;

  /* JITCOH_PSP_CACHE: the twin's coherency checker (tools/jitcoh,
   * docs/JIT-COHERENCY.md) runs this PSP code against hooked stand-ins of
   * the four kernel calls, so it sees exactly what a PSP would do. */
#if defined(PSP) || defined(JITCOH_PSP_CACHE)
  if (platform_cache_paranoid) {
    /* harness `cache_paranoid = 1` still means: every sync is whole. */
    sceKernelDcacheWritebackInvalidateAll();
    sceKernelIcacheInvalidateAll();
    jit_code_stats.whole_i++;
  } else {
    /* NO KERNEL RANGE OF 16 KiB OR MORE (docs/JIT-COHERENCY.md section 8,
     * docs/JIT-CODE-DISCIPLINE.md 2.3).  The leading explanation of the
     * resident-ROM derail is that the kernel's ranged calls take a different
     * path at >= 16 KiB (the cache size), and only the old Thumb ROM publish
     * ever passed one (up to 83 KiB in a state-load frame).  So the D side
     * is written back in 8 KiB pieces, and an I span that large becomes the
     * whole invalidate -- which is what it would cost anyway. */
    u32 big = 0;
    for (i = 0; i < n; i++) {
      u8 *p = jit_spans[i].lo;
      if ((u32)(jit_spans[i].hi - p) >= JIT_KERNEL_RANGE_MAX)
        big = 1;
      while (p < jit_spans[i].hi) {
        u32 len = (u32)(jit_spans[i].hi - p);
        if (len > JIT_KERNEL_CHUNK)
          len = JIT_KERNEL_CHUNK;
        sceKernelDcacheWritebackRange(p, len);
        p += len;
      }
    }
    if (jit_owner_pending || big) {
      sceKernelIcacheInvalidateAll();
      jit_code_stats.whole_i++;
      if (big && !jit_owner_pending)
        jit_code_stats.big_i++;
    } else {
      for (i = 0; i < n; i++)
        sceKernelIcacheInvalidateRange(jit_spans[i].lo,
                                       jit_spans[i].hi - jit_spans[i].lo);
    }
  }
#else
  /* The twin and generic MIPS: the toolchain's clear-cache per span (what the
   * original path used).  qemu-user keeps translated code coherent by
   * itself, so the twin's whole invalidate is only counted; generic MIPS
   * hardware gets both zones cleared. */
  for (i = 0; i < n; i++) {
    __builtin___clear_cache((char *)jit_spans[i].lo, (char *)jit_spans[i].hi);
    /* count what the PSP path does with a span this big (see above) */
    if ((u32)(jit_spans[i].hi - jit_spans[i].lo) >= JIT_KERNEL_RANGE_MAX &&
        !jit_owner_pending) {
      jit_owner_pending = 1;
      jit_code_stats.big_i++;
    }
  }
  if (jit_owner_pending) {
#if !defined(DRPROF_MIPSEL_LINUX)
    __builtin___clear_cache((char *)rom_translation_cache,
                            (char *)rom_translation_cache +
                            rom_translation_cache_size);
    __builtin___clear_cache((char *)ram_translation_cache,
                            (char *)ram_translation_cache +
                            ram_translation_cache_size);
#endif
    jit_code_stats.whole_i++;
  }
#endif

  if (n) {
    jit_code_stats.publishes++;
    jit_code_stats.spans += n;
    for (i = 0; i < n; i++)
      jit_code_stats.lines += (u32)(jit_spans[i].hi - jit_spans[i].lo) / JIT_LINE;
  }
  jit_dirty_n = 0;
  jit_owner_pending = 0;
}
#endif /* JIT_CODE_DISCIPLINE */

#if defined(DRPROF_TWIN) && (defined(JIT_CODE_DISCIPLINE) || defined(JIT_SYNC_STATS))
#include <stdio.h>
/* The twin host prints this at exit (weak reference in dr_host.c). */
void jit_stats_report(FILE *f)
{
#ifdef JIT_CODE_DISCIPLINE
  fprintf(f, "jitc publishes=%u spans=%u lines=%u whole_i=%u big_i=%u early=%u "
          "own_rom=%u own_ram=%u own_rebuild=%u own_init=%u own_tier=%u",
          (unsigned)jit_code_stats.publishes, (unsigned)jit_code_stats.spans,
          (unsigned)jit_code_stats.lines, (unsigned)jit_code_stats.whole_i,
          (unsigned)jit_code_stats.big_i, (unsigned)jit_code_stats.early,
          (unsigned)jit_code_stats.owner[JOWN_ROM_FLUSH],
          (unsigned)jit_code_stats.owner[JOWN_RAM_FLUSH],
          (unsigned)jit_code_stats.owner[JOWN_REBUILD],
          (unsigned)jit_code_stats.owner[JOWN_INIT],
          (unsigned)jit_code_stats.owner[JOWN_TIER]);
#if defined(JIT_CODE_AUDIT) || defined(JIT_CODE_CHECK)
  fprintf(f, " check_violations=%u", (unsigned)jit_check_violations);
#endif
#ifdef JIT_CODE_AUDIT
  fprintf(f, " audit_checks=%u audit_violations=%u audit_phand=%u",
          (unsigned)jit_audit_checks, (unsigned)jit_audit_violations,
          (unsigned)jit_audit_phand);
#endif
  fprintf(f, "\n");
#else
  fprintf(f, "jitlegacy rom_pub=%u ram_pub=%u syncs=%u lines=%u\n",
          (unsigned)jit_legacy_stats.rom_pub, (unsigned)jit_legacy_stats.ram_pub,
          (unsigned)jit_legacy_stats.calls, (unsigned)jit_legacy_stats.lines);
#endif
}
#endif

#ifdef DRPROF_TWIN
/* ---- DRPROF_TWIN: translation-time class map (docs/DYNAREC-PROFILE.md) ----
 * One u16 per emitted MIPS word, beside the caches (never inside them), so the
 * emitted code is byte-identical to a normal build.  The qemu plugin reads the
 * map lazily the first time it executes a translated TB. */
static u16 drprof_rom_map_s[ROM_TRANSLATION_CACHE_SIZE / 4];
static u16 drprof_ram_map_s[RAM_TRANSLATION_CACHE_SIZE / 4];
u16 *drprof_rom_map = drprof_rom_map_s;
u16 *drprof_ram_map = drprof_ram_map_s;
u8 *drprof_stub_end;
volatile u32 drprof_zone_arg;
volatile u32 drprof_xlat_pc;

__attribute__((noinline, used)) void drprof_zone(void)
{
  __asm__ volatile("" ::: "memory");
}

void drprof_note(u8 *host, u16 cls)
{
  if (host >= rom_translation_cache &&
      host < rom_translation_cache + rom_translation_cache_size)
    drprof_rom_map[(host - rom_translation_cache) >> 2] = cls;
  else if (host >= ram_translation_cache &&
           host < ram_translation_cache + ram_translation_cache_size)
    drprof_ram_map[(host - ram_translation_cache) >> 2] = cls;
}

void drprof_forget_ram(void)
{
  DRPROF_ZONE_ENTER(DRZ_TWIN);
  memset(drprof_ram_map_s, 0, sizeof(drprof_ram_map_s));
  DRPROF_ZONE_LEAVE(DRZ_TWIN);
}

void drprof_forget_rom(u8 *from)
{
  u32 w = (from - rom_translation_cache) >> 2;
  DRPROF_ZONE_ENTER(DRZ_TWIN);
  if (w < ROM_TRANSLATION_CACHE_SIZE / 4)
    memset(&drprof_rom_map_s[w], 0,
           (ROM_TRANSLATION_CACHE_SIZE / 4 - w) * sizeof(u16));
  DRPROF_ZONE_LEAVE(DRZ_TWIN);
}

u16 drprof_class_arm(u32 op, u32 fs)
{
  u32 cond = op >> 28, rn = (op >> 16) & 15, rd = (op >> 12) & 15;
  u32 L = (op >> 20) & 1, S = (op >> 20) & 1;
  u16 f = 0, c = DRC_OTHER;
  (void)fs;
  if (cond != 0xE && cond != 0xF)
    f |= DRC_F_COND;
  switch ((op >> 25) & 7)
  {
    case 0:
      if ((op & 0x0FFFFFF0) == 0x012FFF10) { c = DRC_BX; f |= DRC_F_PCW; break; }
      if ((op & 0x0FC000F0) == 0x00000090 || (op & 0x0F8000F0) == 0x00800090)
      { c = DRC_MUL; if (S) f |= DRC_F_SBIT | DRC_F_FLAGS; break; }
      if ((op & 0x0FB00FF0) == 0x01000090) { c = DRC_SWP; break; }
      if ((op & 0x90) == 0x90)
      {
        if (L) c = rn == 15 ? DRC_LOAD_LIT : rn == 13 ? DRC_LOAD_SP : DRC_LOAD;
        else   c = rn == 13 ? DRC_STORE_SP : DRC_STORE;
        if (L && rd == 15) f |= DRC_F_PCW;
        break;
      }
      /* fall through: data processing, register operand */
    case 1:
      if (((op >> 23) & 3) == 2 && !S) { c = DRC_PSR; break; }
      {
        u32 opc = (op >> 21) & 15;
        c = (opc >= 8 && opc <= 11) ? DRC_CMP :
            (opc == 13 || opc == 15) ? DRC_MOV : DRC_ALU;
        /* ARM has no flag liveness: arm_dead_flag_eliminate() forces 0xF, so
         * every S-bit instruction generates its flags. */
        if (S) f |= DRC_F_SBIT | DRC_F_FLAGS;
        if (rd == 15 && c != DRC_CMP) f |= DRC_F_PCW;
      }
      break;
    case 2:
    case 3:
      if (((op >> 25) & 7) == 3 && (op & 0x10)) { c = DRC_OTHER; break; }
      if (L) c = rn == 15 ? DRC_LOAD_LIT : rn == 13 ? DRC_LOAD_SP : DRC_LOAD;
      else   c = rn == 13 ? DRC_STORE_SP : DRC_STORE;
      if (L && rd == 15) f |= DRC_F_PCW;
      break;
    case 4:
      c = L ? DRC_LDM : DRC_STM;
      if (rn == 13) f |= DRC_F_SPBASE;
      if (L && (op & 0x8000)) f |= DRC_F_PCW;
      break;
    case 5:
      c = (op >> 24) & 1 ? DRC_BL : DRC_B;
      f |= DRC_F_PCW;
      break;
    case 7:
      c = ((op >> 24) & 0xF) == 0xF ? DRC_SWI : DRC_OTHER;
      break;
    default:
      c = DRC_OTHER;
  }
  return c | f;
}

u16 drprof_class_thumb(u32 op, u32 fs)
{
  u32 hi = (op >> 8) & 0xFF;
  u16 f = DRC_F_THUMB, c = DRC_OTHER;
  u16 fl = (fs & 0xF) ? DRC_F_FLAGS : 0;
  if (hi <= 0x1F)      { c = DRC_ALU; f |= DRC_F_SBIT | fl; }
  else if (hi <= 0x27) { c = DRC_MOV; f |= DRC_F_SBIT | fl; }
  else if (hi <= 0x2F) { c = DRC_CMP; f |= DRC_F_SBIT | fl; }
  else if (hi <= 0x3F) { c = DRC_ALU; f |= DRC_F_SBIT | fl; }
  else if (hi <= 0x43)
  {
    u32 sub = (op >> 6) & 0xF;
    c = (sub == 8 || sub == 10 || sub == 11) ? DRC_CMP :
        sub == 13 ? DRC_MUL : sub == 15 ? DRC_MOV : DRC_ALU;
    f |= DRC_F_SBIT | fl;
  }
  else if (hi <= 0x47)
  {
    u32 o2 = (op >> 8) & 3, rd = (op & 7) | ((op >> 4) & 8);
    if (o2 == 3)      { c = DRC_BX; f |= DRC_F_PCW; }
    else if (o2 == 1) { c = DRC_CMP; f |= DRC_F_SBIT | fl; }
    else
    {
      c = o2 == 2 ? DRC_MOV : DRC_ALU;
      if (rd == 15) f |= DRC_F_PCW;
    }
  }
  else if (hi <= 0x4F) c = DRC_LOAD_LIT;
  else if (hi <= 0x5F) c = ((op >> 9) & 7) >= 3 ? DRC_LOAD : DRC_STORE;
  else if (hi <= 0x8F) c = (op & 0x0800) ? DRC_LOAD : DRC_STORE;
  else if (hi <= 0x9F) c = (op & 0x0800) ? DRC_LOAD_SP : DRC_STORE_SP;
  else if (hi <= 0xB0) c = DRC_ALU;
  else if (hi == 0xB4 || hi == 0xB5) { c = DRC_STM; f |= DRC_F_SPBASE; }
  else if (hi == 0xBC || hi == 0xBD)
  {
    c = DRC_LDM; f |= DRC_F_SPBASE;
    if (hi == 0xBD) f |= DRC_F_PCW;
  }
  else if (hi <= 0xBF) c = DRC_OTHER;
  else if (hi <= 0xC7) c = DRC_STM;
  else if (hi <= 0xCF) c = DRC_LDM;
  else if (hi <= 0xDD) { c = DRC_B; f |= DRC_F_COND | DRC_F_PCW; }
  else if (hi == 0xDF) c = DRC_SWI;
  else if (hi <= 0xDE) c = DRC_OTHER;
  else if (hi <= 0xE7) { c = DRC_B; f |= DRC_F_PCW; }
  else if (hi <= 0xEF) c = DRC_OTHER;
  else if (hi <= 0xF7) c = DRC_BL;
  else                 { c = DRC_BL; f |= DRC_F_PCW; }
  return c | f;
}
#endif /* DRPROF_TWIN */
