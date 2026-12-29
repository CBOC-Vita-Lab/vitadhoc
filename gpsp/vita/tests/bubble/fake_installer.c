/* SPDX-License-Identifier: MIT OR GPL-2.0-or-later
 * Copyright (c) 2026 VitAdhoc contributors */
/* fake_installer.c -- bubble.bin on the test machine: the real install_core.c
 * over a pretend system, where a title is a folder in APPS.
 *     fake_installer ROOT APPS [refuse|off|noservice]     (or the dry run, when the app asked for one) */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bubble/head_bin.h"
#include "bubble/install_core.h"
#include "bubble_pkg.h"

static char g_apps[600], g_root[600];
static int g_refuse, g_off, g_noservice;

static int allowed(void) { return !g_off; }
static int open_it(void) { return g_noservice ? (int)0x80800001 : 0; }

static int registered(const char *id)
{
   char p[700];
   struct stat st;
   snprintf(p, sizeof(p), "%s/%s", g_apps, id);
   return stat(p, &st) == 0;
}
static int promote(const char *pkg)
{
   char p[900], id[16];
   size_t len;
   uint8_t *sfo;
   if (g_refuse)
      return (int)0x80101234;
   snprintf(p, sizeof(p), "%s/sce_sys/param.sfo", pkg);
   sfo = bub_file_get(p, 8192, &len);
   if (!sfo || bub_sfo_get(sfo, len, "TITLE_ID", id, sizeof(id)) != 0)
      return -1;
   snprintf(p, sizeof(p), "%s/%s", g_apps, id);
   return rename(pkg, p);
}
static int unpromote(const char *id)
{
   char p[700];
   snprintf(p, sizeof(p), "%s/%s", g_apps, id);
   bub_stage_clean(p);
   return registered(id) ? -1 : 0;
}
static int head(const char *pkg, const char *cid)
{
   uint8_t h[HEAD_BIN_SIZE];
   char p[900];
   snprintf(p, sizeof(p), "%s/sce_sys/package", pkg);
   mkdir(p, 0777);
   strcat(p, "/head.bin");
   return head_bin_make(cid, h) == 0 ? bub_file_put(p, h, sizeof(h)) : -1;
}

int main(int argc, char **argv)
{
   const bi_ops o = { g_root, g_apps, "GBAD00001", allowed, open_it, registered, promote, unpromote, head };
   if (argc < 3)
      return 2;
   snprintf(g_root, sizeof(g_root), "%s", argv[1]);
   snprintf(g_apps, sizeof(g_apps), "%s", argv[2]);
   g_refuse = argc > 3 && !strcmp(argv[3], "refuse");
   g_off = argc > 3 && !strcmp(argv[3], "off");
   g_noservice = argc > 3 && !strcmp(argv[3], "noservice");
   if (bi_check_asked(g_root))
      return bi_check(&o), 0;
   return bi_run(&o) != 0;
}
