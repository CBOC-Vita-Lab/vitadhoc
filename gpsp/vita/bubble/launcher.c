/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* launcher.c -- the program of a game's home screen icon (GitHub #14).
 *
 * It says which icon was tapped and starts VitAdhoc:
 *
 *    ux0:data/GBAdhoc/launch/bubble.txt   a copy of this package's
 *                                         vitadhoc.txt (id, game, name)
 *    psgm:play?titleid=GBAD00001&param=bubble:<id>
 *
 * VitAdhoc looks the id up in its own list first (a game that moved is found
 * again there) and in bubble.txt when the list does not know it.  THIS
 * CONTRACT IS FOR GOOD: icons made by one version are started by every later
 * one, and a launcher is never replaced once it is on the home screen.
 *
 * The same two steps as RetroArch's own content launcher (pkg/vita/launcher):
 * a safe program, one call, gone. */
#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <string.h>

#include "screen.h"

#ifndef APP_TITLE_ID
#define APP_TITLE_ID "GBAD00001"
#endif
#define LAUNCH_DIR "ux0:data/GBAdhoc/launch"

unsigned int _newlib_heap_size_user = 1024 * 1024;

static void leave_note(const uint8_t *text, int len)
{
   SceUID f;
   int ok;
   sceIoMkdir("ux0:data", 0777);
   sceIoMkdir("ux0:data/GBAdhoc", 0777);
   sceIoMkdir(LAUNCH_DIR, 0777);
   f = sceIoOpen(LAUNCH_DIR "/bubble.tmp", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
   if (f < 0)
      return;
   ok = sceIoWrite(f, text, (SceSize)len) == len;
   ok &= sceIoClose(f) >= 0;
   sceIoRemove(LAUNCH_DIR "/bubble.txt");
   if (!ok || sceIoRename(LAUNCH_DIR "/bubble.tmp", LAUNCH_DIR "/bubble.txt") < 0)
      sceIoRemove(LAUNCH_DIR "/bubble.tmp");
}

int main(void)
{
   char uri[96], id[10] = "";
   const char *p;
   int len = 0, rc = -1, i;
   uint8_t *note = scr_file("app0:vitadhoc.txt", 4096, &len);

   if (note && (p = strstr((const char *)note, "\nid=")) != NULL)
   {
      snprintf(id, sizeof(id), "%.9s", p + 4);
      leave_note(note, len);
      snprintf(uri, sizeof(uri), "psgm:play?titleid=" APP_TITLE_ID "&param=bubble:%s", id);
      rc = sceAppMgrLaunchAppByUri(0xFFFFF, uri);
      sceKernelDelayThread(1000);
   }
   if (rc < 0 && scr_open() >= 0)
   {
      /* VitAdhoc is not on this console any more: say so, in the words it
       * left here, until a button is pressed (twenty seconds at most) */
      scr_message("app0:message.a2", 220);
      sceKernelDelayThread(500 * 1000);
      for (i = 0; i < 20 * 30; i++)
      {
         SceCtrlData pad;
         memset(&pad, 0, sizeof(pad));
         sceCtrlPeekBufferPositive(0, &pad, 1);
         if (pad.buttons)
            break;
         sceKernelDelayThread(33 * 1000);
      }
   }
   sceKernelExitProcess(0);
   return 0;
}
