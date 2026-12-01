/* Cygne
 *
 * Copyright notice for this file:
 *  Copyright (C) 2002 Dox dox@space.pl
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include <string.h>
#if defined(__ARM_NEON) && !defined(MSB_FIRST)
#include <arm_neon.h>
#endif

#include "wswan.h"
#include "gfx.h"
#include "interrupt.h"
#include "wswan-memory.h"
#include "sound.h"
#include "v30mz.h"
#include "rtc.h"
#include "comm.h"
#include "../video.h"
#include "../state_inline.h"

extern const uint8 *wsGetTilePtr(uint32 number, uint32 line, int flipv, int fliph, int bank);
extern uint8 wsTCache[512*64];
extern uint8 wsTCache2[512*64];
extern uint8 wsTCacheFlipped[512*64];
extern uint8 wsTCacheFlipped2[512*64];
extern uint8 wsTCacheUpdate[512];
extern uint8 wsTCacheUpdate2[512];

static INLINE const uint8 *wsGetTilePtrFast(uint32 number, uint32 line, int flipv, int fliph, int bank)
{
   if((!bank) || (!(wsVMode & 0x07)))
   {
      if(__builtin_expect(wsTCacheUpdate[number], 1))
      {
         if(flipv)
            line = 7 - line;
         return (fliph ? wsTCacheFlipped : wsTCache) + ((number << 6) | (line << 3));
      }
   }
   else
   {
      if(__builtin_expect(wsTCacheUpdate2[number], 1))
      {
         if(flipv)
            line = 7 - line;
         return (fliph ? wsTCacheFlipped2 : wsTCache2) + ((number << 6) | (line << 3));
      }
   }
   return wsGetTilePtr(number, line, flipv, fliph, bank);
}

static uint32 wsMonoPal[16][4];
static uint32 wsColors[8];
static uint8  wsMonoCol[16][4];
static uint8  wsMonoColFG[16][4];
static uint32 wsCols[16][16];
static uint16 wsColsRGB[16][16];

static uint32 ColorMapG[16];
static uint16 ColorMapG16[16];
static uint32 ColorMap[4096];
static uint32 LayerEnabled;

static uint8 wsLine;                 /*current scanline*/

static uint8 SpriteTable[2][0x80][4];
static uint32 SpriteCountCache[2];
static bool FrameWhichActive;
static int16 spr_head[144];
static int16 spr_next[1024];
static uint8 spr_node[1024];

static void wsRebuildMonoCol(void)
{
   unsigned p, i;
   for(p = 0; p < 16; p++)
      for(i = 0; i < 4; i++)
      {
         uint8 c = (uint8)wsColors[wsMonoPal[p][i] & 7];
         wsMonoCol[p][i] = c;
         wsMonoColFG[p][i] = c | 0x10;
      }
}

static void wsRebuildSpriteLines(void)
{
   int count = (int)SpriteCountCache[FrameWhichActive];
   int h, pool = 0;
   memset(spr_head, -1, sizeof(spr_head));
   if(count > 0x80)
      count = 0x80;
   for(h = 0; h < count; h++)
   {
      int xs = SpriteTable[FrameWhichActive][h][3];
      int ysx = SpriteTable[FrameWhichActive][h][2];
      int ys, y0, y1, y;
      if(xs >= 249)
         xs -= 256;
      if(xs >= 224)
         continue;
      ys = (ysx > 150) ? (int8)ysx : ysx;
      y0 = ys < 0 ? 0 : ys;
      y1 = ys + 7;
      if(y1 > 143)
         y1 = 143;
      for(y = y0; y <= y1; y++)
      {
         spr_node[pool] = (uint8)h;
         spr_next[pool] = spr_head[y];
         spr_head[y] = (int16)pool++;
      }
   }
}
static uint8 DispControl;
static uint8 BGColor;
static uint8 LineCompare;
static uint8 SPRBase;
static uint8 SpriteStart, SpriteCount;
static uint8 FGBGLoc;
static uint8 FGx0, FGy0, FGx1, FGy1;
static uint8 SPRx0, SPRy0, SPRx1, SPRy1;

static uint8 BGXScroll, BGYScroll;
static uint8 FGXScroll, FGYScroll;
static uint8 LCDControl, LCDIcons;
static uint8 LCDVtotal;

static uint8 BTimerControl;
static uint16 HBTimerPeriod;
static uint16 VBTimerPeriod;

static uint16 HBCounter, VBCounter;
static uint8 VideoMode;

void WSwan_GfxInit(void)
{
   LayerEnabled = 7; /* BG, FG, sprites */
}

static void wsRebuildColsRGB(void)
{
   unsigned u0, u1;
   for(u0 = 0; u0 < 16; u0++)
      for(u1 = 0; u1 < 16; u1++)
         wsColsRGB[u0][u1] = (uint16)ColorMap[wsCols[u0][u1] & 0xFFF];
}

void WSwan_GfxWSCPaletteRAMWrite(uint32 ws_offset, uint8 data)
{
   uint32 pal_idx, col_idx, col12;
   (void)data;
   ws_offset=(ws_offset&0xfffe)-0xfe00;
   pal_idx = (ws_offset >> 1) >> 4;
   col_idx = (ws_offset >> 1) & 15;
   col12 = wsRAM[ws_offset+0xfe00] | ((wsRAM[ws_offset+0xfe01]&0x0f) << 8);
   wsCols[pal_idx][col_idx] = col12;
   wsColsRGB[pal_idx][col_idx] = (uint16)ColorMap[col12];
}

void WSwan_GfxWrite(uint32 A, uint8 V)
{
   if(A >= 0x1C && A <= 0x1F)
   {
      wsColors[(A - 0x1C) * 2 + 0] = 0xF - (V & 0xf);
      wsColors[(A - 0x1C) * 2 + 1] = 0xF - (V >> 4);
      wsRebuildMonoCol();
   }
   else if(A >= 0x20 && A <= 0x3F)
   {
      unsigned p = (A - 0x20) >> 1;
      unsigned i0 = ((A & 0x1) << 1);
      uint8 c0, c1;
      wsMonoPal[p][i0 + 0] = V & 7;
      wsMonoPal[p][i0 | 1] = (V >> 4) & 7;
      c0 = (uint8)wsColors[V & 7];
      c1 = (uint8)wsColors[(V >> 4) & 7];
      wsMonoCol[p][i0 + 0] = c0;
      wsMonoCol[p][i0 | 1] = c1;
      wsMonoColFG[p][i0 + 0] = c0 | 0x10;
      wsMonoColFG[p][i0 | 1] = c1 | 0x10;
   }
   else switch(A)
   {
      case 0x00: DispControl = V; break;
      case 0x01: BGColor = V; break;
      case 0x03: LineCompare = V; break;
      case 0x04: SPRBase = V & 0x3F; break;
      case 0x05: SpriteStart = V; break;
      case 0x06: SpriteCount = V; break;
      case 0x07: FGBGLoc = V; break;
      case 0x08: FGx0 = V; break;
      case 0x09: FGy0 = V; break;
      case 0x0A: FGx1 = V; break;
      case 0x0B: FGy1 = V; break;
      case 0x0C: SPRx0 = V; break;
      case 0x0D: SPRy0 = V; break;
      case 0x0E: SPRx1 = V; break;
      case 0x0F: SPRy1 = V; break;
      case 0x10: BGXScroll = V; break;
      case 0x11: BGYScroll = V; break;
      case 0x12: FGXScroll = V; break;
      case 0x13: FGYScroll = V; break;

      case 0x14: LCDControl = V; break;
      case 0x15: LCDIcons = V; break;
      case 0x16: LCDVtotal = V; break;
      case 0x60: VideoMode = V; wsSetVideo(V>>5, false);  break;

      case 0xa2: BTimerControl = V;  break;
      case 0xa4: HBTimerPeriod &= 0xFF00; HBTimerPeriod |= (V << 0); break;
      case 0xa5: HBTimerPeriod &= 0x00FF; HBTimerPeriod |= (V << 8); HBCounter = HBTimerPeriod; break;
      case 0xa6: VBTimerPeriod &= 0xFF00; VBTimerPeriod |= (V << 0); break;
      case 0xa7: VBTimerPeriod &= 0x00FF; VBTimerPeriod |= (V << 8); VBCounter = VBTimerPeriod; break;
   }
}

uint8 WSwan_GfxRead(uint32 A)
{
   if(A >= 0x1C && A <= 0x1F)
   {
      uint8 ret = 0;

      ret |= 0xF - wsColors[(A - 0x1C) * 2 + 0];
      ret |= (0xF - wsColors[(A - 0x1C) * 2 + 1]) << 4;

      return(ret);
   }
   else if(A >= 0x20 && A <= 0x3F)
      return wsMonoPal[(A - 0x20) >> 1][((A & 0x1) << 1) + 0] | (wsMonoPal[(A - 0x20) >> 1][((A & 0x1) << 1) | 1] << 4);
   else switch(A)
   {
      case 0x00: return(DispControl);
      case 0x01: return(BGColor);
      case 0x02: return(wsLine);
      case 0x03: return(LineCompare);
      case 0x04: return(SPRBase);
      case 0x05: return(SpriteStart);
      case 0x06: return(SpriteCount);
      case 0x07: return(FGBGLoc);
      case 0x08: return(FGx0);
      case 0x09: return(FGy0);
      case 0x0A: return(FGx1);
      case 0x0B: return(FGy1);
      case 0x0C: return(SPRx0);
      case 0x0D: return(SPRy0);
      case 0x0E: return(SPRx1);
      case 0x0F: return(SPRy1);
      case 0x10: return(BGXScroll);
      case 0x11: return(BGYScroll);
      case 0x12: return(FGXScroll);
      case 0x13: return(FGYScroll);
      case 0x14: return(LCDControl);
      case 0x15: return(LCDIcons);
      case 0x16: return(LCDVtotal);
      case 0x60: return(VideoMode);
      case 0xa0: return(wsc ? 0x87 : 0x85);
      case 0xa2: return(BTimerControl);
      case 0xa4: return((HBTimerPeriod >> 0) & 0xFF);
      case 0xa5: return((HBTimerPeriod >> 8) & 0xFF);
      case 0xa6: return((VBTimerPeriod >> 0) & 0xFF);
      case 0xa7: return((VBTimerPeriod >> 8) & 0xFF);
      case 0xa8: return((HBCounter >> 0) & 0xFF);
      case 0xa9: return((HBCounter >> 8) & 0xFF);
      case 0xaa: return((VBCounter >> 0) & 0xFF);
      case 0xab: return((VBCounter >> 8) & 0xFF);
      default: break;
   }

   return 0;
}

bool wsExecuteLine(MDFN_Surface *surface, bool skip)
{
   bool ret = false;

   if(wsLine < 144)
   {
      if(!skip)
      {
         switch(surface->depth)
         {
            case 15:
            case 16:
               wsScanline(surface->pixels + wsLine * surface->pitch, surface->depth);
               break;

            case 24:
               wsScanline(surface->pixels + wsLine * surface->pitch * 2, surface->depth);
               break;
         }
      }
   }

   Comm_Process();
   if(__builtin_expect(SoundDMAControl & 0x80, 0))
      WSwan_CheckSoundDMA();

   /* Update sprite data table
    * Note: it's at 142 actually 
    * but it doesn't "update" until next frame */
   if(wsLine == 142)
   {
      SpriteCountCache[!FrameWhichActive] = SpriteCount;

      if(SpriteCountCache[!FrameWhichActive] > 0x80)
         SpriteCountCache[!FrameWhichActive] = 0x80;

      memcpy(SpriteTable[!FrameWhichActive], &wsRAM[(SPRBase << 9) + (SpriteStart << 2)], SpriteCountCache[!FrameWhichActive] << 2);
   }

   else if(wsLine == 144)
   {
      FrameWhichActive = !FrameWhichActive;
      wsRebuildSpriteLines();
      ret = true;
      WSwan_Interrupt(WSINT_VBLANK);

      if(VBCounter && (BTimerControl & 0x04))
      {
         VBCounter--;
         if(!VBCounter)
         {
            if(BTimerControl & 0x08) /* loop */
               VBCounter = VBTimerPeriod;
            WSwan_Interrupt(WSINT_VBLANK_TIMER);
         }
      }
   }


   if(HBCounter && (BTimerControl & 0x01))
   {
      HBCounter--;
      if(!HBCounter)
      {
         /* Loop mode? */
         if(BTimerControl & 0x02)
            HBCounter = HBTimerPeriod;
         WSwan_Interrupt(WSINT_HBLANK_TIMER);
      }
   }

   v30mz_execute(128);
   if(__builtin_expect(SoundDMAControl & 0x80, 0))
      WSwan_CheckSoundDMA();


#define MAX(a,b) ((a >= b) ? a : b)


   v30mz_execute(96);
   /* wsLine is 0..255 and vtotal is 145..256, so next <= 256 < 2 * vtotal. */
   {
      uint32 vtotal = (uint32)MAX(144, LCDVtotal) + 1;
      uint32 next = (uint32)wsLine + 1;
      wsLine = (uint8)(next >= vtotal ? next - vtotal : next);
   }
   if(wsLine == LineCompare)
      WSwan_Interrupt(WSINT_LINE_HIT);

   v30mz_execute(32);
   WSwan_RTCClock(256);

   return(ret);
}

void WSwan_SetLayerEnableMask(uint64 mask)
{
   LayerEnabled = mask;
}

#define LERP_MONO_PALETTE_COLOR(start, end, offset) (uint32)(((float)(((15 - offset) * start) + (offset * end)) / 15.0f) + 0.5f)

void WSwan_SetMonoPalette(int depth, uint32 mono_start, uint32 mono_end)
{
   unsigned i;

   uint32 r_start = (mono_start >> 16) & 0xFF;
   uint32 g_start = (mono_start >>  8) & 0xFF;
   uint32 b_start = (mono_start      ) & 0xFF;

   uint32 r_end   = (mono_end   >> 16) & 0xFF;
   uint32 g_end   = (mono_end   >>  8) & 0xFF;
   uint32 b_end   = (mono_end        ) & 0xFF;

   for(i = 0; i < 16; i++)
   {
      uint32 neo_r = LERP_MONO_PALETTE_COLOR(r_start, r_end, i);
      uint32 neo_g = LERP_MONO_PALETTE_COLOR(g_start, g_end, i);
      uint32 neo_b = LERP_MONO_PALETTE_COLOR(b_start, b_end, i);

      switch(depth)
      {
         case 15: ColorMapG[i] = MAKECOLOR_15(neo_r, neo_g, neo_b, 0); break;
#if defined(ABGR1555)
         case 16: ColorMapG[i] = MAKECOLOR_15_1(neo_r, neo_g, neo_b, 0); break;
#else
         case 16: ColorMapG[i] = MAKECOLOR_16(neo_r, neo_g, neo_b, 0); break;
#endif
         case 24: ColorMapG[i] = MAKECOLOR_24(neo_r, neo_g, neo_b, 0); break;
      }
      ColorMapG16[i] = (uint16)ColorMapG[i];
   }
}

void WSwan_SetPixelFormat(int depth, uint32 mono_start, uint32 mono_end)
{
   unsigned r, g, b;
   for(r = 0; r < 16; r++)
      for(g = 0; g < 16; g++)
         for(b = 0; b < 16; b++)
         {
            uint32 neo_r, neo_g, neo_b;

            neo_r = r * 17;
            neo_g = g * 17;
            neo_b = b * 17;

            switch(depth)
            {
               case 15: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_15(neo_r, neo_g, neo_b, 0); break;
#if defined(ABGR1555)
               case 16: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_15_1(neo_r, neo_g, neo_b, 0); break;
#else
               case 16: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_16(neo_r, neo_g, neo_b, 0); break;
#endif
               case 24: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_24(neo_r, neo_g, neo_b, 0); break;
            }
         }

   wsRebuildColsRGB();
   WSwan_SetMonoPalette(depth, mono_start, mono_end);
}

/* Draw active sprites for the current scanline; use_win is a compile-time
 * constant per specialization so !(DispControl & 0x08) needs no in_window
 * fill or per-pixel branch. */
static inline void wsDrawSprites(uint8 *b_bg, uint8 *b_bg_pal, int vmode,
                                 bool use_win, const bool *in_window)
{
   int node;

   for(node = spr_head[wsLine]; node >= 0; node = spr_next[node])
   {
      int h = spr_node[node];
      int ts = SpriteTable[FrameWhichActive][h][0];
      int as = SpriteTable[FrameWhichActive][h][1];
      int ysx = SpriteTable[FrameWhichActive][h][2];
      int xs = SpriteTable[FrameWhichActive][h][3];
      int ys;
      uint32 palette = ((as >> 1) & 0x7);
      const bool win_inv = (as & 0x10) != 0;
      const uint8 *tile_row;
      uint8 *dst;

      if(xs >= 249) xs -= 256;
      ys = wsLine - ((ysx > 150) ? (int8)ysx : ysx);

      ts |= (as & 1) << 8;
      tile_row = wsGetTilePtrFast(ts, ys, as & 0x80, as & 0x40, 0);
      dst = b_bg + xs + 7;

      if(vmode)
      {
         uint8 *pdst = b_bg_pal + xs + 7;
         if(vmode & 0x2)
         {
            int x;
            for(x = 0; x < 8; x++)
               if(tile_row[x])
               {
                  if((as & 0x20) || !(dst[x] & 0x10))
                  {
                     if(!use_win || (in_window[7 + xs + x] != win_inv))
                     {
                        dst[x] = tile_row[x] | (dst[x] & 0x10);
                        pdst[x] = 8 + palette;
                     }
                  }
               }
         }
         else
         {
            int x;
            for(x = 0; x < 8; x++)
               if(tile_row[x] || !(palette & 0x4))
               {
                  if((as & 0x20) || !(dst[x] & 0x10))
                  {
                     if(!use_win || (in_window[7 + xs + x] != win_inv))
                     {
                        dst[x] = tile_row[x] | (dst[x] & 0x10);
                        pdst[x] = 8 + palette;
                     }
                  }
               }
         }
      }
      else
      {
         const uint8 *mp = wsMonoCol[8 + palette];
         int x;
         for(x = 0; x < 8; x++)
            if(tile_row[x] || !(palette & 4))
            {
               if((as & 0x20) || !(dst[x] & 0x10))
               {
                  if(!use_win || (in_window[7 + xs + x] != win_inv))
                     dst[x] = mp[tile_row[x]] | (dst[x] & 0x10);
               }
            }
      }
   }
}

/* Draw FG layer for the current scanline; use_win is a compile-time constant
 * per specialization so windowtype == 0 needs no in_window fill or per-pixel check. */
static inline void wsDrawFG(uint8 *b_bg, uint8 *b_bg_pal, int vmode,
                            uint32 start_tile_n, uint32 map_a,
                            uint32 startindex, uint32 adrbuf,
                            bool use_win, const bool *in_window)
{
   uint32 t;
   for(t = 0; t < 29; t++)
   {
      uint32 b1 = wsRAM[map_a + (startindex << 1)];
      uint32 b2 = wsRAM[map_a + (startindex << 1) + 1];
      uint32 palette = (b2 >> 1) & 15;
      const uint8 *tile_row;
      uint8 *dst = b_bg + adrbuf;
      b2 = (b2 << 8) | b1;
      tile_row = wsGetTilePtrFast(b2 & 0x1ff, start_tile_n & 7, b2 & 0x8000, b2 & 0x4000, b2 & 0x2000);

      if(vmode)
      {
         uint8 *pdst = b_bg_pal + adrbuf;
         if(vmode & 0x2)
         {
            int x;
            for(x = 0; x < 8; x++)
            {
               if(tile_row[x] && (!use_win || in_window[adrbuf + x]))
               {
                  dst[x] = tile_row[x] | 0x10;
                  pdst[x] = palette;
               }
            }
         }
         else if(!use_win && !(palette & 0x4))
         {
            int x;
            for(x = 0; x < 8; x++)
               dst[x] = tile_row[x] | 0x10;
            memset(pdst, (uint8)palette, 8);
         }
         else
         {
            int x;
            for(x = 0; x < 8; x++)
            {
               if((tile_row[x] || !(palette & 0x4)) && (!use_win || in_window[adrbuf + x]))
               {
                  dst[x] = tile_row[x] | 0x10;
                  pdst[x] = palette;
               }
            }
         }
      }
      else
      {
         const uint8 *mp = wsMonoColFG[palette];
         if(!use_win && !(palette & 4))
         {
            dst[0] = mp[tile_row[0]]; dst[1] = mp[tile_row[1]];
            dst[2] = mp[tile_row[2]]; dst[3] = mp[tile_row[3]];
            dst[4] = mp[tile_row[4]]; dst[5] = mp[tile_row[5]];
            dst[6] = mp[tile_row[6]]; dst[7] = mp[tile_row[7]];
         }
         else
         {
            int x;
            for(x = 0; x < 8; x++)
               if((tile_row[x] || !(palette & 4)) && (!use_win || in_window[adrbuf + x]))
                  dst[x] = mp[tile_row[x]];
         }
      }
      adrbuf += 8;
      startindex = (startindex + 1) & 31;
   }
}

void wsScanline(uint16 *target, int depth)
{
   uint32		start_tile_n,map_a,startindex,adrbuf,b1,b2,j,t,l;
   uint8		b_bg[256];
   uint8		b_bg_pal[256];

   if(!wsVMode)
      /* Mono mode: BGColor selects one of the eight pool colors
       * (ports 0x1C-0x1F). Upstream indexes wsColors[8] with the
       * full low nibble, reading out of bounds when bit 3 is set;
       * mask to the pool's actual 3-bit range. */
      memset(b_bg, wsColors[BGColor & 0x7] & 0xF, 256);
   else
   {
      memset(&b_bg[0], BGColor & 0xF, 256);
      memset(&b_bg_pal[0], (BGColor>>4)  & 0xF, 256);
   }
   start_tile_n=(wsLine+BGYScroll)&0xff;/*First line*/
   map_a=(((uint32)(FGBGLoc&0xF))<<11)+((start_tile_n&0xfff8)<<3);
   startindex = BGXScroll >> 3; /*First tile in row*/
   adrbuf = 7-(BGXScroll&7); /*Pixel in tile*/

   if((DispControl & 0x01) && (LayerEnabled & 0x01)) /*BG layer*/
   {
      for(t=0;t<29;t++)
      {
         uint32 palette;
         const uint8 *tile_row;
         uint8 *dst = b_bg + adrbuf;
         b1=wsRAM[map_a+(startindex<<1)];
         b2=wsRAM[map_a+(startindex<<1)+1];
         palette=(b2>>1)&15;
         b2=(b2<<8)|b1;
         tile_row = wsGetTilePtrFast(b2&0x1ff,start_tile_n&7,b2&0x8000,b2&0x4000,b2&0x2000);

         if(wsVMode)
         {
            uint8 *pdst = b_bg_pal + adrbuf;
            if(wsVMode & 0x2)
            {
               int x;
               for(x = 0; x < 8; x++)
                  if(tile_row[x])
                  {
                     dst[x] = tile_row[x];
                     pdst[x] = palette;
                  }
            }
            else if(!(palette & 0x4))
            {
               memcpy(dst, tile_row, 8);
               memset(pdst, (uint8)palette, 8);
            }
            else
            {
               int x;
               for(x = 0; x < 8; x++)
                  if(tile_row[x])
                  {
                     dst[x] = tile_row[x];
                     pdst[x] = palette;
                  }
            }
         }
         else
         {
            const uint8 *mp = wsMonoCol[palette];
            if(!(palette & 4))
            {
               dst[0] = mp[tile_row[0]]; dst[1] = mp[tile_row[1]];
               dst[2] = mp[tile_row[2]]; dst[3] = mp[tile_row[3]];
               dst[4] = mp[tile_row[4]]; dst[5] = mp[tile_row[5]];
               dst[6] = mp[tile_row[6]]; dst[7] = mp[tile_row[7]];
            }
            else
            {
               int x;
               for(x = 0; x < 8; x++)
                  if(tile_row[x])
                     dst[x] = mp[tile_row[x]];
            }
         }
         adrbuf += 8;
         startindex=(startindex + 1)&31;
      } /* end for(t = 0 ... */
   } /* End BG layer drawing */

   if((DispControl & 0x02) && (LayerEnabled & 0x02))/*FG layer*/
   {
      uint8 windowtype = DispControl&0x30;

      start_tile_n=(wsLine+FGYScroll)&0xff;
      map_a=(((uint32)((FGBGLoc>>4)&0xF))<<11)+((start_tile_n>>3)<<6);
      startindex = FGXScroll >> 3;
      adrbuf = 7-(FGXScroll&7);

      if(!windowtype)
         wsDrawFG(b_bg, b_bg_pal, wsVMode, start_tile_n, map_a, startindex, adrbuf, false, NULL);
      else
      {
         bool in_window[256 + 8*2];
         memset(in_window, 0, sizeof(in_window));

         if(windowtype == 0x20) /* Display FG only inside window */
         {
            if((wsLine >= FGy0) && (wsLine <= FGy1) && FGx0 <= FGx1 && FGx0 < 224)
            {
               uint32 x1 = FGx1 < 224 ? FGx1 : 223;
               memset(in_window + 7 + FGx0, 1, x1 - FGx0 + 1);
            }
         }
         else if(windowtype == 0x30) /* Display FG only outside window */
         {
            memset(in_window + 7, 1, 224);
            if((wsLine >= FGy0) && (wsLine <= FGy1) && FGx0 <= FGx1 && FGx0 < 224)
            {
               uint32 x1 = FGx1 < 224 ? FGx1 : 223;
               memset(in_window + 7 + FGx0, 0, x1 - FGx0 + 1);
            }
         }

         wsDrawFG(b_bg, b_bg_pal, wsVMode, start_tile_n, map_a, startindex, adrbuf, true, in_window);
      }
   } /* end FG drawing */

   if((DispControl & 0x04) && spr_head[wsLine] >= 0 && (LayerEnabled & 0x04))/* Sprites */
   {
      if(DispControl & 0x08)
      {
         bool in_window[256 + 8*2];
         memset(in_window, 0, sizeof(in_window));
         if((wsLine >= SPRy0) && (wsLine <= SPRy1) && SPRx0 <= SPRx1)
            memset(in_window + 7 + SPRx0, 1, (size_t)(SPRx1 - SPRx0) + 1);
         wsDrawSprites(b_bg, b_bg_pal, wsVMode, true, in_window);
      }
      else
         wsDrawSprites(b_bg, b_bg_pal, wsVMode, false, NULL);
   }	/* End sprite drawing */

   if(wsVMode)
   {
      switch(depth)
      {
         case 15:
         case 16: {
            const uint8 *src = b_bg + 7;
            const uint8 *pal = b_bg_pal + 7;
            for(l=0;l<224;l++)
               target[l] = wsColsRGB[pal[l]][src[l]&0xf];
         } break;

         case 24: {
            for(l=0;l<224;l++)
               ((uint32_t*)target)[l] = ColorMap[wsCols[b_bg_pal[l+7]][b_bg[(l+7)]&0xf]];
         } break;
      }
   }
   else
   {
      switch(depth)
      {
         case 15:
         case 16: {
            const uint8 *src = b_bg + 7;
#if defined(__ARM_NEON) && !defined(MSB_FIRST)
            const uint8x8x2_t p0 = vld2_u8((const uint8_t *)ColorMapG16);
            const uint8x8x2_t p1 = vld2_u8((const uint8_t *)(ColorMapG16 + 8));
            uint8x8x2_t lo_tbl, hi_tbl;
            const uint8x16_t mask15 = vdupq_n_u8(15);
            uint8_t *dst8 = (uint8_t *)target;
            lo_tbl.val[0] = p0.val[0];
            lo_tbl.val[1] = p1.val[0];
            hi_tbl.val[0] = p0.val[1];
            hi_tbl.val[1] = p1.val[1];
            for(l = 0; l < 224; l += 16)
            {
               uint8x16_t idx = vandq_u8(vld1q_u8(src + l), mask15);
               uint8x8_t idx_lo = vget_low_u8(idx);
               uint8x8_t idx_hi = vget_high_u8(idx);
               uint8x8x2_t out_lo, out_hi;
               out_lo.val[0] = vtbl2_u8(lo_tbl, idx_lo);
               out_lo.val[1] = vtbl2_u8(hi_tbl, idx_lo);
               out_hi.val[0] = vtbl2_u8(lo_tbl, idx_hi);
               out_hi.val[1] = vtbl2_u8(hi_tbl, idx_hi);
               vst2_u8(dst8, out_lo);
               vst2_u8(dst8 + 16, out_hi);
               dst8 += 32;
            }
#else
            for(l=0;l<224;l++)
               target[l] = ColorMapG16[src[l]&15];
#endif
         } break;

         case 24: {
            for(l=0;l<224;l++)
               ((uint32_t*)target)[l] = ColorMapG[(b_bg[l+7])&15];
         } break;
      }
   }
}


void WSwan_GfxReset(void)
{
   unsigned u0, u1;

   wsLine=0;
   wsSetVideo(0,true);

   memset(SpriteTable, 0, sizeof(SpriteTable));
   SpriteCountCache[0] = SpriteCountCache[1] = 0;
   FrameWhichActive = false;
   DispControl = 0;
   BGColor = 0;
   LineCompare = 0xBB;
   SPRBase = 0;

   SpriteStart = 0;
   SpriteCount = 0;
   FGBGLoc = 0;

   FGx0 = 0;
   FGy0 = 0;
   FGx1 = 0;
   FGy1 = 0;
   SPRx0 = 0;
   SPRy0 = 0;
   SPRx1 = 0;
   SPRy1 = 0;

   BGXScroll = BGYScroll = 0;
   FGXScroll = FGYScroll = 0;
   LCDControl = 0;
   LCDIcons = 0;
   LCDVtotal = 158;

   BTimerControl = 0;
   HBTimerPeriod = 0;
   VBTimerPeriod = 0;

   HBCounter = 0;
   VBCounter = 0;


   for(u0=0;u0<16;u0++)
      for(u1=0;u1<16;u1++)
      {
         wsCols[u0][u1]=0;
         wsColsRGB[u0][u1]=(uint16)ColorMap[0];
      }

   wsRebuildMonoCol();
   wsRebuildSpriteLines();
}

int WSwan_GfxStateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] =
   {
      SFARRAY32N(&wsMonoPal[0][0], 16 * 4, "wsMonoPal"),
      SFARRAY32(wsColors, 8),

      SFVAR(wsLine),

      SFARRAYN(&SpriteTable[0][0][0], 2 * 0x80 * 4, "SpriteTable"),
      SFARRAY32N(&SpriteCountCache[0], 2 * 1, "SpriteCountCache"),
      SFVARN_BOOL(FrameWhichActive, "FrameWhichActive"),
      SFVAR(DispControl),
      SFVAR(BGColor),
      SFVAR(LineCompare),
      SFVAR(SPRBase),
      SFVAR(SpriteStart),
      SFVAR(SpriteCount),
      SFVAR(FGBGLoc),
      SFVAR(FGx0),
      SFVAR(FGy0),
      SFVAR(FGx1),
      SFVAR(FGy1),

      SFVAR(SPRx0),
      SFVAR(SPRy0),

      SFVAR(SPRx1),
      SFVAR(SPRy1),

      SFVAR(BGXScroll),
      SFVAR(BGYScroll),
      SFVAR(FGXScroll),
      SFVAR(FGYScroll),
      SFVAR(LCDControl),
      SFVAR(LCDIcons),
      SFVAR(LCDVtotal),

      SFVAR(BTimerControl),
      SFVAR(HBTimerPeriod),
      SFVAR(VBTimerPeriod),

      SFVAR(HBCounter),
      SFVAR(VBCounter),

      SFVAR(VideoMode),
      SFEND
   };

   if(!MDFNSS_StateAction(sm, load, data_only, StateRegs, "GFX", false))
      return(0);

   if(load)
   {
      unsigned i, j;
      for(i = 0; i < 2; i++)
      {
         if(SpriteCountCache[i] > 0x80)
            SpriteCountCache[i] = 0x80;
      }

      for(i = 0; i < 16; i++)
         for(j = 0; j < 4; j++)
            wsMonoPal[i][j] &= 0x7;

      /* CBOC-Vita: register values that index tables are brought back into what the port write can produce */
      SPRBase &= 0x3F;
      for(i = 0; i < 8; i++)
         wsColors[i] &= 0xF;

      wsRebuildMonoCol();
      wsRebuildSpriteLines();
      wsRebuildColsRGB();
      wsSetVideo(VideoMode >> 5, true);
   }

   return(1);
}
