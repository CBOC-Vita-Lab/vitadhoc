/* ui_vita_bubble.h -- Home screen icon: a bubble of its own for a game
 * (GitHub #14).
 *
 * Included by psp/ui_psp.c under -DVITA just after ui_vita_cover.h, whose
 * picture loading it shares.  One page for the game picked in the list, from
 * Settings > LIBRARY > Home screen icon or the Home's house button: the icon
 * as it will look, and one row, Add or Remove.  The work is bubble_app.h's;
 * bubble.bin does the installing and comes back to the list
 * (ui_host_bubble_go, main_vita.c).
 */
#ifndef UI_VITA_BUBBLE_H
#define UI_VITA_BUBBLE_H

#include "bubble_app.h"

#define BB_ICON 128

static struct
{
   int      rom, has, busy;           /* busy: 1 the plate is shown, 2 work   */
   char     path[PSP_FILE_PATH_CAP], title[BUB_TITLE_CAP], note[160];
   vs_img  *icon;
} g_bb;

/* What the pictures are made from: the game's cover, else its own latest
 * picture, else the console's cartridge. */
static void bb_art(const char *rom_dir, bub_art_in *in)
{
   const ui_skin *sk = &SKIN_DARK[g_pcfg.console >= 0 && g_pcfg.console < FE_CONSOLE_COUNT
                                  ? g_pcfg.console : 0];
   const size_t sl = ui_rom_stem_length(g_roms[g_bb.rom].base);
   int stride = 0, i;

   memset(in, 0, sizeof(*in));
   memset(g_cv.stem, 0, sizeof(g_cv.stem));
   g_cv.rom = g_bb.rom;
   g_cv.tex_ok = 0;
   if (sl && sl < sizeof(g_cv.stem))
   {
      memcpy(g_cv.stem, g_roms[g_bb.rom].base, sl);
      cv_preview(NULL);
      if (!g_cv.tex_ok)
      {
         cv_find_shot(rom_dir);
         if (g_cv.have_shot)
            cv_preview(g_cv.shot_path);
      }
   }
   if (g_cv.tex_ok)
   {
      in->art = g_cv.tex;
      in->stride = ART_TEX_W;
      in->w = g_cv.tw;
      in->h = g_cv.th;
   }
   in->title = g_bb.title;
   in->console = sk->full;
   in->badge = sk->id;
   for (i = 0; i < 3; i++)
      in->pal[i] = sk->pal[i];
   in->glyph = vs_icon_bits(VS_I_CART, &stride);
   in->glyph_stride = stride;
}

static void bb_icon_make(const bub_art_in *in)
{
   uint8_t *rgb = (uint8_t *)malloc(BB_ICON * BB_ICON * 3);
   uint32_t *px = (uint32_t *)malloc(BB_ICON * BB_ICON * 4);
   int i;
   if (rgb && px)
   {
      bub_art_icon(in, rgb);
      for (i = 0; i < BB_ICON * BB_ICON; i++)
         px[i] = 0xFF000000u | (uint32_t)rgb[i * 3 + 2] << 16 |
                 (uint32_t)rgb[i * 3 + 1] << 8 | rgb[i * 3];
      hm_round(px, BB_ICON, BB_ICON / 2);
      if (!g_bb.icon)
         g_bb.icon = vs_img_new(BB_ICON, BB_ICON);
      if (g_bb.icon)
         vs_img_set(g_bb.icon, px, BB_ICON);
   }
   free(rgb);
   free(px);
}

/* Add or remove, then bubble.bin.  Comes back only when that did not start. */
static void bb_go(const char *rom_dir)
{
   char wait[BUB_TITLE_CAP + 80];
   int rc;
   if (g_bb.has)
   {
      snprintf(wait, sizeof(wait), tr("bubble.removing"), g_bb.title);
      rc = bubble_remove(NULL, g_bb.path, wait);
   }
   else
   {
      bub_art_in in;
      bb_art(rom_dir, &in);
      snprintf(wait, sizeof(wait), tr("bubble.adding"), g_bb.title);
      rc = bubble_add(g_bb.path, &in, wait, tr("bubble.vitadhoc_is_not_installed"));
   }
   fe_evt("bubble_%s rc=%d icons=%d rom=%s", g_bb.has ? "remove" : "add", rc,
          bubble_count(), g_bb.path);
   if (rc == BUBBLE_READY)
   {
      /* back to this game in the list afterwards */
      (void)pcfg_remember_rom(g_roms[g_bb.rom].name);
      ui_host_bubble_go();
      bubble_cancel();
      snprintf(g_bb.note, sizeof(g_bb.note), "%s", tr("notice.the_installer_was_not_allowed"));
   }
   else if (rc == BUBBLE_E_MAX)
      snprintf(g_bb.note, sizeof(g_bb.note), tr("bubble.that_is_the_most"), BUB_MAX);
   else
      snprintf(g_bb.note, sizeof(g_bb.note), "%s",
               rc == BUBBLE_E_SPACE  ? tr("bubble.the_memory_card_is_too_full")
               : rc == BUBBLE_E_NAME ? tr("bubble.that_file_name_cannot_have_one")
                                     : tr("bubble.the_icon_could_not_be_written"));
   g_bb.has = bubble_has(g_bb.path);
}

/* One frame.  Returns 1 to leave. */
static int bb_screen(unsigned edges, const char *rom_dir)
{
   static int one;                    /* the only row, for the finger */
   char nm[160], b[100];

   if (g_bb.busy == 2)
   {
      g_bb.busy = 0;
      bb_go(rom_dir);
   }
   else if (g_bb.busy)
      g_bb.busy = 2;                  /* the plate has been on screen */
   else
   {
      if (edges)
         g_bb.note[0] = '\0';
      (void)tch_rows(&one, &edges);
      if (edges & PSP_CTRL_CIRCLE)
         return 1;
      if (edges & PSP_CTRL_CROSS)
         g_bb.busy = 1;
   }

   ov_backdrop(OV_SCRIM_DENSE);
   snprintf(nm, sizeof(nm), "%s", g_bb.title);
   clip_title(nm, 300);
   vw_head(nm, tr("bubble.home_screen_icon"));
   vid_text(22, 48, g_bb.has ? tr("bubble.on_the_home_screen") : tr("bubble.not_on_the_home_screen"),
            g_bb.has ? C_VALUE : C_DIM);
   vw_row_h(0, 80, 290, 30, 1, 1, g_bb.has ? tr("bubble.remove") : tr("bubble.add"), "");
   {
      int y = vw_wrap(22, 118, 290, g_bb.has ? tr("bubble.your_game_and_its_saves_stay")
                                             : tr("bubble.a_tap_on_it_opens_this_game"), C_DIM, 4);
      vw_wrap(22, y + 6, 290, tr("bubble.vitadhoc_closes_for_a_moment"), C_DIM, 2);
   }
   if (g_bb.icon)
   {
      /* as the home screen shows it: round, its name under it */
      vs_shadow(700, 128, 160, 160, 80, 26, VS_HEX(0x000000, 130));
      vs_img_draw(g_bb.icon, 700, 124, 160, 160, 0xFFFFFFFFu, 1);
      vs_ring(780, 204, 80, 3, VS_HEX(0xFFFFFF, 90));
      snprintf(b, sizeof(b), "%s", g_bb.title);
      vs_text_fit(VS_CAPTION, b, 250);
      vs_text_c(VS_CAPTION, 780, 300, b, VS_HEX(0xF5F7FC, 255));
   }
   if (g_bb.busy)
      vw_plate(g_bb.has ? tr("bubble.one_moment") : tr("bubble.making_the_icon"));
   else if (g_bb.note[0])
      vw_plate(g_bb.note);
   else
      footer(g_bb.has ? tr("hint.x_remove_o_back") : tr("hint.x_add_o_back"));
   return 0;
}

/* Runs the page until the player leaves it.  `rom`: a g_roms index. */
static void ui_bubble_run(const char *rom_dir, int rom)
{
   bub_art_in in;
   memset(&g_bb, 0, sizeof(g_bb));
   g_bb.rom = rom;
   if (psp_rom_path_join(g_bb.path, sizeof(g_bb.path), rom_dir, g_roms[rom].name) != 0)
   {
      osd_toast(tr("toast.rom_path_is_too_long"));
      return;
   }
   {
      char name[200];
      rom_display_name(&g_roms[rom], name, sizeof(name), 1);
      bub_title(name, g_bb.title, sizeof(g_bb.title));
   }
   g_bb.has = bubble_has(g_bb.path);
   cover_init(g_dir_base);
   browse_backdrop_take();
   g_ov_browse = 1;
   bb_art(rom_dir, &in);
   bb_icon_make(&in);
   fe_evt("ui_screen name=bubble from=browser has=%d icons=%d art=%dx%d rom=%s",
          g_bb.has, bubble_count(), in.w, in.h, g_bb.path);
   g_prev_pad = 0xFFFFFFFFu;
   while (g_running && !g_sh_quit)
   {
      SceCtrlData pd;
      unsigned edges, pad;
      int leave;
      sceCtrlPeekBufferPositive(&pd, 1);
      pad = ui_demo_running() ? demo_pad() : pd.Buttons;
      edges = vita_frame_begin(&pad);
      browser_demo(++g_bframe, &edges);
      vid_overlay_begin(1);
      leave = bb_screen(edges, rom_dir);
      vid_overlay_end();
      if (leave)
         break;
      osd_draw();
      demo_dump_flush();
      sceDisplayWaitVblankStart();
      vid_swap();
   }
   vs_img_free(g_bb.icon);
   g_bb.icon = NULL;
   cv_tex_free();
   g_ov_browse = 0;
   vid_ambient_drop();
   g_prev_pad = 0xFFFFFFFFu;
}

/* From the game list (the Home's house button). */
static void ui_bubble_enter(const char *rom_dir, int rom)
{
   md_pause();
   if (g_ui_home)
      home_modal_enter();
   ui_bubble_run(rom_dir, rom);
   if (g_ui_home)
      home_modal_leave(0);
   md_resume();
}

/* Settings > Home screen icon's value for a game: 1 none, 2 it has one. */
static int ui_bubble_row(const char *rom_dir, int rom)
{
   char path[PSP_FILE_PATH_CAP];
   if (psp_rom_path_join(path, sizeof(path), rom_dir, g_roms[rom].name) != 0)
      return 0;
   return bubble_has(path) ? 2 : 1;
}

#endif /* UI_VITA_BUBBLE_H */
