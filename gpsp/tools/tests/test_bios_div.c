/* The open BIOS division, run directly (ARM): a numerator of 0x80000000 must
 * not loop for ever.
 *   arm-linux-gnueabihf-gcc -O2 -static test_bios_div.c -o t && qemu-arm-static t ../../bios/open_gba_bios.bin
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define SWI_DIV 0x17a8   /* swi_Div in open_gba_bios.bin: r0 / r1, ends bx lr */

static void timeout(int s) { (void)s; write(1, "FAIL: swi_Div never returned\n", 29); _exit(1); }

int main(int argc, char **argv)
{
   static const int v[][2] = { {100, 7}, {-100, 7}, {0x7fffffff, 1}, {(int)0x80000000, 1},
                               {(int)0x80000000, 2}, {(int)0x80000000, 3}, {5, 9} };
   unsigned char *m = mmap(0, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   FILE *f = fopen(argc > 1 ? argv[1] : "gpsp/bios/open_gba_bios.bin", "rb");
   unsigned i;
   int fail = 0;
   if (m == MAP_FAILED || !f || fread(m, 1, 0x4000, f) != 0x4000)
      return 2;
   __builtin___clear_cache((char *)m, (char *)m + 0x4000);
   signal(SIGALRM, timeout);
   for (i = 0; i < sizeof(v) / sizeof(v[0]); i++)
   {
      int (*div)(int, int) = (int (*)(int, int))(m + SWI_DIV);
      int want = (int)((long long)v[i][0] / v[i][1]), got;
      alarm(5);
      got = div(v[i][0], v[i][1]);
      alarm(0);
      printf("%s %d / %d = %d\n", got == want ? "ok  " : "FAIL", v[i][0], v[i][1], got);
      fail |= got != want;
   }
   return fail;
}
