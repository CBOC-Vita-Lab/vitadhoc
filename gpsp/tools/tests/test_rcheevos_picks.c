// AddSource sums survive a progress load; the operand "h" is not read past its end (any argument; build with ASan).
//   gcc -fsanitize=address -DRC_NO_THREADS -DRC_DISABLE_LUA -I$R/include -I$R/src -I$R/src/rcheevos -I$R/src/rhash test_rcheevos_picks.c $R/src/rcheevos/*.c $R/src/rc_util.c $R/src/rc_compat.c $R/src/rhash/md5.c -lm   (R=../../vita/third_party/rcheevos)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rc_runtime.h"
#include "rc_internal.h"
static uint32_t mem[16];
static uint32_t RC_CCONV peek(uint32_t a, uint32_t n, void* ud) { uint32_t v = 0; (void)ud; memcpy(&v, (uint8_t*)mem + a, n); return v; }
static void RC_CCONV ev(const rc_runtime_event_t* e) { (void)e; }

int main(int argc, char** argv) {
  if (argc > 1) {                      /* "h" at the very end of its buffer */
    char* s = malloc(2); rc_operand_t op; rc_parse_state_t parse; const char* p = s; int r;
    memcpy(s, "h", 2);
    rc_init_parse_state(&parse, NULL);
    r = rc_parse_operand(&op, &p, &parse);
    printf("operand \"h\": %d\n", r);
    free(s);
    return 0;
  }
  {
    /* progress saved, game runs on, progress loaded: an AddSource sum must still be right */
    static uint8_t buf[4096];
    rc_runtime_t rt; rc_modified_memref_list_t* l; int i; uint32_t v0, p0, v1, p1;
    rc_runtime_init(&rt);
    if (rc_runtime_activate_achievement(&rt, 1, "A:0xH0000_A:0xH0001_0xH0002=100", NULL, 0) != 0) return 2;
    for (i = 1; i <= 3; ++i) { uint8_t* m = (uint8_t*)mem; m[0] = i; m[1] = 2 * i; m[2] = 3 * i; rc_runtime_do_frame(&rt, ev, peek, NULL, NULL); }
    l = &rt.memrefs->modified_memrefs;
    v0 = l->items[l->count - 1].memref.value.value; p0 = l->items[l->count - 1].memref.value.prior;
    if (rc_runtime_serialize_progress_sized(buf, sizeof(buf), &rt, NULL) != 0) return 3;
    for (i = 0; i < l->count; ++i) l->items[i].memref.value.value = l->items[i].memref.value.prior = 0;
    if (rc_runtime_deserialize_progress_sized(&rt, buf, sizeof(buf), NULL) != 0) return 4;
    v1 = l->items[l->count - 1].memref.value.value; p1 = l->items[l->count - 1].memref.value.prior;
    printf("%s sum before save %u (prior %u), after load %u (prior %u)\n", v0 == v1 && p0 == p1 ? "ok  " : "FAIL", v0, p0, v1, p1);
    rc_runtime_destroy(&rt);
    return !(v0 == v1 && p0 == p1);
  }
}
