
#include "../gpsp_config.h"

#define defsymbl(symbol) \
.align 2;                \
.type symbol, %function ;\
.global symbol ;         \
.global _##symbol ;      \
symbol:                  \
_##symbol:

.text
.align 2

#define REG_R0            (0 * 4)
#define REG_R1            (1 * 4)
#define REG_R2            (2 * 4)
#define REG_R3            (3 * 4)
#define REG_R4            (4 * 4)
#define REG_R5            (5 * 4)
#define REG_R6            (6 * 4)
#define REG_R7            (7 * 4)
#define REG_R8            (8 * 4)
#define REG_R9            (9 * 4)
#define REG_R10           (10 * 4)
#define REG_R11           (11 * 4)
#define REG_R12           (12 * 4)
#define REG_R13           (13 * 4)
#define REG_R14           (14 * 4)
#define REG_SP            (13 * 4)
#define REG_LR            (14 * 4)
#define REG_PC            (15 * 4)
#define REG_CPSR          (16 * 4)
#define CPU_MODE          (17 * 4)
#define CPU_HALT_STATE    (18 * 4)

#define REG_BUS_VALUE     (19 * 4)
#define REG_N_FLAG        (20 * 4)
#define REG_Z_FLAG        (21 * 4)
#define REG_C_FLAG        (22 * 4)
#define REG_V_FLAG        (23 * 4)
#define REG_SLEEP_CYCLES  (24 * 4)
#define OAM_UPDATED       (25 * 4)

#define CPU_ALERT_HALT    (1 << 0)
#define CPU_ALERT_SMC     (1 << 1)
#define CPU_ALERT_IRQ     (1 << 2)

#define reg_a0            r0
#define reg_a1            r1
#define reg_a2            r2

#define reg_base          r11
#define reg_flags         r9

#define reg_cycles        r12

#define reg_x0            r3
#define reg_x1            r4
#define reg_x2            r5
#define reg_x3            r6
#define reg_x4            r7
#define reg_x5            r8
#define reg_x6            r10


#define MODE_SUPERVISOR   0x13
#define SUPERVISOR_OFFSET 0x03

@ Memory offsets from reg_base to the different buffers
#define IWRAM_OFF      -0xA8000
#define VRAM_OFF       -0x98000
#define EWRAM_OFF      -0x80000
#define SPSR_RAM_OFF      0x100
#define STORE_TBL_OFF     0x140
#define REGMODE_RAM_OFF   0x400
#define OAM_RAM_OFF       0x500
#define PAL_RAM_OFF       0x900
#define RDMAP_OFF         0xD00
#define IOREG_OFF        0x8D00
#define PAL_CONV_OFF     0x9100
#define VRAM_CLEAN_OFF   0x9500


#if __ARM_ARCH >= 6
  #define extract_u16(rd, rs) \
    uxth rd, rs
#else
  #define extract_u16(rd, rs) \
    bic rd, rs, #0xff000000;  \
    bic rd, rd, #0x00ff0000
#endif

@ Will load the register set from memory into the appropriate cached registers.
@ See arm_emit.h for listing explanation.

#define load_registers_arm()                                                 ;\
  ldr reg_x0, [reg_base, #REG_R0]                                            ;\
  ldr reg_x1, [reg_base, #REG_R1]                                            ;\
  ldr reg_x2, [reg_base, #REG_R6]                                            ;\
  ldr reg_x6, [reg_base, #REG_R7]                                            ;\
  ldr reg_x3, [reg_base, #REG_R9]                                            ;\
  ldr reg_x4, [reg_base, #REG_R12]                                           ;\
  ldr reg_x5, [reg_base, #REG_R14]                                           ;\

#define load_registers_thumb()                                               ;\
  ldm reg_base, {reg_x0, reg_x1, reg_x2, reg_x3, reg_x4, reg_x5, reg_x6}


@ Will store the register set from cached registers back to memory.

#define store_registers_arm()                                                ;\
  str reg_x0, [reg_base, #REG_R0]                                            ;\
  str reg_x1, [reg_base, #REG_R1]                                            ;\
  str reg_x2, [reg_base, #REG_R6]                                            ;\
  str reg_x6, [reg_base, #REG_R7]                                            ;\
  str reg_x3, [reg_base, #REG_R9]                                            ;\
  str reg_x4, [reg_base, #REG_R12]                                           ;\
  str reg_x5, [reg_base, #REG_R14]                                           ;\

#define store_registers_thumb()                                              ;\
  stm reg_base, {reg_x0, reg_x1, reg_x2, reg_x3, reg_x4, reg_x5, reg_x6}

#define store_registers_cond()                                               ;\
  stmne reg_base, {reg_x0, reg_x1, reg_x2, reg_x3, reg_x4, reg_x5, reg_x6}   ;\
  bne 80f                                                                    ;\
  str reg_x0, [reg_base, #REG_R0]                                            ;\
  str reg_x1, [reg_base, #REG_R1]                                            ;\
  str reg_x2, [reg_base, #REG_R6]                                            ;\
  str reg_x6, [reg_base, #REG_R7]                                            ;\
  str reg_x3, [reg_base, #REG_R9]                                            ;\
  str reg_x4, [reg_base, #REG_R12]                                           ;\
  str reg_x5, [reg_base, #REG_R14]                                           ;\
  80:

@ Returns an updated persistent cpsr with the cached flags register.
@ Uses reg as a temporary register and returns the CPSR here.

#define collapse_flags_no_update(reg)                                        ;\
  ldr reg, [reg_base, #REG_CPSR]          /* reg = cpsr                    */;\
  bic reg, reg, #0xF0000000               /* clear ALU flags in cpsr       */;\
  and reg_flags, reg_flags, #0xF0000000   /* clear non-ALU flags           */;\
  orr reg, reg, reg_flags                 /* update cpsr with ALU flags    */;\

@ Updates cpsr using the above macro.

#define collapse_flags(reg)                                                  ;\
  collapse_flags_no_update(reg)                                              ;\
  str reg, [reg_base, #REG_CPSR]                                             ;\

@ Loads the saved flags register from the persistent cpsr.

#define extract_flags()                                                      ;\
  ldr reg_flags, [reg_base, #REG_CPSR]                                       ;\
  msr cpsr_f, reg_flags                                                      ;\


#define save_flags()                                                         ;\
  mrs reg_flags, cpsr                                                        ;\

#define restore_flags()                                                      ;\
  msr cpsr_f, reg_flags                                                      ;\

@ Align the stack to 64 bits (ABIs that don't require it, still recommend so)
#define call_c_saved_regs r2, r3, r12, lr

@ Calls a C function - reloads the stack pointer and saves all caller save
@ registers which are important to the dynarec.

#define call_c_function(function)                                            ;\
  stmdb sp!, { call_c_saved_regs }                                           ;\
  bl function                                                                ;\
  ldmia sp!, { call_c_saved_regs }                                           ;\

@ Look up guest PC from host LR via arm_lookup_mem_pc (cold slow/BIOS paths).
@ Both helpers push an even register count (6 regs = 24B) to keep 8-byte SP
@ alignment and preserve reg_x0 (r3), reg_cycles (r12), and host lr.
#define call_lookup_mem_pc_to_reg_pc()                                       ;\
  stmdb sp!, { r0, r1, r2, r3, r12, lr }                                     ;\
  mov r0, lr                                                                 ;\
  bl arm_lookup_mem_pc                                                       ;\
  str r0, [reg_base, #REG_PC]                                                ;\
  ldmia sp!, { r0, r1, r2, r3, r12, lr }

#define call_lookup_mem_pc_to_r1()                                           ;\
  stmdb sp!, { r0, r2, r3, r4, r12, lr }                                     ;\
  mov r0, lr                                                                 ;\
  bl arm_lookup_mem_pc                                                       ;\
  mov r1, r0                                                                 ;\
  ldmia sp!, { r0, r2, r3, r4, r12, lr }


@ GBA_LINK (gbalink_core.c): the link cable time-stamps a SIOCNT / RCNT write
@ with the cycle it happened at, read back by lk_io_now() from
@ reg[GBALINK_REG_CYC] (slot 62; the ARM backend itself uses REG_USERDEF+0..16
@ = 32..48, and PAL_UPDATED is 63).  lk_io_now() wants the cycles REMAINING in
@ the slice, as the x86 and MIPS stubs store them.  Here reg_cycles counts UP
@ to zero from the bitwise NOT of the slice (see cycles_straight), so the
@ remaining count is ~reg_cycles.  Like the other backends this is the counter
@ as of the last cycle update the block made (block entry or its last
@ branch), not of the store instruction itself.
@ Clobbers r2, which every store handler is free to use (it held the handler
@ address the call site loaded).  Leaves the flags alone.

#define REG_IO_CYC        (61 * 4)
#define REG_LINK_CYC      (62 * 4)
#define REG_PAL_UPDATED   (63 * 4)

#define io_cyc_snapshot()                                                    ;\
  mvn r2, reg_cycles                      /* remaining cycles              */;\
  str r2, [reg_base, #REG_IO_CYC]         /* reg[REG_IO_CYC]               */

#ifdef GBA_LINK
#define link_io_snapshot()                                                   ;\
  mvn r2, reg_cycles                      /* remaining cycles              */;\
  str r2, [reg_base, #REG_LINK_CYC]       /* reg[GBALINK_REG_CYC]          */
#else
#define link_io_snapshot()
#endif

@ Update the GBA hardware (video, sound, input, etc)

@ Input:
@ r0: current PC

#define return_straight()   bx lr
#define return_add()        add pc, lr, #4

#define load_pc_straight()  ldr r0, [lr, #-12]
#define load_pc_add()       ldr r0, [lr]

#define cycles_straight()  mvn r0, reg_cycles
#define cycles_add()       mov r0, #0

@ GBA_LINK: the flags after update_gba changed the PC (an interrupt was
@ raised, or a DMA flushed the code being run).
@ The link stepper may postpone an update_gba call: the stub returns to C and
@ the call is made later from there, followed by execute_arm_translate, which
@ takes the guest flags from the stored CPSR (lookup_pc: extract_flags).
@ Raising an interrupt stores CPSR = 0xD2, flags cleared.  So a postponed call
@ that raises one enters the handler with NZCV clear, while the same call
@ made here kept the flags of the interrupted code in reg_flags -- the same
@ machine in two states depending on where the stepper stopped it (seen by
@ tools/linktest as one differing register hash whenever a frame ended in
@ the first instructions of a handler).  Take the flags from the stored CPSR
@ here as well, so both ways in are the same machine.  When the PC changed
@ without an interrupt the stored CPSR holds the flags collapsed just before
@ the call, i.e. what reg_flags has, so nothing changes there.
@ Only link builds: without GBA_LINK the stub is the original, bit for bit.

#ifdef GBA_LINK
#define update_gba_flags_from_cpsr()    mov reg_flags, r1
#else
#define update_gba_flags_from_cpsr()
#endif

#define arm_update_gba_builder(name, mode, return_op)                        ;\
                                                                             ;\
defsymbl(arm_update_gba_##name)                                              ;\
  load_pc_##return_op()                                                      ;\
  str r0, [reg_base, #REG_PC]             /* write out the PC              */;\
                                                                             ;\
  save_flags()                                                               ;\
  collapse_flags(r0)                      /* update the flags              */;\
                                                                             ;\
  store_registers_##mode()                /* save out registers            */;\
  cycles_##return_op()                    /* remaining cycles in arg0      */;\
  call_c_function(update_gba)             /* update GBA state              */;\
                                                                             ;\
  cmp r0, #0                              /* check MSB for frame completion*/;\
  blt return_to_main                                                         ;\
                                                                             ;\
  bic reg_cycles, r0, #0xF0000000         /* clear MSB, not part of count  */;\
  mvn reg_cycles, reg_cycles              /* we count negative to zero     */;\
                                                                             ;\
  tst r0, #0x40000000                     /* set if PC changed             */;\
  bne 1f                                  /* go jump/translate             */;\
                                                                             ;\
  load_registers_##mode()                 /* reload registers              */;\
  restore_flags()                                                            ;\
  return_##return_op()                    /* continue, no PC change        */;\
                                                                             ;\
1:                                                                           ;\
  ldr r1, [reg_base, #REG_CPSR]           /* r1 = flags                    */;\
  ldr r0, [reg_base, #REG_PC]             /* load new PC                   */;\
  update_gba_flags_from_cpsr()            /* GBA_LINK: see above           */;\
  tst r1, #0x20                           /* see if Thumb bit is set       */;\
  bne 2f                                  /* if so load Thumb PC           */;\
                                                                             ;\
  load_registers_arm()                    /* load ARM regs                 */;\
  call_c_function(block_lookup_address_arm)                                  ;\
  restore_flags()                                                            ;\
  bx r0                                   /* jump to new ARM block         */;\
2:                                                                           ;\
  load_registers_thumb()                  /* load Thumb regs               */;\
  call_c_function(block_lookup_address_thumb)                                ;\
  restore_flags()                                                            ;\
  bx r0                                   /* jump to new ARM block         */;\
.size arm_update_gba_##name, .-arm_update_gba_##name

arm_update_gba_builder(arm, arm, straight)
arm_update_gba_builder(thumb, thumb, straight)

arm_update_gba_builder(idle_arm, arm, add)
arm_update_gba_builder(idle_thumb, thumb, add)


@ Cheat hooks for master function
@ This is called whenever PC == cheats-master-function
@ Just calls the C function to process cheats

#define cheat_hook_builder(mode)                                             ;\
defsymbl(mode##_cheat_hook)                                                  ;\
  save_flags()                                                               ;\
  store_registers_##mode()                                                   ;\
  call_c_function(process_cheats)                                            ;\
  load_registers_##mode()                                                    ;\
  restore_flags()                                                            ;\
  bx lr                                                                      ;\

cheat_hook_builder(arm)
cheat_hook_builder(thumb)


@ These are b stubs for performing indirect branches. They are not
@ linked to and don't return, instead they link elsewhere.

@ GPSP_DCACHE (WP3, cpu_threaded.c adc_put): before the C lookup, probe a
@ direct-mapped table of {key, entry} pairs that holds only lookups without
@ side effects and is emptied by every flush.  key = the pc as the lookup
@ masks it (28 bits, ~3 for ARM, ~1 for Thumb); index = key bits above the
@ instruction alignment.  r0 = pc (kept on a miss); r1, r2, lr are free here
@ (the C call clobbers them anyway); the guest flags are already in reg_flags.
#if defined(GPSP_DCACHE) && GPSP_DCACHE
#define ADC_BITS 10
#define adc_probe(table, keyclr, shift)                                      ;\
  bic r1, r0, #(keyclr)                   /* r1 = key                      */;\
  ldr r2, =table                                                             ;\
  mov lr, r1, lsl #(32 - ADC_BITS - shift)                                   ;\
  add r2, r2, lr, lsr #(32 - ADC_BITS - 3) /* r2 = &table[index]           */;\
  ldr lr, [r2]                                                               ;\
  cmp lr, r1                                                                 ;\
  bne 7f                                                                     ;\
  ldr r0, [r2, #4]                        /* the entry                     */;\
  ldr r1, =adc_hits                                                          ;\
  ldr r2, [r1]                                                               ;\
  add r2, r2, #1                                                             ;\
  str r2, [r1]                                                               ;\
  restore_flags()                                                            ;\
  bx r0                                                                      ;\
7:
#else
#define adc_probe(table, keyclr, shift)
#endif

@ Only direct branches look at the cycles.  A guest that ran wild can go round
@ without one and the frame would never end, so the indirect ones look too, but
@ only when an event is 4096 cycles overdue (never in a program that works).
#define indirect_check_events(mode)                                          ;\
  cmp reg_cycles, #4096                   /* it counts up to zero          */;\
  bge indirect_event_##mode                                                  ;\

#define indirect_event_builder(mode, bits)                                   ;\
indirect_event_##mode:                                                       ;\
  bic r0, r0, bits                                                           ;\
  str r0, [reg_base, #REG_PC]                                                ;\
  collapse_flags(r0)                                                         ;\
  store_registers_##mode()                                                   ;\
  b indirect_event                                                           ;\

indirect_event_builder(arm, #3)
indirect_event_builder(thumb, #1)

indirect_event:
  mvn r0, reg_cycles
  call_c_function(update_gba)
  cmp r0, #0
  blt return_to_main
  bic reg_cycles, r0, #0xF0000000
  mvn reg_cycles, reg_cycles
  b lookup_pc

@ Input:
@ r0: PC to branch to

defsymbl(arm_indirect_branch_arm)
  save_flags()
  indirect_check_events(arm)
  adc_probe(adc_table_arm, 0xF0000003, 2)
  call_c_function(block_lookup_address_arm)
  restore_flags()
  bx r0

defsymbl(arm_indirect_branch_thumb)
  save_flags()
  indirect_check_events(thumb)
  adc_probe(adc_table_thumb, 0xF0000001, 1)
  call_c_function(block_lookup_address_thumb)
  restore_flags()
  bx r0

@ GPSP_LAZY_EXITS: the first execution of an exit left unlinked.  Entered by
@ the exit's `b` through a lazy island (arm_emit.h generate_lazy_exit_island):
@ r0 = guest pc of the target, r1 = the exit's `b`.  Like an indirect branch,
@ with the address to patch handed on to the C lookup (r1 survives save_flags).
defsymbl(arm_lazy_exit_arm)
  save_flags()
  call_c_function(block_lookup_address_lazy_arm)
  restore_flags()
  bx r0

defsymbl(arm_lazy_exit_thumb)
  save_flags()
  call_c_function(block_lookup_address_lazy_thumb)
  restore_flags()
  bx r0

defsymbl(arm_indirect_branch_dual_arm)
  save_flags()
  tst r0, #0x01                           @ check lower bit
  bne 1f                                  @ if set going to Thumb mode
                                          @ ARM target: bit 1 is dropped by the lookup (word below)
  indirect_check_events(arm)
  adc_probe(adc_table_arm, 0xF0000003, 2)
  call_c_function(block_lookup_address_arm)
  restore_flags()
  bx r0                                   @ keep executing arm code
1:
  store_registers_arm()                   @ save out ARM registers
  ldr r1, [reg_base, #REG_CPSR]           @ load cpsr
  load_registers_thumb()                  @ load in Thumb registers
  orr r1, r1, #0x20                       @ set Thumb mode
  str r1, [reg_base, #REG_CPSR]           @ store flags
  indirect_check_events(thumb)
  call_c_function(block_lookup_address_thumb)
  restore_flags()
  bx r0       
.size arm_indirect_branch_dual_arm, .-arm_indirect_branch_dual_arm

defsymbl(arm_indirect_branch_dual_thumb)
  save_flags()
  tst r0, #0x01                           @ check lower bit
  beq 1f                                  @ if set going to ARM mode
  indirect_check_events(thumb)
  adc_probe(adc_table_thumb, 0xF0000001, 1)
  call_c_function(block_lookup_address_thumb)
  restore_flags()
  bx r0                                   @ keep executing thumb code
1:
  store_registers_thumb()                 @ save out Thumb registers
  ldr r1, [reg_base, #REG_CPSR]           @ load cpsr
  load_registers_arm()                    @ load in ARM registers
  bic r1, r1, #0x20                       @ clear Thumb mode
  str r1, [reg_base, #REG_CPSR]           @ store flags
                                          @ ARM target: bit 1 is dropped by the lookup (word below)
  indirect_check_events(arm)
  call_c_function(block_lookup_address_arm)
  restore_flags()
  bx r0
.size arm_indirect_branch_dual_thumb, .-arm_indirect_branch_dual_thumb
#if defined(GPSP_DCACHE) && GPSP_DCACHE
.ltorg                                    @ adc_probe's literals, in reach
#endif

@ Update the cpsr.

@ Input:
@ r0: new cpsr value
@ [lr]:   bitmask (user mode)
@ [lr+4]: bitmask (privileged mode)
@ [lr+8]: current PC

defsymbl(execute_store_cpsr)
  save_flags()
  ldr r1, [reg_base, #CPU_MODE]           @ r1 = cpu_mode
  lsr r1, r1, #4                          @ Load privilege bit
  ldr r1, [lr, r1, lsl #2]                @ Load mask

  and r2, reg_flags, #0xF0000000          @ r2 = the LIVE N, Z, C, V
  and reg_flags, r0, r1                   @ reg_flags = new_cpsr & store_mask
  ldr r0, [reg_base, #REG_CPSR]           @ r0 = cpsr (its NZCV is stale)
  bic r0, r0, #0xF0000000
  orr r0, r0, r2                          @ ...so take the live flags
  bic r0, r0, r1                          @ r0 = cpsr & ~store_mask
  orr reg_flags, reg_flags, r0            @ reg_flags = new_cpsr | cpsr

  mov r0, reg_flags                       @ also put new cpsr in r0

  store_registers_arm()                   @ save ARM registers
  ldr r2, [lr, #8]                        @ r2 = pc
  call_c_function(execute_store_cpsr_body)
  load_registers_arm()                    @ restore ARM registers

  cmp r0, #0                              @ check new PC
  bne 1f                                  @ if it's zero, resume

  restore_flags()
  add pc, lr, #12                         @ return (skip data)

1:
  tst r0, #0x01                           @ odd: the MSR set T (Thumb)
  bne 2f
  call_c_function(block_lookup_address_arm)
  restore_flags()
  bx r0                                   @ return to PC ARM address
2:
  load_registers_thumb()                  @ the Thumb block's register map
  bic r0, r0, #0x01
  call_c_function(block_lookup_address_thumb)
  restore_flags()
  bx r0                                   @ resume in Thumb code
.size execute_store_cpsr, .-execute_store_cpsr

@ Restore the cpsr from the mode spsr and mode shift.

@ Input:
@ r0: current pc

defsymbl(execute_spsr_restore)
  save_flags()
  ldr r2, [reg_base, #CPU_MODE]           @ r2 = cpu_mode
  ands r2, r2, #0xF                       @ Ignore privilege bits
  beq 2f                                  @ if user/system mode no side effects

  add r1, reg_base, #SPSR_RAM_OFF         @ r1 = spsr
  ldr r1, [r1, r2, lsl #2]                @ r1 = spsr[cpu_mode] (new cpsr)
  str r1, [reg_base, #REG_CPSR]           @ update cpsr
  mov reg_flags, r1                       @ also, update shadow flags

  @ This function call will pass r0 (address) and return it.
  store_registers_arm()                   @ save ARM registers
  call_c_function(execute_spsr_restore_body)

  ldr r1, [reg_base, #REG_CPSR]           @ r1 = cpsr
  tst r1, #0x20                           @ see if Thumb mode is set
  bne 1f                                  @ if so handle it

  load_registers_arm()                    @ restore ARM registers
2:
  call_c_function(block_lookup_address_arm)
  restore_flags()
  bx r0

1:
  load_registers_thumb()                  @ load Thumb registers
  call_c_function(block_lookup_address_thumb)
  restore_flags()
  bx r0


@ Setup the mode transition work for calling an SWI.

@ Input:
@ r0: current pc

#define execute_swi_builder(mode)                                            ;\
                                                                             ;\
defsymbl(execute_swi_##mode)                                                 ;\
  save_flags()                                                               ;\
  add r1, reg_base, #REGMODE_RAM_OFF      /* r1 = reg_mode                 */;\
  /* REG_MODE(MODE_SUPERVISOR)[6] = pc                                     */;\
  ldr r0, [lr]                            /* load PC                       */;\
  str r0, [r1, #((SUPERVISOR_OFFSET * (7 * 4)) + (6 * 4))]                   ;\
  collapse_flags_no_update(r0)            /* r0 = cpsr                     */;\
  add r1, reg_base, #SPSR_RAM_OFF         /* r1 = spsr                     */;\
  str r0, [r1, #(SUPERVISOR_OFFSET * 4)]  /* spsr[MODE_SUPERVISOR] = cpsr  */;\
  bic r0, r0, #0x3F                       /* clear mode flag in r0         */;\
  orr r0, r0, #(0x13 | 0x80)              /* supervisor mode + disable IRQ */;\
  str r0, [reg_base, #REG_CPSR]           /* update cpsr                   */;\
                                                                             ;\
  mov r0, #MODE_SUPERVISOR                                                   ;\
                                                                             ;\
  store_registers_##mode()                /* store regs for mode           */;\
  call_c_function(set_cpu_mode)           /* set the CPU mode to svsr      */;\
  load_registers_arm()                    /* load ARM regs                 */;\
  ldr r0, =0xe3a02004                     /* Update open BUS value         */;\
  str r0, [reg_base, #REG_BUS_VALUE]                                         ;\
                                                                             ;\
  restore_flags()                                                            ;\
  add pc, lr, #4                          /* return                        */;\

execute_swi_builder(arm)
execute_swi_builder(thumb)


@ Start program execution. Normally the mode should be Thumb and the
@ PC should be 0x8000000, however if a save state is preloaded this
@ will be different.

@ Input:
@ r0: initial value for cycle counter

@ Uses sp as reg_base; must hold consistently true.

@ Interpret VRAM, then resume the appropriate cached register map/mode.
defsymbl(execute_vram_arm)
  save_flags()
  str r0, [reg_base, #REG_PC]
  store_registers_arm()
  collapse_flags(r0)
  bic r0, r0, #0x20
  b execute_vram_common

defsymbl(execute_vram_thumb)
  save_flags()
  str r0, [reg_base, #REG_PC]
  store_registers_thumb()
  collapse_flags(r0)
  orr r0, r0, #0x20

execute_vram_common:
  str r0, [reg_base, #REG_CPSR]
  mvn r0, reg_cycles
  bl execute_arm_vram
  cmp r0, #0
  blt return_to_main
  bic reg_cycles, r0, #0xF0000000
  mvn reg_cycles, reg_cycles
  b lookup_pc

defsymbl(execute_arm_translate_internal)

  @ save the registers to be able to return later
  stmdb sp!, { r4, r5, r6, r7, r8, r9, r10, r11, r12, lr }

  mov reg_base, r1                        @ init base_reg

  mvn reg_cycles, r0                      @ load cycle counter

  @ Check whether the CPU is sleeping already, we should just wait for IRQs
  ldr r1, [reg_base, #CPU_HALT_STATE]
  cmp r1, #0
  bne cpu_sleep_loop
  b lookup_pc


@ Epilogue to return to the main thread (whatever called execute_arm_translate)

return_to_main:
  @ restore the saved regs and return
  ldmia sp!, { r4, r5, r6, r7, r8, r9, r10, r11, r12, lr }
  bx lr

@ Prepares stores for external write function (align + zero extend value)
#define store_align_8()   and r1, r1, #0xff
#define store_align_16()  bic r0, r0, #0x01; extract_u16(r1, r1)
#define store_align_32()  bic r0, r0, #0x03

#if __ARM_ARCH >= 7
#define mask_addr_8(nbits)                                                   ;\
  ubfx r0, r0, #0, #(nbits)                /* isolate bottom n bits        */

#define mask_addr_16(nbits)                                                  ;\
  ubfx r0, r0, #0, #(nbits)                /* isolate bottom n bits        */;\
  bic r0, r0, #1                           /* LSB is also zero             */

#define mask_addr_32(nbits)                                                  ;\
  ubfx r0, r0, #0, #(nbits)                /* isolate bottom n bits        */;\
  bic r0, r0, #3                           /* 2 LSB are also zero          */
#else
#define mask_addr_8(nbits)                                                   ;\
  mov r0, r0, lsl #(32 - nbits)            /* isolate bottom n bits in top */;\
  mov r0, r0, lsr #(32 - nbits)            /* high bits are now clear      */

#define mask_addr_16(nbits)                                                  ;\
  mov r0, r0, lsl #(32 - nbits)            /* isolate bottom n bits in top */;\
  mov r0, r0, lsr #(32 - nbits + 1)        /* high bits are now clear      */;\
  mov r0, r0, lsl #1                       /* LSB is also zero             */

#define mask_addr_32(nbits)                                                  ;\
  mov r0, r0, lsl #(32 - nbits)            /* isolate bottom n bits in top */;\
  mov r0, r0, lsr #(32 - nbits + 2)        /* high bits are now clear      */;\
  mov r0, r0, lsl #2                       /* 2 LSB are also zero          */
#endif

@ Vram, OAM and palette memories can only be accessed at a 16 bit boundary
#define mask_addr_bus16_32(nbits) mask_addr_32(nbits)
#define mask_addr_bus16_16(nbits) mask_addr_16(nbits)
#define mask_addr_bus16_8(nbits)  mask_addr_16(nbits)

#define dup8(reg)  bic r1, r1, #0xff00; orr r1, r1, lsl #8;
#define dup16(reg)
#define dup32(reg)

@ VRAM dirty-page map (gba_memory.c vram_clean[], here in the memory block
@ below so reg_base reaches it; 1 KiB pages, 0 = written).  The x86 and MIPS
@ stubs mark it too: the render thread's mid-frame log (render_thread.h,
@ video_me_log.h) and the PSP's Media Engine renderer read it.  r0 holds the
@ VRAM offset after the store; r1 and r2 are free.  No flags are touched.
#define mark_vram_page()                                                     ;\
  add r2, reg_base, #VRAM_CLEAN_OFF                                          ;\
  mov r1, #0                                                                 ;\
  strb r1, [r2, r0, lsr #10]                                                 ;\
  strb r1, [r2, #96]                      /* VRAM_DIRTY_ANY */               ;\

@ Write out to memory.

@ Input:
@ r0: address
@ r1: value
@
@ Fast paths return directly via `bx lr` (no inline PC literal after blx).
@ Cold slow/IO/SMC paths look up the guest PC from host lr via arm_lookup_mem_pc.

#if __ARM_ARCH >= 7
#define execute_store_ram_stubs(store_type, str_op, load_op)                 ;\
.syntax unified                                                            ;\
.thumb                                                                     ;\
.align 2                                                                   ;\
.thumb_func                                                                ;\
ext_store_iwram_u##store_type:                                             ;\
  mask_addr_##store_type(15)              /* Mask to mirror memory (+align)*/;\
  add.w r2, reg_base, #IWRAM_OFF          /* r2 = iwram smc base           */;\
  add.w r9, reg_base, #(IWRAM_OFF+0x8000) /* r9 = iwram data base (scratch)*/;\
  load_op r2, [r0, r2]                    /* r2 = SMC sentinel             */;\
  add r9, r9, r0                          /* hide load latency: write addr */;\
  cbnz r2, 1f                             /* if non-zero, perform smc write*/;\
  str_op r1, [r9]                         /* store data                    */;\
  bx lr                                   /* return to ARM (lr[0]==0)      */;\
1:                                                                         ;\
  save_flags()                            /* save live flags before ARM    */;\
  adr r2, 3f                                                               ;\
  bx r2                                                                    ;\
                                                                           ;\
.align 2                                                                   ;\
.thumb_func                                                                ;\
ext_store_ewram_u##store_type:                                             ;\
  mask_addr_##store_type(18)              /* Mask to mirror memory (+align)*/;\
  add.w r2, reg_base, #(EWRAM_OFF+0x40000)/* r2 = ewram smc base           */;\
  add.w r9, reg_base, #EWRAM_OFF          /* r9 = ewram data base (scratch)*/;\
  load_op r2, [r0, r2]                    /* r2 = SMC sentinel             */;\
  add r9, r9, r0                          /* hide load latency: write addr */;\
  cbnz r2, 2f                             /* if non-zero, perform smc write*/;\
  str_op r1, [r9]                         /* store data                    */;\
  bx lr                                   /* return to ARM (lr[0]==0)      */;\
2:                                                                         ;\
  save_flags()                            /* save live flags before ARM    */;\
  adr r2, 4f                                                               ;\
  bx r2                                                                    ;\
.arm                                                                       ;\
.syntax divided                                                            ;\
.align 2
#else
#define execute_store_ram_stubs(store_type, str_op, load_op)                 ;\
ext_store_iwram_u##store_type:                                             ;\
  save_flags()                                                             ;\
  mask_addr_##store_type(15)              /* Mask to mirror memory (+align)*/;\
  add r2, reg_base, #IWRAM_OFF            /* r2 = iwram smc base           */;\
  load_op r2, [r0, r2]                    /* r2 = SMC sentinel             */;\
  cmp r2, #0                              /* Check value, should be zero   */;\
  bne 3f                                  /* if so perform smc write       */;\
  add r2, reg_base, #(IWRAM_OFF+0x8000)   /* r2 = iwram base               */;\
  str_op r1, [r0, r2]                     /* store data                    */;\
  restore_flags()                                                          ;\
  bx lr                                   /* return                        */;\
                                                                           ;\
ext_store_ewram_u##store_type:                                             ;\
  save_flags()                                                             ;\
  mask_addr_##store_type(18)              /* Mask to mirror memory (+align)*/;\
  add r2, reg_base, #(EWRAM_OFF+0x40000)  /* r2 = ewram smc base           */;\
  load_op r2, [r0, r2]                    /* r2 = SMC sentinel             */;\
  cmp r2, #0                              /* Check value, should be zero   */;\
  bne 4f                                  /* if so perform smc write       */;\
  add r2, reg_base, #EWRAM_OFF            /* r2 = ewram base               */;\
  str_op r1, [r0, r2]                     /* store data                    */;\
  restore_flags()                                                          ;\
  bx lr                                   /* return                        */
#endif

#define execute_store_vram_stub(store_type, str_op16)                        ;\
ext_store_vram_u##store_type:                                                ;\
  mask_addr_bus16_##store_type(17)        /* Mask to mirror memory (+align)*/;\
  dup##store_type(r1)                     /* Duplicate byte if necessary   */;\
  and r2, r0, #0x10000                    /* Mirror >= 96KB (0x18000..     */;\
  bic r0, r0, r2, lsr #1                  /*   0x1FFFF -> 0x10000..0x17FFF)*/;\
  add r2, reg_base, #VRAM_OFF             /* r2 = vram base                */;\
  str_op16 r1, [r0, r2]                   /* store data                    */;\
  mark_vram_page()                        /* vram_clean[page] = 0          */;\
  bx lr                                   /* return                        */

ext_store_vram_u8:
  save_flags()                            @ save guest NZCV into reg_flags
  mask_addr_bus16_8(17)                   @ r0 = address & 0x1FFFE
  dup8(r1)                                @ r1 = (val8 << 8) | val8
  and r2, r0, #0x10000                    @ mirror >= 96KB (0x18000..0x1FFFF
  bic r0, r0, r2, lsr #1                  @   -> 0x10000..0x17FFF)
  add r2, reg_base, #IOREG_OFF            @ r2 = io_registers
  ldrh r2, [r2]                           @ r2 = REG_DISPCNT
  and r2, r2, #7                          @ r2 = BG mode (0..7)
  cmp r2, #3                              @ bitmap modes 3..5?
  movlo r2, #0x10000                      @ modes 0..2: OBJ VRAM starts at 0x10000
  movhs r2, #0x14000                      @ modes 3..5: OBJ VRAM starts at 0x14000
  cmp r0, r2                              @ offset >= OBJ VRAM start?
  bhs 7f                                  @ yes -> ignore 8-bit OBJ VRAM write
  add r2, reg_base, #VRAM_OFF             @ r2 = vram base
  strh r1, [r0, r2]                       @ store data
  mark_vram_page()                        @ vram_clean[page] = 0
7:
  restore_flags()                         @ restore guest NZCV from reg_flags
  bx lr                                   @ return

#define execute_store_builder(store_type, str_op, str_op16, load_op)         ;\
                                                                             ;\
ext_store_u##store_type:                                                     ;\
  save_flags()                                                               ;\
  store_align_##store_type()                                                 ;\
  call_c_function(write_memory##store_type)                                  ;\
  restore_flags()                                                            ;\
  bx lr                                   /* return                        */;\
                                                                             ;\
ext_io_store_u##store_type:                                                  ;\
  save_flags()                                                               ;\
  io_cyc_snapshot()                       /* live cycle stamp for timers   */;\
  link_io_snapshot()                      /* GBA_LINK: when it was written */;\
                                                                             ;\
  call_c_function(write_io_register##store_type)                             ;\
                                                                             ;\
  cmp r0, #0                                                                 ;\
  bne write_epilogue                      /* handle additional write stuff */;\
  restore_flags()                                                            ;\
  bx lr                                   /* return                        */;\
                                                                             ;\
execute_store_ram_stubs(store_type, str_op, load_op)                         ;\
                                                                             ;\
ext_store_oam_ram_u##store_type:                                             ;\
  mask_addr_bus16_##store_type(10)        /* Mask to mirror memory (+align)*/;\
  dup##store_type(r1)                     /* Duplicate byte if necessary   */;\
  add r2, reg_base, #OAM_RAM_OFF          /* r2 = oam ram base             */;\
  str_op16 r1, [r0, r2]                   /* store data                    */;\
  str r2, [reg_base, #OAM_UPDATED]        /* write non zero to signal      */;\
  bx lr                                   /* return                        */;\
                                                                             ;\
3: /* IWRAM SMC: capture old aligned word, complete store, flush RAM cache */;\
  stmdb sp!, { r3, r4 }                   /* save r3, r4 (8-byte aligned)  */;\
  add r2, reg_base, #(IWRAM_OFF+0x8000)   /* r2 = iwram data base          */;\
  bic r3, r0, #3                          /* r3 = aligned word offset      */;\
  ldr r3, [r3, r2]                        /* r3 = old_op before store      */;\
  str_op r1, [r0, r2]                     /* complete actual store         */;\
  mov r1, r3                              /* arg1 = old_op                 */;\
  ldmia sp!, { r3, r4 }                   /* restore r3, r4                */;\
  orr r0, r0, #0x03000000                 /* arg0 = guest write address    */;\
  b 5f                                                                       ;\
4: /* EWRAM SMC: capture old aligned word, complete store, flush RAM cache */;\
  stmdb sp!, { r3, r4 }                   /* save r3, r4 (8-byte aligned)  */;\
  add r2, reg_base, #EWRAM_OFF            /* r2 = ewram data base          */;\
  bic r3, r0, #3                          /* r3 = aligned word offset      */;\
  ldr r3, [r3, r2]                        /* r3 = old_op before store      */;\
  str_op r1, [r0, r2]                     /* complete actual store         */;\
  mov r1, r3                              /* arg1 = old_op                 */;\
  ldmia sp!, { r3, r4 }                   /* restore r3, r4                */;\
  orr r0, r0, #0x02000000                 /* arg0 = guest write address    */;\
5:                                                                           ;\
  call_lookup_mem_pc_to_reg_pc()          /* REG_PC = next_pc; keeps r0,r1 */;\
  call_c_function(smc_write_flush)        /* r0 = 1 if pipeline-prefetched */;\
  cmp r0, #0                                                                 ;\
  beq resume_pc                           /* normal SMC: re-translate      */;\
  restore_flags()                         /* execute prefetched insn(s)    */;\
  bx lr                                                                      ;\

@ for ignored areas, just return
ext_store_ignore:
  bx lr                                   @ return

#define store_lookup_table(store_type, oam_fn)                               ;\
  .word ext_store_ignore                  /*   -1: ignore, for > 0x0F      */;\
  .word ext_store_ignore                  /* 0x00: BIOS, ignore            */;\
  .word ext_store_ignore                  /* 0x01: ignore                  */;\
  .word ext_store_ewram_u##store_type     /* 0x02: ewram                   */;\
  .word ext_store_iwram_u##store_type     /* 0x03: iwram                   */;\
  .word ext_io_store_u##store_type        /* 0x04: I/O regs                */;\
  .word ext_store_palette_u##store_type   /* 0x05: palette RAM             */;\
  .word ext_store_vram_u##store_type      /* 0x06: vram                    */;\
  .word oam_fn                            /* 0x07: oam ram                 */;\
  .word ext_store_u##store_type           /* 0x08: gamepak: ignore         */;\
  .word ext_store_ignore                  /* 0x09: gamepak: ignore         */;\
  .word ext_store_ignore                  /* 0x0A: gamepak: ignore         */;\
  .word ext_store_ignore                  /* 0x0B: gamepak: ignore         */;\
  .word ext_store_ignore                  /* 0x0C: gamepak: ignore         */;\
  .word ext_store_u##store_type           /* 0x0D: EEPROM                  */;\
  .word ext_store_u##store_type           /* 0x0E: backup                  */;\
  .word ext_store_ignore                  /* 0x0F: ignore                  */;\

execute_store_builder(8,  strb, strh, ldrb)
execute_store_builder(16, strh, strh, ldrh)
execute_store_builder(32, str,  str,  ldr )
execute_store_vram_stub(16, strh)
execute_store_vram_stub(32, str)

@ Palette writes are special since they are converted on the fly for speed

ext_store_palette_u8:
  bic r1, r1, #0xff00                     // Duplicate the byte
  orr r1, r1, lsl #8
ext_store_palette_u16:
  mask_addr_16(10)                        // Accesses are always 16 bit
  add r2, reg_base, #PAL_RAM_OFF          // r2 = palette base
  strh r1, [r0, r2]                       // store data

  and r2, r1, #0x3E0                      // Convert color point
  lsl r2, r2, #1
  orr r2, r1, lsl #11
  and r1, r1, #0x7C00
  orr r2, r1, lsr #10

  add r1, reg_base, #PAL_CONV_OFF         // r1 = converted palette ram
  strh r2, [r0, r1]                       // Converted value write (r2)
  mov r2, #1
  str r2, [reg_base, #REG_PAL_UPDATED]
  bx lr                                   // return

ext_store_palette_u32_safe:
ext_store_palette_u32:
  mask_addr_32(10)                        // Accesses are always 16 bit
  add r2, reg_base, #PAL_RAM_OFF          // r2 = palette base
  str r1, [r0, r2]                        // store data
  add r2, reg_base, #PAL_CONV_OFF         // r2 = converted palette ram

  lsr r9, r1, #10
  and r9, r9, #0x1F
  orr r9, r1, lsl #11
  bic r1, r1, #0x1F
  bic r1, r1, #0xFC00
  orr r9, r1, lsl #1
  strh r9, [r0, r2]                       // Write first halfword
  add r0, r0, #2

  lsr r1, r1, #16
  and r9, r1, #0x3E0
  lsl r9, r9, #1
  orr r9, r1, lsl #11
  and r1, r1, #0x7C00
  orr r9, r1, lsr #10
  strh r9, [r0, r2]                       // Write second halfword
  mov r2, #1
  str r2, [reg_base, #REG_PAL_UPDATED]

  bx lr                                   // return


@ The words of a block store before its last.  Only the last one can stop the
@ transfer for a code write, so a word that lands on code hands the news on: it
@ marks the next word (SMC_STM_MARK, if nothing is tagged there), whose own
@ check then does the same, up to the last word's store.  The code write that
@ follows clears the marks with the tags.

@ An STM into the I/O region goes through write_memory32, which hands region
@ 4 to write_io_register32: a SIOCNT/RCNT write made this way needs the link
@ cable's cycle stamp too.  (ext_store_u32_safe itself only ever sees the
@ cartridge regions 8, D and E; it shares the body.)
ext_io_store_u32_safe:
  io_cyc_snapshot()
  link_io_snapshot()
ext_store_u32_safe:
  save_flags()
  call_c_function(write_memory32)         @ Perform 32bit store
  restore_flags()
  bx lr                                   @ Return

#if __ARM_ARCH >= 7
@ Thumb-2 for cbnz: the guest's flags are live and r9 (reg_s0) is in use.
#define block_store_ram(name, bits, tags, data)                              ;\
.syntax unified                                                              ;\
.thumb                                                                       ;\
.thumb_func                                                                  ;\
name:                                                                        ;\
  mask_addr_8(bits)                       /* mirror (already aligned)      */;\
  add.w r2, reg_base, #(tags)                                                ;\
  ldr.w r2, [r0, r2]                      /* r2 = SMC sentinel             */;\
  cbnz r2, 1f                                                                ;\
  add.w r2, reg_base, #(data)                                                ;\
  str.w r1, [r0, r2]                      /* store data                    */;\
  bx lr                                                                      ;\
1:                                                                           ;\
  add.w r2, reg_base, #(data)                                                ;\
  str.w r1, [r0, r2]                      /* store data                    */;\
  add.w r0, r0, #4                                                           ;\
  ubfx r1, r0, #(bits), #1                /* past the end of the region:   */;\
  cbnz r1, 2f                             /*   the mark does not wrap      */;\
  add.w r2, reg_base, #(tags)                                                ;\
  ldr.w r1, [r0, r2]                                                         ;\
  cbnz r1, 2f                                                                ;\
  mov.w r1, #0x00010001                   /* SMC_STM_MARK, both halves     */;\
  str.w r1, [r0, r2]                                                         ;\
2:                                                                           ;\
  bx lr                                                                      ;\
.arm                                                                         ;\
.syntax divided

block_store_ram(ext_store_iwram_u32_safe, 15, IWRAM_OFF, IWRAM_OFF+0x8000)
block_store_ram(ext_store_ewram_u32_safe, 18, EWRAM_OFF+0x40000, EWRAM_OFF)
#else
ext_store_iwram_u32_safe:
  mask_addr_8(15)                         @ Mask to mirror memory (no need to align!)
  add r2, reg_base, #(IWRAM_OFF+0x8000)   @ r2 = iwram base
  str r1, [r0, r2]                        @ store data
  bx lr                                   @ Return

ext_store_ewram_u32_safe:
  mask_addr_8(18)                         @ Mask to mirror memory (no need to align!)
  add r2, reg_base, #EWRAM_OFF            @ r2 = ewram base
  str r1, [r0, r2]                        @ store data
  bx lr                                   @ Return
#endif

ext_store_vram_u32_safe:
  mask_addr_8(17)                         @ Mask to mirror memory (no need to align!)
  and r2, r0, #0x10000                    @ Mirror >= 96KB (0x18000..0x1FFFF)
  bic r0, r0, r2, lsr #1                  @   to 0x10000..0x17FFF
  add r2, reg_base, #VRAM_OFF             @ r2 = vram base
  str r1, [r0, r2]                        @ store data
  mark_vram_page()                        @ vram_clean[page] = 0
  bx lr                                   @ Return

ext_store_oam_ram_u32_safe:
  mask_addr_8(10)                         @ Mask to mirror memory (no need to align!)
  add r2, reg_base, #OAM_RAM_OFF          @ r2 = oam ram base
  str r1, [r0, r2]                        @ store data
  str r2, [reg_base, #OAM_UPDATED]        @ store anything non zero here
  bx lr                                   @ Return


write_epilogue:
  call_lookup_mem_pc_to_reg_pc()          @ REG_PC = guest PC for lr (keeps r0)
  ldr r2, [reg_base, #REG_CPSR]           @ Save all register and CPSR
  tst r2, #0x20                           @ Check thumb bit
  store_registers_cond()                  @ Store ARM/Thumb regs
  collapse_flags(r1)                      @ interrupt needs current flags

  mov r2, r0                              @ r2 is stored across C calls
  tst r2, #CPU_ALERT_SMC                  @ check for SMC code
  beq 1f
  call_c_function(flush_translation_cache_ram_dma)   @ Flush RAM if bit is set

1:
  tst r2, #CPU_ALERT_IRQ                  @ check for IRQs
  beq 2f
  call_c_function(check_and_raise_interrupts)    @ Update CPU state to raise IRQ

2:
  tst r2, #CPU_ALERT_HALT                 @ check for CPU halt bit
  beq lookup_pc                           @ Resume execution if not halted

  @ Fallthrough to cpu_sleep_loop on purpose (CPU is now halted)

  mvn r0, reg_cycles                      @ setup for update_gba

cpu_sleep_loop:
  call_c_function(update_gba)             @ update GBA until CPU isn't halted

  cmp r0, #0
  blt return_to_main                      @ New frame if bit 31 is set. Exit

  bic r0, r0, #0xF0000000                 @ clear MSB, not part of count

  @ The cpu is active again, go ahead and resume execution at current PC
  mvn reg_cycles, r0                      @ load new cycle count
  ldr r0, [reg_base, #REG_PC]             @ load new PC
  ldr r1, [reg_base, #REG_CPSR]           @ r1 = flags
  tst r1, #0x20                           @ see if Thumb bit is set
  bne 2f

  call_c_function(block_lookup_address_arm)
  load_registers_arm()
  extract_flags()
  bx r0                                   @ jump to new ARM block

2:
  call_c_function(block_lookup_address_thumb)
  load_registers_thumb()
  extract_flags()
  bx r0                                   @ jump to new Thumb block


resume_pc:
  @ Resume regular execution (except we might need to recompile due to flush)
  @ assume flags are spilled to reg_flags
  ldr r0, [reg_base, #REG_PC]             @ r0 = new pc
  ldr r1, [reg_base, #REG_CPSR]           @ r1 = partial flags valid
  tst r1, #0x20                           @ see if Thumb bit is set
  beq 1f                                  @ if not lookup ARM

  call_c_function(block_lookup_address_thumb)
  restore_flags()
  bx r0                                   @ jump to new Thumb block
1:
  call_c_function(block_lookup_address_arm)
  restore_flags()
  bx r0                                   @ jump to new ARM block

lookup_pc:
  @ Restart CPU execution, assumes CPU mode might have changed
  ldr r0, [reg_base, #REG_PC]             @ r0 = new pc
  ldr r1, [reg_base, #REG_CPSR]           @ r1 = flags
  tst r1, #0x20                           @ see if Thumb bit is set
  beq 2f                                  @ if not lookup ARM

  call_c_function(block_lookup_address_thumb)
  load_registers_thumb()
  extract_flags()
  bx r0                                   @ jump to new Thumb block
2:
  call_c_function(block_lookup_address_arm)
  load_registers_arm()
  extract_flags()
  bx r0                                   @ jump to new ARM block


#if __ARM_ARCH >= 7
#define exec_ld_op_s8(mirrorbits)                                            ;\
  ubfx r0, r0, #0, #(mirrorbits)                                             ;\
  ldrsb r0, [r2, r0]

#define exec_ld_op_u8(mirrorbits)                                            ;\
  ubfx r0, r0, #0, #(mirrorbits)                                             ;\
  ldrb r0, [r2, r0]

#define exec_ld_op_s16(mirrorbits)                                           ;\
  ubfx r0, r0, #0, #(mirrorbits)                                             ;\
  ldrsh r0, [r2, r0]

#define exec_ld_op_u16(mirrorbits)                                           ;\
  ubfx r0, r0, #0, #(mirrorbits)                                             ;\
  ldrh r0, [r2, r0]

#define exec_ld_op_u32(mirrorbits)                                           ;\
  ubfx r0, r0, #0, #(mirrorbits)                                             ;\
  ldr r0, [r2, r0]
#else
#define exec_ld_op_s8(mirrorbits)                                            ;\
  mov r0, r0, lsl #(32 - mirrorbits)                                         ;\
  mov r0, r0, lsr #(32 - mirrorbits)                                         ;\
  ldrsb r0, [r2, r0]

#define exec_ld_op_u8(mirrorbits)                                            ;\
  mov r0, r0, lsl #(32 - mirrorbits)                                         ;\
  mov r0, r0, lsr #(32 - mirrorbits)                                         ;\
  ldrb r0, [r2, r0]

#define exec_ld_op_s16(mirrorbits)                                           ;\
  mov r0, r0, lsl #(32 - mirrorbits)                                         ;\
  mov r0, r0, lsr #(32 - mirrorbits)                                         ;\
  ldrsh r0, [r2, r0]

#define exec_ld_op_u16(mirrorbits)                                           ;\
  mov r0, r0, lsl #(32 - mirrorbits)                                         ;\
  mov r0, r0, lsr #(32 - mirrorbits)                                         ;\
  ldrh r0, [r2, r0]

#define exec_ld_op_u32(mirrorbits)                                           ;\
  mov r0, r0, lsl #(32 - mirrorbits)                                         ;\
  ldr r0, [r2, r0, lsr #(32 - mirrorbits)]
#endif

#define execute_load_bios_stub(load_type)                                    ;\
ld_bios_##load_type:                      /* BIOS area, need to verify PC  */;\
  save_flags()                                                               ;\
  call_lookup_mem_pc_to_r1()              /* r1 = guest PC                 */;\
  movs r2, r1, lsr #14                    /* r2 = High addr bits from PC   */;\
  bne 10f                                 /* Jump to slow handler          */;\
  movs r2, r0, lsr #14                    /* BIOS is only 16 KiB           */;\
  bne 10f                                 /* >= 16 KiB -> open bus         */;\
  ldr r2, [reg_base, #RDMAP_OFF]          /* r2 = read_mem[0]              */;\
  exec_ld_op_##load_type(14)              /* Clear upper bits (14 LSB)     */;\
  restore_flags()                                                            ;\
  bx lr

#if __ARM_ARCH >= 7
#define execute_load_rdmap_slow_stub(load_type)                              ;\
.syntax unified                                                            ;\
.thumb                                                                     ;\
.align 2                                                                   ;\
.thumb_func                                                                ;\
ld_rdmap_slow_##load_type:                                                 ;\
  add.w r2, reg_base, #RDMAP_OFF          /* r2 = memory_map_read          */;\
  lsr.w r1, r0, #15                       /* r1 = page index of address    */;\
  ldr.w r2, [r2, r1, lsl #2]              /* r2 = base addr                */;\
  cbz r2, 2f                              /* Page miss, go slow            */;\
  exec_ld_op_##load_type(15)              /* Pages are 32KB big            */;\
  bx lr                                                                      ;\
2:                                                                         ;\
  save_flags()                                                               ;\
  adr r2, 9f                                                                 ;\
  bx r2                                                                      ;\
.arm                                                                       ;\
.syntax divided                                                            ;\
.align 2
#else
#define execute_load_rdmap_slow_stub(load_type)                              ;\
ld_rdmap_slow_##load_type:                                                   ;\
  save_flags()                                                               ;\
  add r2, reg_base, #RDMAP_OFF            /* r2 = memory_map_read          */;\
  mov r1, r0, lsr #15                     /* r1 = page index of address    */;\
  ldr r2, [r2, r1, lsl #2]                /* r2 = base addr                */;\
  cmp r2, #0                                                                 ;\
  beq 9f                                  /* Page miss, go slow            */;\
  exec_ld_op_##load_type(15)              /* Pages are 32KB big            */;\
  restore_flags()                                                            ;\
  bx lr
#endif

#define execute_load_builder(load_type, albits, load_function)               ;\
                                                                             ;\
execute_load_bios_stub(load_type)                                            ;\
                                                                             ;\
ld_ewram_##load_type:                     /* EWRAM area                    */;\
  add r2, reg_base, #EWRAM_OFF                                               ;\
  exec_ld_op_##load_type(18)              /* Clear upper bits (18 LSB)     */;\
  bx lr                                                                      ;\
                                                                             ;\
ld_iwram_##load_type:                     /* IWRAM area                    */;\
  add r2, reg_base, #(IWRAM_OFF+0x8000)                                      ;\
  exec_ld_op_##load_type(15)              /* Clear upper bits (15 LSB)     */;\
  bx lr                                                                      ;\
                                                                             ;\
ld_ioram_##load_type:                     /* I/O RAM area                  */;\
  save_flags()                            /* cmp trashes the guest flags   */;\
  bic r1, r0, #0xff000000                                                    ;\
  cmp r1, #0x10                                                              ;\
  blo 7f                                                                     ;\
  cmp r1, #0x100                                                             ;\
  blo 9f                                  /* slow path, flags saved        */;\
  cmp r1, #0x110                                                             ;\
  bhs 8f                                                                     ;\
  tst r1, #2                                                                 ;\
  beq 9f                                  /* TM0D..TM3D live timer read    */;\
  b 7f                                                                       ;\
8:                                                                           ;\
  cmp r1, #0x400                                                             ;\
  bhs 9f                                                                     ;\
7:                                                                           ;\
  add r2, reg_base, #IOREG_OFF                                               ;\
  exec_ld_op_##load_type(10)              /* Clear upper bits (10 LSB)     */;\
  restore_flags()                                                            ;\
  bx lr                                                                      ;\
                                                                             ;\
ld_palram_##load_type:                    /* Palette RAM area              */;\
  add r2, reg_base, #PAL_RAM_OFF                                             ;\
  exec_ld_op_##load_type(10)              /* Clear upper bits (10 LSB)     */;\
  bx lr                                                                      ;\
                                                                             ;\
ld_oamram_##load_type:                    /* OAM RAM area                  */;\
  add r2, reg_base, #OAM_RAM_OFF                                             ;\
  exec_ld_op_##load_type(10)              /* Clear upper bits (10 LSB)     */;\
  bx lr                                                                      ;\
                                                                             ;\
/* ROM area: uses generic memory handlers to handle swapping */              ;\
execute_load_rdmap_slow_stub(load_type)                                      ;\
                                                                             ;\
/* ROM/VRAM area: uses generic memory handlers, assumes is mapped */         ;\
ld_rdmap_##load_type:                                                        ;\
  add r2, reg_base, #RDMAP_OFF            /* r2 = memory_map_read          */;\
  mov r1, r0, lsr #15                     /* r1 = page index of address    */;\
  ldr r2, [r2, r1, lsl #2]                /* r2 = base addr                */;\
                                                                             ;\
  exec_ld_op_##load_type(15)              /* Pages are 32KB big            */;\
  bx lr                                                                      ;\
                                                                             ;\
/* Slow load path, for open/unmapped loads                                 */;\
ld_slow_##load_type:                                                         ;\
  save_flags()                                                               ;\
9:                                                                           ;\
  io_cyc_snapshot()                       /* live cycle stamp for timers   */;\
  call_lookup_mem_pc_to_r1()              /* r1 = guest PC                 */;\
10:                                                                          ;\
  str r1, [reg_base, #REG_PC]             /* update PC                     */;\
  call_c_function(load_function)                                             ;\
  restore_flags()                                                            ;\
  bx lr                                   /* return                        */;\


#define load_table_gen(load_type, rdmapfn)                                   ;\
  .long ld_slow_##load_type               /* -1 (for regions above F)      */;\
  .long ld_bios_##load_type               /* 0 BIOS                        */;\
  .long ld_slow_##load_type               /* 1 Bad region                  */;\
  .long ld_ewram_##load_type              /* 2 EWRAM                       */;\
  .long ld_iwram_##load_type              /* 3 IWRAM                       */;\
  .long ld_ioram_##load_type              /* 4 I/O                         */;\
  .long ld_palram_##load_type             /* 5 Palette RAM, via map        */;\
  .long ld_rdmap_##load_type              /* 6 VRAM area                   */;\
  .long ld_oamram_##load_type             /* 7 OAM RAM                     */;\
  .long ld_##rdmapfn##_##load_type        /* 8 ROM, via map                */;\
  .long ld_##rdmapfn##_##load_type        /* 9 ROM, via map                */;\
  .long ld_##rdmapfn##_##load_type        /* A ROM, via map                */;\
  .long ld_##rdmapfn##_##load_type        /* B ROM, via map                */;\
  .long ld_##rdmapfn##_##load_type        /* C ROM, via map                */;\
  .long ld_slow_##load_type               /* D ROM or EEPROM/FLASH         */;\
  .long ld_slow_##load_type               /* E EEPROM/FLASH                */;\
  .long ld_slow_##load_type               /* F Bad region                  */;\

.pool

execute_load_builder(u8,  0, read_memory8  )
execute_load_builder(s8,  0, read_memory8s )
execute_load_builder(u16, 1, read_memory16 )
execute_load_builder(s16, 1, read_memory16s)
execute_load_builder(u32, 2, read_memory32 )

.data
.align 4

defsymbl(st_handler_functions)
  store_lookup_table(8,  ext_store_ignore)
  store_lookup_table(16, ext_store_oam_ram_u16)
  store_lookup_table(32, ext_store_oam_ram_u32)
  store_lookup_table(32_safe, ext_store_oam_ram_u32_safe)
defsymbl(ld_handler_functions)
  load_table_gen(u8,  rdmap)
  load_table_gen(s8,  rdmap)
  load_table_gen(u16, rdmap)
  load_table_gen(s16, rdmap)
  load_table_gen(u32, rdmap)
defsymbl(ld_swap_handler_functions)
  load_table_gen(u8,  rdmap_slow)
  load_table_gen(s8,  rdmap_slow)
  load_table_gen(u16, rdmap_slow)
  load_table_gen(s16, rdmap_slow)
  load_table_gen(u32, rdmap_slow)

.bss
.align 4

defsymbl(iwram)
  .space 0x10000
defsymbl(vram)
  .space 0x18000
defsymbl(ewram)
  .space 0x80000
defsymbl(reg)
  .space 0x100
defsymbl(spsr)
  .space 64        @ 16 entries (cpu.h: spsr[16], indexed by mode & 0xF); STORE_TBL_OFF follows
@ Place lookup tables here for easy access via base_reg too
defsymbl(st_lookup_tables)
  .space 4*17*4   @ store
defsymbl(ld_lookup_tables)
  .space 5*17*4   @ loads
  .space 92       @ Padding for alignment (reg_mode stays at REGMODE_RAM_OFF 0x400)
defsymbl(reg_mode)
  .space 196
  .space 60       @ More padding!
defsymbl(oam_ram)
  .space 0x400
defsymbl(palette_ram)
  .space 0x400
defsymbl(memory_map_read)
  .space 0x8000
defsymbl(io_registers)
  .space 0x400
defsymbl(palette_ram_converted)
  .space 0x400
defsymbl(vram_clean)
  .space 128      @ VRAM_DIRTY_MAP_BYTES (gba_memory.h)

@ Vita and 3DS (and of course mmap) map their own cache sections through some
@ platform-speficic mechanisms.
#if !defined(MMAP_JIT_CACHE) && !defined(VITA) && !defined(_3DS)

@ Make this section executable!
.text
.section .jit,"awx",%nobits
.align 4
defsymbl(rom_translation_cache)
  .space ROM_TRANSLATION_CACHE_SIZE
.size rom_translation_cache, .-rom_translation_cache
defsymbl(ram_translation_cache)
  .space RAM_TRANSLATION_CACHE_SIZE
.size ram_translation_cache, .-ram_translation_cache

#endif

#if defined(__linux__) && defined(__ELF__)
  .section .note.GNU-stack,"",%progbits
#endif

