// A conditional cheat keeps applying when the game writes the compared value again.
//   g++ -no-pie -fno-pie -ffunction-sections -Wl,--gc-sections,--unresolved-symbols=ignore-all -DRIGHTSHIFT_IS_SAR -I../core -I../core/apu -I../core/apu/bapu test_conditional_cheat.cpp
#include <cstdio>
#include "snes9x.h"
#include "memmap.h"
#include "cheats.h"
#include "../core/cheats2.cpp"
CMemory Memory; struct SCPUState CPU; struct SSettings Settings;
int main() {
   static uint8 ram[0x10000];
   Memory.Map[0] = ram;
   SCheat c = {};
   c.address = 0x10; c.byte = 0x99; c.cond_byte = 0x05; c.conditional = true; c.enabled = true;
   ram[0x10] = 0x05; S9xUpdateCheatInMemory(c);
   int first = ram[0x10];
   ram[0x10] = 0x05; S9xUpdateCheatInMemory(c);   // the game writes the value again
   printf("%s conditional code after the game rewrites the value: %02x then %02x\n",
          ram[0x10] == 0x99 ? "ok  " : "FAIL", first, ram[0x10]);
   return ram[0x10] != 0x99;
}
SMulti Multi; uint8 OpenBus;
uint8 S9xGetBSX(uint32){return 0;} uint8 S9xGetC4(uint16){return 0;} uint8 S9xGetCPU(uint16){return 0;}
uint8 S9xGetDSP(uint16){return 0;} uint8 S9xGetOBC1(uint16){return 0;} uint8 S9xGetPPU(uint16){return 0;}
uint8 S9xGetSPC7110(uint16){return 0;} uint8 S9xGetSPC7110Byte(uint32){return 0;}
