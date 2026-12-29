/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors
 * The use of ScePaf and ScePromoterUtil follows VitaShell's
 * package_installer.c, the look at the permissions its init.c, Copyright (C)
 * 2015-2018, TheFloW; written anew for VitAdhoc in 2026. */
/* installer.c -- bubble.bin: puts one icon on the home screen, or takes one
 * of VitAdhoc's own off it, then starts VitAdhoc again.
 *
 * Why a program of its own: the system's installer (ScePromoterUtil) answers
 * only a program with extended permissions ("unsafe homebrew").  VitAdhoc's
 * eboot.bin stays a safe one; this file is the only part of the package that
 * has them, it runs for a second or two when the player asks for an icon, it
 * has no network, and it does nothing but install_core.c.
 *
 * Started with sceAppMgrLoadExec("app0:bubble.bin"); everything it is told and
 * everything it answers is on the card (install_core.h).
 *
 * Enable Unsafe Homebrew off: HENkaku still starts this program, only without
 * the permissions (plugin/kernel.c, parse_headers_patched).  It says so and
 * goes back; the system's installer is not opened then. */
#include <psp2/appmgr.h>
#include <psp2/io/devctl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/promoterutil.h>
#include <psp2/shellutil.h>
#include <psp2/sysmodule.h>
#include <stdio.h>
#include <string.h>

#include "head_bin.h"
#include "install_core.h"
#include "screen.h"

#ifndef APP_TITLE_ID
#define APP_TITLE_ID "GBAD00001"
#endif
#define ROOT "ux0:data/GBAdhoc"

unsigned int _newlib_heap_size_user = 8 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 256 * 1024;

static int g_ready = -1;             /* the installer's service: 0 = up */
static volatile int g_done;

/* VitaShell's test: a program without extended permissions gets exactly this
 * answer (it reads nothing and changes nothing) */
static int op_allowed(void)
{
   return sceIoDevctl("ux0:", 0x3001, NULL, 0, NULL, 0) != (int)0x80010030;
}

static int op_open(void)
{
   static uint32_t arg[] = { 0x180000, 0xFFFFFFFFu, 0xFFFFFFFFu, 1, 0xFFFFFFFFu, 0xFFFFFFFFu };
   int result = -1, rc;
   SceSysmoduleOpt opt;
   opt.flags = sizeof(opt);
   opt.result = &result;
   opt.unused[0] = opt.unused[1] = -1;
   rc = sceSysmoduleLoadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, sizeof(arg), arg, &opt);
   if (rc >= 0)
      rc = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
   if (rc >= 0)
      rc = scePromoterUtilityInit();
   return g_ready = rc < 0 ? rc : 0;
}

static int op_registered(const char *id)
{
   int res = 0;
   return g_ready == 0 && scePromoterUtilityCheckExist(id, &res) >= 0;
}

static int op_promote(const char *pkg)
{
   int rc = g_ready;
   if (rc == 0)
      rc = scePromoterUtilityPromotePkgWithRif(pkg, 1);
   return rc < 0 ? rc : 0;
}

static int op_unpromote(const char *id)
{
   int rc = g_ready;
   if (rc == 0)
      rc = scePromoterUtilityDeletePkg(id);
   return rc < 0 ? rc : 0;
}

static int op_head(const char *pkg, const char *cid)
{
   static uint8_t head[HEAD_BIN_SIZE];
   char path[256];
   FILE *f;
   int ok;
   if (head_bin_make(cid, head) != 0)
      return -1;
   snprintf(path, sizeof(path), "%s/sce_sys/package", pkg);
   sceIoMkdir(path, 0777);
   snprintf(path, sizeof(path), "%s/sce_sys/package/head.bin", pkg);
   if (!(f = fopen(path, "wb")))
      return -2;
   ok = fwrite(head, 1, sizeof(head), f) == sizeof(head);
   ok &= fclose(f) == 0;
   return ok ? 0 : -3;
}

static int work(SceSize n, void *arg)
{
   static const bi_ops ops = { ROOT, "ux0:app", APP_TITLE_ID, op_allowed, op_open,
                               op_registered, op_promote, op_unpromote, op_head };
   (void)n;
   if (*(const int *)arg)
      bi_check(&ops);
   else
      (void)bi_run(&ops);
   if (g_ready == 0)
      (void)scePromoterUtilityExit();
   g_done = 1;
   return sceKernelExitDeleteThread(0);
}

int main(void)
{
   const char *argv[] = { "--from-bubble", NULL };
   int check = bi_check_asked(ROOT);   /* the app's dry run: no words, no bar */
   unsigned t = 0;
   int locked;
   SceUID th;

   /* the PS button waits: the installer must not lose its caller half way */
   sceShellUtilInitEvents(0);
   locked = sceShellUtilLock(SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN) >= 0;
   if (scr_open() >= 0 && !check)
      scr_message(ROOT "/bubble/wait.a2", 220);
   th = sceKernelCreateThread("bubble", work, 0x10000100, 256 * 1024, 0, 0, NULL);
   if (th < 0 || sceKernelStartThread(th, sizeof(check), &check) < 0)
      g_done = 1;
   while (!g_done)
   {
      const int w = 320, x = (int)(t * 6 % (unsigned)(w + 80)) - 80;
      sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
      if (!check)
      {
         scr_rect((SCR_W - w) / 2, 330, w, 6, 0xFF3A2A22u);
         scr_rect((SCR_W - w) / 2 + (x < 0 ? 0 : x), 330,
                  x < 0 ? 80 + x : x + 80 > w ? w - x : 80, 6, 0xFFEFF471u);
      }
      sceDisplayWaitVblankStart();
      /* two minutes without an end: give the PS button back */
      if (++t == 60 * 120 && locked)
      {
         sceShellUtilUnlock(SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN);
         locked = 0;
      }
   }
   if (locked)
      sceShellUtilUnlock(SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN);
   sceAppMgrLoadExec("app0:eboot.bin", (char *const *)argv, NULL);
   sceKernelExitProcess(0);
   return 0;
}
