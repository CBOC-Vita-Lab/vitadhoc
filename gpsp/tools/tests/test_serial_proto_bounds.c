/* serial_proto.c bounds: an Advance Wars run of more than 256 words, game
 * packets of every length, and a packet from (or a session as) a client id
 * with no slot.
 *   cc -g -fsanitize=address,bounds -fno-sanitize-recover=bounds -I../.. -I../../libretro/libretro-common/include -I../../libretro -DINLINE=inline test_serial_proto_bounds.c -o t && ./t
 */
#include <stdio.h>
#include "../../serial_proto.c"

u16 io_registers[512];
int serial_mode = SERIAL_MODE_SERIAL_AW2;
u32 netplay_num_clients = 2, netplay_client_id = 0;

#define QUEUE 8
static u32 wire[QUEUE][160];
static size_t wire_len[QUEUE], sent, largest;

void netpacket_send(uint16_t client_id, const void *buf, size_t len)
{
   (void)client_id;
   if (sent < QUEUE)
   {
      memcpy(wire[sent], buf, len);
      wire_len[sent] = len;
   }
   sent++;
   if (len > largest)
      largest = len;
}
void netpacket_poll_receive(void) { }

/* What the joined console's game reads as the master's word, one transfer. */
static u16 joiner_reads(void)
{
   write_ioreg(REG_SIOMLT_SEND, CMD_NONE);
   serialaw_update(SLAVE_IRQ_CYCLES_2P + 1);
   return read_ioreg(REG_SIOMULTI0);
}

/* The master's game sends a packet (command, size n, n + tail words); the
 * joiner's game must read exactly that, once. */
static int packet(int mode, unsigned n)
{
   unsigned i, words = n + (mode == SERIAL_MODE_SERIAL_AW1 ? 1 : 2);
   int bad = 0;

   serial_mode = mode;
   serialproto_reset();
   netplay_client_id = 0;
   sent = 0;
   write_ioreg(REG_SIOMLT_SEND, 0x4FFF);
   serialaw_master_send();
   write_ioreg(REG_SIOMLT_SEND, n);
   serialaw_master_send();
   for (i = 0; i < words; i++)
   {
      write_ioreg(REG_SIOMLT_SEND, 0x1000 + i);
      serialaw_master_send();
   }
   bad |= sent != 1;

   serialproto_reset();
   netplay_client_id = 1;
   serialaw_net_receive(wire[0], wire_len[0], 0);
   bad |= joiner_reads() != 0x4FFF;
   bad |= joiner_reads() != n;
   for (i = 0; i < words; i++)
      bad |= joiner_reads() != 0x1000 + i;
   for (i = 0; i < 300; i++)
      bad |= joiner_reads() != CMD_NONE;
   return bad;
}

int main(void)
{
   u32 pkt[6] = { netorder32(NET_SERADWR_HEADER), netorder32((u32)STATE_INTERSYNC << 8 | 2), 0, 0, 0, 0 };
   unsigned i, n, bad = 0, got;
   int fail = 0;

   serialaw_net_receive(pkt, 12, 9);
   pkt[0] = netorder32(NET_SERPOKE_HEADER);
   serialpoke_net_receive(pkt, 24, 9);
   netplay_client_id = 4;              /* the fifth player of an adapter room */
   serialaw_update(SLAVE_IRQ_CYCLES_H + 1);
   serialpoke_update(SLAVE_IRQ_CYCLES_H + 1);
   netplay_client_id = 0;

   /* a run of 700 keys, sent on in pieces, all of them read back in order */
   serialproto_reset();
   sent = 0;
   serstate.aw.peer[0].state = STATE_INTERSYNC;
   for (i = 0; i < 700; i++)
   {
      write_ioreg(REG_SIOMLT_SEND, 0x8001 + i % 1000);
      serialaw_master_send();
   }
   write_ioreg(REG_SIOMLT_SEND, 0x8000);
   serialaw_master_send();
   fail |= sent != 3 || largest > 8 + 255 * 2;
   printf("%s %u packets, largest %u bytes\n", fail ? "FAIL" : "ok  ",
          (unsigned)sent, (unsigned)largest);
   serialproto_reset();
   netplay_client_id = 1;
   for (i = 0; i < sent && i < QUEUE; i++)
      serialaw_net_receive(wire[i], wire_len[i], 0);
   for (got = 0; got < 700 && process_awpeer_val(0) == 0x8001 + got; got++) { }
   printf("%s %u of 700 keys arrived\n", got == 700 ? "ok  " : "FAIL", got);
   fail |= got != 700;

   for (n = 1; n <= 255; n++)
   {
      if (packet(SERIAL_MODE_SERIAL_AW1, n)) { if (!bad++) printf("FAIL AW1 size %u\n", n); }
      if (packet(SERIAL_MODE_SERIAL_AW2, n)) { if (!bad++) printf("FAIL AW2 size %u\n", n); }
   }
   printf("%s packets of 1 to 255 words: %u wrong\n", bad ? "FAIL" : "ok  ", bad);
   return fail || bad;
}
