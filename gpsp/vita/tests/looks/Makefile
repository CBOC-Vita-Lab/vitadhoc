# the CRT curve's geometry and the bezel files, on a host
GP := ../../..
CC ?= gcc
CFLAGS := -O1 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
  -fno-sanitize-recover=undefined -I.. -I../.. -I$(GP)/vita -I$(GP)/vita/third_party/stb -I$(GP)/psp -I$(GP)/../playerkit/src
test: looks_test
	./looks_test
looks_test: looks_test.c $(GP)/vita/vback_soft.c $(GP)/psp/stb_impl.c $(GP)/vita/third_party/stb/stb_impl_vita.c $(GP)/../playerkit/src/pk_curve.h $(GP)/../playerkit/src/pk_bezel.h
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -lm -lpthread
clean:
	rm -f looks_test
