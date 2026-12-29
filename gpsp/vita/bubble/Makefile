# gpsp/vita/bubble -- the two small programs of a game's home screen icon
# (GitHub #14; docs/TECHNICAL.md, "Home screen icons").
#
#   build/launcher.bin   app0:bubble/launcher.bin: copied into every icon's
#                        package as its eboot.bin.  Safe.
#   build/bubble.bin     app0:bubble.bin: the only program of VitAdhoc with
#                        extended permissions (the system's installer asks for
#                        them).  Safe is `-s` of vita-make-fself; it has none.
#
# bubble.bin holds code adapted from VitaShell (GPL-3.0-or-later) and is under
# that licence as a whole; like snes.bin and md.bin it is a separate program,
# nothing of it is linked into eboot.bin.
VITASDK ?= /opt/vitasdk
include ../../../tools/build/ccache.mk
CC := $(call ccw,$(VITASDK)/bin/arm-vita-eabi-gcc)
B  := build
TITLE_ID ?= GBAD00001
CFLAGS := -O2 -std=gnu11 -Wall -Wextra -Wno-type-limits -ffunction-sections \
          -fdata-sections -DAPP_TITLE_ID=\"$(TITLE_ID)\" -MMD -MP
LDFLAGS := -Wl,-q -Wl,--gc-sections -Wl,-u,sceUserMainThreadStackSize

LAUNCHER_OBJS := $(B)/launcher.o
BUBBLE_OBJS   := $(B)/installer.o $(B)/install_core.o $(B)/head_bin.o $(B)/bubble_pkg.o
LAUNCHER_LIBS := -lSceAppMgr_stub -lSceDisplay_stub -lSceCtrl_stub -lSceSysmem_stub
BUBBLE_LIBS   := -lScePromoterUtil_stub -lSceShellSvc_stub -lSceSysmodule_stub \
                 -lSceAppMgr_stub -lSceDisplay_stub -lSceSysmem_stub

all: $(B)/launcher.bin $(B)/bubble.bin

$(B)/%.o: %.c Makefile
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -c -o $@ $<
$(B)/bubble_pkg.o: ../bubble_pkg.c Makefile
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -c -o $@ $<

$(B)/launcher.elf: $(LAUNCHER_OBJS)
	$(CC) -Wl,-q -Wl,--gc-sections -o $@ $^ $(LAUNCHER_LIBS)
$(B)/bubble.elf: $(BUBBLE_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(BUBBLE_LIBS)

$(B)/%.velf: $(B)/%.elf
	$(VITASDK)/bin/vita-elf-create $< $@ > $@.log 2>&1 || { cat $@.log; exit 1; }
$(B)/launcher.bin: $(B)/launcher.velf
	$(VITASDK)/bin/vita-make-fself -s -c $< $@
$(B)/bubble.bin: $(B)/bubble.velf
	$(VITASDK)/bin/vita-make-fself -c $< $@

clean:
	rm -rf $(B)
-include $(wildcard $(B)/*.d)
.PHONY: all clean
.SECONDARY:
