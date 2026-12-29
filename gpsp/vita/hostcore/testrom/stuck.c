/* stuck.c -- a cartridge that stops (app_tests.py t_stuck; gpsp/stuck.c).
 * It runs its vertical blank handler for a second, then switches the interrupt
 * master enable off with the blank still enabled and spins, as a game that ran
 * wild does.  The emulator must say so once in its log, and not before. */
typedef unsigned short u16;
typedef unsigned int u32;
#define REG(a) (*(volatile u16 *)(0x04000000 + (a)))

volatile u32 g_frames;              /* crt0.S counts vertical blanks here */

int main(void)
{
   REG(0x000) = 0x0000;
   *(volatile u16 *)0x05000000 = 0x03E0;
   REG(0x004) = 0x0008;             /* DISPSTAT: vertical blank interrupt */
   REG(0x200) = 0x0001;             /* IE */
   REG(0x208) = 0x0001;             /* IME */
   while (g_frames < 60)
      ;
   REG(0x208) = 0x0000;
   *(volatile u16 *)0x05000000 = 0x001F;
   for (;;)
      ;
}
