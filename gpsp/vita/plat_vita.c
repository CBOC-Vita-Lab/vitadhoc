/* plat_vita.c -- plat.h for the PS Vita: the Sony calls the app itself makes
 * (the memory ones are heap_vita.c / jit_vita.c's, the renderer's
 * vback_vita2d.c's, the UI's files and pad pspcompat.c's).
 *
 * Nothing here could be run before the first hardware test: it is compiled
 * and linked against vitasdk, and each call is used the way the vitasdk
 * samples and VitaShell use it.  The comments say where behaviour on a real
 * console is assumed rather than known.
 */
#include "plat.h"
#include "pad_port_pick.h"
#include "jit_vita.h"
#include "fe_evt.h"
#include "fe_gbcam_fit.h"

#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <psp2/appmgr.h>
#include <psp2/camera.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/motion.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/touch.h>

/* The emulation thread is the main thread.  The dynarec's block translator
 * recurses (a block's exits are translated eagerly), a few hundred bytes a
 * level; the PSP runs it on 256 KiB and measures its depth.  1 MiB here.
 * vita-elf-create reads this symbol into the process parameters. */
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

/* Thread priorities: lower is more urgent, the default user priority is
 * 0x10000100 (160).  Sound must never wait for the emulator; the worker only
 * runs when nothing else wants a core. */
#define PRIO_AUDIO   0x50
#define PRIO_WORKER  0xB0

/* ---- lifetime ------------------------------------------------------------- */

static volatile unsigned g_power_events;
static volatile unsigned g_power_info;
static int g_power_cb = -1;

/* Runs on the main thread, inside sceDisplayWaitVblankStartCB (callbacks are
 * only delivered to a thread that waits in a *CB call).  It only records:
 * the main loop does the work (plat_power_events). */
static int power_callback(int notify_id, int notify_count, int info, void *user)
{
   (void)notify_id; (void)notify_count; (void)user;
   g_power_info = (unsigned)info;
   if (info & (SCE_POWER_CB_APP_SUSPEND | SCE_POWER_CB_SYSTEM_SUSPEND))
      g_power_events |= PLAT_POWER_SUSPEND;
   /* An ordinary application is not told BEFORE it is suspended
    * (SCE_POWER_CB_VALID_MASK_NON_SYSTEM has neither suspend bit): the
    * resume is the only notice.  So a resume reports both, and the main
    * loop does its suspend work (end a link session and say why, take the
    * snapshot the wake screen shows) and then its resume work, in the order
    * the twin tests them.  The battery save does not depend on this: it is
    * written within seconds of the game changing it. */
   if (info & (SCE_POWER_CB_APP_RESUME | SCE_POWER_CB_SYSTEM_RESUME))
      g_power_events |= PLAT_POWER_SUSPEND | PLAT_POWER_RESUME;
   return 0;
}

static int g_relaunched;
int plat_init(int argc, char **argv)
{
   g_relaunched = argc > 1 && argv && argv[1] && !strncmp(argv[1], "--from-", 7);

   /* Full speed: 444 MHz CPU, 222 MHz bus and GPU, 166 MHz crossbar -- what
    * every emulator on the system asks for.  The defaults (333/111) are a
    * power-saving choice for the LiveArea.  Never downgrade an active
    * PSVshellPlus 500 MHz profile before cpuclk_boot() runs. */
   if (scePowerGetArmClockFrequency() < 444)
      scePowerSetArmClockFrequency(444);
   scePowerSetBusClockFrequency(222);
   scePowerSetGpuClockFrequency(222);
   scePowerSetGpuXbarClockFrequency(166);

   /* Analog mode, or the left stick reads as centred. */
   sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);

   g_power_cb = sceKernelCreateCallback("gbadhoc_power", 0, power_callback, NULL);
   if (g_power_cb >= 0)
      scePowerRegisterCallback(g_power_cb);

   return 0;
}

int plat_relaunched(void) { return g_relaunched; }
int plat_dry_run(void) { return 1; }
const char *plat_apps_dir(void) { return "ux0:app"; }

int plat_exec_program(const char *program, const char *arg)
{
   char path[64], *argv[2];
   if (!program || !arg || snprintf(path, sizeof(path), "app0:%s", program) >= (int)sizeof(path))
      return -1;
   /* sceAppMgrLoadExec's argv is the arguments only: the system puts the
    * program's own path in front, so the new program sees argv[1] = arg. */
   argv[0] = (char *)arg;
   argv[1] = NULL;
   return sceAppMgrLoadExec(path, argv, NULL);
}

void plat_exit(int code)
{
   sceKernelExitProcess(code);
   for (;;)
      sceKernelDelayThread(1000000);      /* not reached */
}

const char *plat_data_root(void)
{
   return "ux0:data/GBAdhoc";
}

const char *plat_app_dir(void)
{
   return "app0:";
}

static int hex_nibble(char c)
{
   if (c >= '0' && c <= '9') return c - '0';
   if (c >= 'a' && c <= 'f') return c - 'a' + 10;
   if (c >= 'A' && c <= 'F') return c - 'A' + 10;
   return -1;
}

int plat_launch_param(char *out, size_t cap)
{
   static char buf[1024];
   static int asked;                       /* the system is asked once: the parameter is a queued one */
   const char *p = NULL, *q;
   size_t n, i, o = 0;

   if (!out || !cap)
      return -1;
   out[0] = '\0';
   if (!asked)
   {
      asked = 1;
      if (sceAppMgrGetAppParam(buf) < 0)
         buf[0] = '\0';
      buf[sizeof(buf) - 1] = '\0';
   }
   /* the first "param=" that begins a field: at the start, or after '?'
    * or '&' -- not one inside an earlier field's value */
   for (q = buf; (q = strstr(q, "param=")) != NULL; q++)
      if (q == buf || q[-1] == '&' || q[-1] == '?')
      {
         p = q + 6;
         break;
      }
   if (!p)
      return -1;
   n = strlen(p);
   while (n && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' '))
      n--;
   if (!n)
      return -1;
   /* Decode %XX escapes (e.g. RetroFlow paths with %20) without treating '+' as space. */
   for (i = 0; i < n; i++)
   {
      unsigned char ch = (unsigned char)p[i];
      if (ch == '%' && i + 2 < n)
      {
         int hi = hex_nibble(p[i + 1]);
         int lo = hex_nibble(p[i + 2]);
         if (hi >= 0 && lo >= 0)
         {
            unsigned char val = (unsigned char)((hi << 4) | lo);
            if (val != 0)
            {
               ch = val;
               i += 2;
            }
         }
      }
      if (o + 1 >= cap)
      {
         out[0] = '\0';
         return -2;                       /* there is one, but it does not fit */
      }
      out[o++] = (char)ch;
   }
   if (!o)
      return -1;
   out[o] = '\0';
   return 0;
}

/* The twin's hooks: the console has a real clock and a real screen. */
void plat_frame_ran(void)    { }
void plat_present_hook(void) { }

int plat_quit_requested(void)
{
   return 0;
}

void plat_console(const char *line)
{
   sceClibPrintf("%s", line);
}

static void report_line(const char *fmt, ...)
   __attribute__((format(printf, 1, 2)));
static void report_line(const char *fmt, ...)
{
   char buf[256];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(buf, sizeof(buf), fmt, ap);
   va_end(ap);
   fe_evt("%s", buf);
   sceClibPrintf("GBAdhoc: %s\n", buf);
   (void)buf;
}

void plat_memory_report(void)
{
   gbadhoc_mem_report(report_line);
}

size_t plat_heap_free(void)
{
   /* heap_vita.c's block less what sbrk has handed to malloc, plus what
    * malloc has free inside that. */
   struct mallinfo mi = mallinfo();
   uint32_t used = gbadhoc_heap_used();
   size_t rest = gbadhoc_mem.heap_bytes > used
               ? (size_t)(gbadhoc_mem.heap_bytes - used) : 0;
   return rest + (size_t)mi.fordblks;
}

/* ---- time, display clock, power ------------------------------------------- */

uint64_t plat_time_us(void)
{
   return sceKernelGetProcessTimeWide();
}

void plat_sleep_us(uint32_t us)
{
   sceKernelDelayThread(us);
}

/* ---- vm_probe (jit_vita.h) -------------------------------------------- */

static struct { int mode; const char *path; } g_vmp;

static void vmp_say(const char *fmt, ...)
   __attribute__((format(printf, 1, 2)));
static void vmp_say(const char *fmt, ...)
{
   char line[200];
   va_list ap;
   FILE *f;
   va_start(ap, fmt);
   vsnprintf(line, sizeof(line), fmt, ap);
   va_end(ap);
   f = fopen(g_vmp.path, "a");
   if (f)
   {
      fputs(line, f);
      fputc('\n', f);
      fclose(f);                  /* on the card before the step is tried */
   }
}

static int vmp_step(int step, const char *what)
{
   int value = -9999, rc;
   vmp_say("step %d begins: %s", step, what);
   rc = gpsp_vita_jit_probe(step, &value);
   vmp_say("step %d done: rc=%d value=%d (0x%08x)", step, rc, value,
           (unsigned)value);
   return rc;
}

static int vmp_thread(SceSize n, void *p)
{
   (void)n; (void)p;
   if (g_vmp.mode & 2)
      vmp_step(1, "the second thread runs code the first wrote (expects 41)");
   if (g_vmp.mode & 1)
      vmp_step(2, "the second thread calls sceKernelOpenVMDomain");
   vmp_step(3, "the second thread writes code, publishes and runs it (expects 43)");
   return sceKernelExitDeleteThread(0);
}

void plat_vm_probe(int mode, const char *report_path)
{
   SceUID th;
   int st = 0;
   g_vmp.mode = mode;
   g_vmp.path = report_path;
   vmp_say("vm_probe mode=%d (a line 'finished' ends a run that did not crash)",
           mode);
   if (vmp_step(0, "the first thread writes code, publishes and runs it (expects 41)") < 0)
   {
      vmp_say("no page in the VM block: finished");
      return;
   }
   th = sceKernelCreateThread("gbadhoc_vmprobe", vmp_thread, 0x10000100,
                              0x10000, 0, 0, NULL);
   if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0)
   {
      vmp_say("no second thread (0x%08x): finished", (unsigned)th);
      return;
   }
   sceKernelWaitThreadEnd(th, &st, NULL);
   vmp_step(4, "the first thread writes and runs again (expects 44)");
   vmp_say("finished");
}

void plat_thread_yield(void)
{
   sceKernelDelayThread(100);
}

time_t plat_wallclock(void)
{
   /* The console's clock as the player sees it, encoded as seconds since
    * 1970 with no timezone applied -- the convention of gba_memory.c's
    * gpsp_wallclock and fe_host_config.wallclock. */
   SceDateTime dt;
   time_t t = 0;
   if (sceRtcGetCurrentClockLocalTime(&dt) < 0 || sceRtcGetTime_t(&dt, &t) < 0)
      return time(NULL);
   return t;
}

/* The pacer counts refreshes with a 32-bit target and compares by signed
 * difference (main_vita.c), so this must count on past 65535: the system's
 * counter is taken as 16 bits wide (that is what Vita3K implements; on the
 * console it is at least that) and extended here.  Called at least once a
 * frame, from the main thread only, so one wrap is never missed.  Without
 * this the game would stop for good after 65536 refreshes, 18 minutes. */
unsigned plat_vcount(void)
{
   static unsigned hi, last;
   unsigned v = (unsigned)sceDisplayGetVcount() & 0xFFFFu;
   if (v < last)
      hi += 0x10000u;
   last = v;
   return hi | v;
}

void plat_wait_vblank(void)
{
   sceDisplayWaitVblankStartCB();
}

int plat_cpu_set_mhz(int mhz)
{
   int rc = scePowerSetArmClockFrequency(mhz);
   /* the bus and GPU every emulator asks for, the same at both speeds */
   scePowerSetBusClockFrequency(222);
   scePowerSetGpuClockFrequency(222);
   scePowerSetGpuXbarClockFrequency(166);
   return rc;
}

const char *plat_tai_dir(void) { return "ur0:tai"; }
const char *plat_psvshell_dir(void) { return "ur0:data/PSVshell/profiles"; }
const char *plat_title_id(void) { return "GBAD00001"; }

unsigned plat_arm_mhz(void)
{
   int mhz = scePowerGetArmClockFrequency();
   return mhz > 0 ? (unsigned)mhz : 0;
}

int plat_is_pstv(void)
{
   return sceKernelIsPSVitaTV() ? 1 : 0;
}

/* SUBS + BNE: one iteration a cycle on the Cortex-A9 (the branch predicted
 * taken).  The best of three runs, against an interruption. */
unsigned plat_arm_mhz_measured(void)
{
   const unsigned n = 2000000u;
   uint64_t best = ~0ull;
   int k;
   for (k = 0; k < 3; k++)
   {
      unsigned i = n;
      const uint64_t t0 = sceKernelGetProcessTimeWide();
      __asm__ volatile(".balign 8\n1: subs %0, %0, #1\n\tbne 1b" : "+r"(i) : : "cc");
      {
         const uint64_t dt = sceKernelGetProcessTimeWide() - t0;
         if (dt && dt < best)
            best = dt;
      }
   }
   return best != ~0ull ? (unsigned)(n / best) : 0;
}

unsigned plat_refresh_mhz(void)
{
   float fps = 0.0f;
   unsigned mhz;
   if (sceDisplayGetRefreshRate(&fps) < 0)
      return 60000;
   mhz = (unsigned)(fps * 1000.0f + 0.5f);
   /* An LCD model reports 60.00, an OLED 59.94.  Anything else is not a
    * number to build the audio rate on. */
   return (mhz >= 59000 && mhz <= 61000) ? mhz : 60000;
}

void plat_power_tick(void)
{
   sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
}

unsigned plat_power_info(void)
{
   return g_power_info;
}

unsigned plat_power_events(void)
{
   unsigned e;
   /* The power callback is only delivered to a thread inside a ...CB wait.
    * The game loop's pacer waits that way (plat_wait_vblank); the UI's modal
    * screens wait with the plain call, so ask for pending callbacks here. */
   sceKernelCheckCallback();
   e = g_power_events;
   if (e)
      g_power_events &= ~e;
   return e;
}

/* ---- audio out -------------------------------------------------------------- */

static int g_port = -1;
static int g_port_submitted;

int plat_audio_open(unsigned rate, unsigned grain)
{
   int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
   if (g_port >= 0)
      return -1;
   /* MAIN when the rate is its one rate, 48 kHz (which is what audio_vita.c
    * asks for): the system never mutes it.  The BGM port takes any standard
    * rate but is silenced while the owner's own music plays in the
    * background.  (vitaQuake opens MAIN at 48 kHz too.) */
   if (rate == 48000)
      g_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, (int)grain,
                                   48000, SCE_AUDIO_OUT_MODE_STEREO);
   if (g_port < 0)
      g_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, (int)grain,
                                   (int)rate, SCE_AUDIO_OUT_MODE_STEREO);
   if (g_port < 0)
      return g_port;
   g_port_submitted = 0;
   sceAudioOutSetVolume(g_port, SCE_AUDIO_VOLUME_FLAG_L_CH |
                                SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
   return 0;
}

int plat_audio_write(const int16_t *stereo)
{
   if (g_port < 0)
      return -1;
   /* Blocks until the port has taken the grain: this call is the audio
    * thread's clock. */
   g_port_submitted = 1;         /* A failed write may still retain storage. */
   return sceAudioOutOutput(g_port, stereo);
}

int plat_audio_close_checked(void)
{
   if (g_port < 0)
      return 1;
   /* Only NULL output is documented to retire the last submitted window.
    * Keep the port and its storage owned on either error. No drain is
    * needed when thread creation failed before any output was submitted. */
   if (g_port_submitted && sceAudioOutOutput(g_port, NULL) < 0)
      return 0;
   if (sceAudioOutReleasePort(g_port) < 0)
      return 0;
   g_port = -1;
   g_port_submitted = 0;
   return 1;
}

void plat_audio_close(void)
{
   (void)plat_audio_close_checked();
}

static SceUID g_audio_thid = -1;
static int (*g_audio_step)(void);
static uint32_t g_audio_stop;
static int g_audio_started;

static int audio_entry(SceSize args, void *argp)
{
   (void)args; (void)argp;
   while (!__atomic_load_n(&g_audio_stop, __ATOMIC_ACQUIRE) &&
          g_audio_step() == 0)
      ;
   /* Drain on this consumer, never on the controlling thread: a blocked
    * device keeps its UID and PCM storage owned after stop times out. */
   while (!plat_audio_close_checked())
      plat_sleep_us(100000);
   return 0;
}

int plat_audio_thread_start(int (*step)(void))
{
   if (g_audio_thid >= 0)
      return -1;
   g_audio_step = step;
   __atomic_store_n(&g_audio_stop, 0, __ATOMIC_RELEASE);
   g_audio_started = 0;
   g_audio_thid = sceKernelCreateThread("gbadhoc_audio", audio_entry,
                                        PRIO_AUDIO, 0x10000, 0, 0, NULL);
   if (g_audio_thid < 0)
      return -1;
   if (sceKernelStartThread(g_audio_thid, 0, NULL) < 0)
   {
      __atomic_store_n(&g_audio_stop, 1, __ATOMIC_RELEASE);
      if (sceKernelDeleteThread(g_audio_thid) >= 0)
         g_audio_thid = -1;
      return -1;
   }
   g_audio_started = 1;
   plat_thread_watch("audio", g_audio_thid);
   return 0;
}

int plat_audio_thread_stop_checked(void)
{
   SceUInt tmo = 2000000;
   if (g_audio_thid < 0)
      return 1;
   __atomic_store_n(&g_audio_stop, 1, __ATOMIC_RELEASE);
   if (g_audio_started)
   {
      if (sceKernelWaitThreadEnd(g_audio_thid, NULL, &tmo) < 0)
         return 0;
      g_audio_started = 0;
   }
   if (sceKernelDeleteThread(g_audio_thid) < 0)
      return 0;
   g_audio_thid = -1;
   return 1;
}

void plat_audio_thread_stop(void)
{
   (void)plat_audio_thread_stop_checked();
}

/* ---- where the threads run ------------------------------------------------ */

#define WATCH_MAX 12
static struct
{
   const char *tag;
   SceUID id;
   uint64_t run;
   unsigned pre, irq, moved;
} g_watch[WATCH_MAX];
static int g_nwatch;

void plat_thread_watch(const char *tag, int thid)
{
   int i;
   if (!thid)
      thid = sceKernelGetThreadId();
   if (thid <= 0)
      return;
   for (i = 0; i < g_nwatch; i++)
      if (g_watch[i].id == thid)
      {
         g_watch[i].tag = tag;
         return;
      }
   if (g_nwatch >= WATCH_MAX)
   {
      /* Reclaim a slot whose thread has already exited (e.g. across games). */
      for (i = 0; i < g_nwatch; i++)
      {
         SceKernelThreadInfo info;
         memset(&info, 0, sizeof(info));
         info.size = sizeof(info);
         if (sceKernelGetThreadInfo(g_watch[i].id, &info) < 0)
         {
            memset(&g_watch[i], 0, sizeof(g_watch[0]));
            g_watch[i].tag = tag;
            g_watch[i].id = thid;
            return;
         }
      }
      return;
   }
   memset(&g_watch[g_nwatch], 0, sizeof(g_watch[0]));
   g_watch[g_nwatch].tag = tag;
   g_watch[g_nwatch].id = thid;
   g_nwatch++;
}

void plat_thread_report(char *buf, size_t cap)
{
   size_t n = 0;
   int i;
   if (!buf || !cap)
      return;
   buf[0] = '\0';
   for (i = 0; i < g_nwatch; i++)
   {
      SceKernelThreadInfo info;
      uint64_t run;
      memset(&info, 0, sizeof(info));
      info.size = sizeof(info);
      if (sceKernelGetThreadInfo(g_watch[i].id, &info) < 0)
         continue;            /* gone (its game ended) */
      run = (uint64_t)info.runClocks;
      n += (size_t)snprintf(buf + n, n < cap ? cap - n : 0,
                            "%s%s=c%d/%x/%u/%u/%u/%u/%ums", n ? " " : "",
                            g_watch[i].tag, (int)info.lastExecutedCpuId,
                            (unsigned)info.currentCpuAffinityMask >> 16,
                            (unsigned)(run - g_watch[i].run),
                            info.threadPreemptCount - g_watch[i].pre,
                            info.intrPreemptCount - g_watch[i].irq,
                            (unsigned)info.changeCpuCount - g_watch[i].moved,
                            (unsigned)(run / 1000u));   /* ms run, in total */
      g_watch[i].run = run;
      g_watch[i].pre = info.threadPreemptCount;
      g_watch[i].irq = info.intrPreemptCount;
      g_watch[i].moved = (unsigned)info.changeCpuCount;
      if (n >= cap)
         break;
   }
}

int plat_thread_pin(int core)
{
   if (core < 0 || core > 2)
      return 0;
   return sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(),
                                               SCE_KERNEL_CPU_MASK_USER_0
                                               << core) < 0 ? -1 : 0;
}

/* ---- a background thread ------------------------------------------------- */

#define PRIO_BG      0xB8      /* below the worker: whatever is left over */

static SceUID g_bg_thid = -1;
static void (*g_bg_fn)(void *);
static void *g_bg_arg;

static int bg_entry(SceSize args, void *argp)
{
   (void)args; (void)argp;
   g_bg_fn(g_bg_arg);
   return 0;
}

int plat_bg_start(void (*fn)(void *), void *arg)
{
   if (g_bg_thid >= 0)
      return -1;
   g_bg_fn = fn;
   g_bg_arg = arg;
   /* 64 KiB: sockets, a few paths, the CRC's reads come from the heap.
    * Pin to Core 1 so UI (Core 0), artfetch PNG/SD (Core 1), and np_https
    * TLS/Wi-Fi (Core 2) run in parallel without contending on Core 0. */
   g_bg_thid = sceKernelCreateThread("gbadhoc_bg", bg_entry, PRIO_BG,
                                     0x10000, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
   if (g_bg_thid < 0 || sceKernelStartThread(g_bg_thid, 0, NULL) < 0)
   {
      if (g_bg_thid >= 0)
         sceKernelDeleteThread(g_bg_thid);
      g_bg_thid = -1;
      return -1;
   }
   plat_thread_watch("bg", g_bg_thid);
   return 0;
}

int plat_bg_join(uint32_t timeout_us)
{
   SceUInt tmo = timeout_us;
   if (g_bg_thid < 0)
      return 1;
   if (sceKernelWaitThreadEnd(g_bg_thid, NULL, &tmo) < 0)
      return 0;
   sceKernelDeleteThread(g_bg_thid);
   g_bg_thid = -1;
   return 1;
}

static SceUID g_net_thid = -1;
static void (*g_net_fn)(void *);
static void *g_net_arg;

static int net_entry(SceSize args, void *argp)
{
   (void)args; (void)argp;
   g_net_fn(g_net_arg);
   return 0;
}

int plat_net_start(void (*fn)(void *), void *arg)
{
   if (g_net_thid >= 0)
      return -1;
   g_net_fn = fn;
   g_net_arg = arg;
   /* 256 KiB: SceHttp and SceSsl run the handshake on the caller's stack */
   g_net_thid = sceKernelCreateThread("gbadhoc_net", net_entry, PRIO_BG,
                                      0x40000, 0, 0, NULL);
   if (g_net_thid < 0 || sceKernelStartThread(g_net_thid, 0, NULL) < 0)
   {
      if (g_net_thid >= 0)
         sceKernelDeleteThread(g_net_thid);
      g_net_thid = -1;
      return -1;
   }
   plat_thread_watch("net", g_net_thid);
   return 0;
}

int plat_net_join(uint32_t timeout_us)
{
   SceUInt tmo = timeout_us;
   if (g_net_thid < 0)
      return 1;
   if (sceKernelWaitThreadEnd(g_net_thid, NULL, &tmo) < 0)
      return 0;
   sceKernelDeleteThread(g_net_thid);
   g_net_thid = -1;
   return 1;
}

static SceUID g_job_thid = -1;
static void (*g_job_fn)(void *);
static void *g_job_arg;
static int g_job_done;

static int job_entry(SceSize args, void *argp)
{
   (void)args; (void)argp;
   g_job_fn(g_job_arg);
   __atomic_store_n(&g_job_done, 1, __ATOMIC_RELEASE);
   return 0;
}

int plat_job_busy(void)
{
   if (g_job_thid < 0)
      return 0;
   if (!__atomic_load_n(&g_job_done, __ATOMIC_ACQUIRE))
      return 1;
   return !plat_job_join(0);
}

int plat_job_start(void (*fn)(void *), void *arg)
{
   if (g_job_thid >= 0)
   {
      if (!__atomic_load_n(&g_job_done, __ATOMIC_ACQUIRE))
         return -1;
      /* a finished one may still be there to be collected */
      if (!plat_job_join(1000))
         return -1;
   }
   g_job_fn = fn;
   g_job_arg = arg;
   __atomic_store_n(&g_job_done, 0, __ATOMIC_RELEASE);
   /* 128 KiB: the deflate's tables are on the heap, its frames are small */
   g_job_thid = sceKernelCreateThread("gbadhoc_job", job_entry, PRIO_BG,
                                      0x20000, 0, 0, NULL);
   if (g_job_thid < 0 || sceKernelStartThread(g_job_thid, 0, NULL) < 0)
   {
      if (g_job_thid >= 0)
         sceKernelDeleteThread(g_job_thid);
      g_job_thid = -1;
      return -1;
   }
   plat_thread_watch("job", g_job_thid);
   return 0;
}

int plat_job_join(uint32_t timeout_us)
{
   SceUInt tmo = timeout_us;
   if (g_job_thid < 0)
      return 1;
   if (sceKernelWaitThreadEnd(g_job_thid, NULL, &tmo) < 0)
      return 0;
   sceKernelDeleteThread(g_job_thid);
   g_job_thid = -1;
   return 1;
}

void plat_thread_sleep_us(uint32_t us)
{
   sceKernelDelayThread(us);
}

/* ---- the worker ------------------------------------------------------------- */

static SceUID g_wk_thid = -1, g_wk_sema = -1;
static void (*g_wk_step)(void);
static volatile int g_wk_run;
static uint32_t g_wk_period;

static int worker_entry(SceSize args, void *argp)
{
   (void)args; (void)argp;
   while (__atomic_load_n(&g_wk_run, __ATOMIC_ACQUIRE))
   {
      SceUInt tmo = g_wk_period;
      sceKernelWaitSema(g_wk_sema, 1, &tmo);   /* a wake, or the period */
      g_wk_step();
   }
   g_wk_step();                                /* the last pass */
   return 0;
}

int plat_worker_start(void (*step)(void), uint32_t period_us)
{
   if (g_wk_thid >= 0)
      return -1;
   g_wk_step = step;
   g_wk_period = period_us;
   /* Counting, with a ceiling: a burst of wakes collapses into a few. */
   g_wk_sema = sceKernelCreateSema("gbadhoc_io", 0, 0, 64, NULL);
   if (g_wk_sema < 0)
      return -1;
   __atomic_store_n(&g_wk_run, 1, __ATOMIC_RELEASE);
   g_wk_thid = sceKernelCreateThread("gbadhoc_io", worker_entry, PRIO_WORKER,
                                     0x10000, 0, 0, NULL);
   if (g_wk_thid < 0 || sceKernelStartThread(g_wk_thid, 0, NULL) < 0)
   {
      if (g_wk_thid >= 0)
         sceKernelDeleteThread(g_wk_thid);
      sceKernelDeleteSema(g_wk_sema);
      g_wk_thid = g_wk_sema = -1;
      __atomic_store_n(&g_wk_run, 0, __ATOMIC_RELEASE);
      return -1;
   }
   plat_thread_watch("io", g_wk_thid);
   return 0;
}

void plat_worker_wake(void)
{
   if (g_wk_sema >= 0)
      sceKernelSignalSema(g_wk_sema, 1);   /* an error = already at the cap */
}

void plat_worker_stop(void)
{
   (void)plat_worker_stop_checked();
}

int plat_worker_stop_checked(void)
{
   SceUInt tmo = 5000000;       /* the last pass may write a whole save */
   if (g_wk_thid < 0)
      return 1;
   __atomic_store_n(&g_wk_run, 0, __ATOMIC_RELEASE);
   sceKernelSignalSema(g_wk_sema, 1);
   if (sceKernelWaitThreadEnd(g_wk_thid, NULL, &tmo) < 0)
      return 0; /* the writer may still be inside card I/O */
   sceKernelDeleteThread(g_wk_thid);
   sceKernelDeleteSema(g_wk_sema);
   g_wk_thid = g_wk_sema = -1;
   return 1;
}

/* ---- the pad ---------------------------------------------------------------- */

static int g_face_swap;

void plat_pad_face_swap(int on) { g_face_swap = on ? 1 : 0; }

static uint32_t face_buttons(uint32_t b)
{
   if (g_face_swap && ((b & PLAT_BTN_CROSS) != 0) != ((b & PLAT_BTN_CIRCLE) != 0))
      b ^= PLAT_BTN_CROSS | PLAT_BTN_CIRCLE;
   return b;
}

/* The samples the controller service buffered since the last call (it keeps
 * the latest 64, one per refresh): every button seen down in one of them. */
unsigned plat_pad_pressed(void)
{
   static int have;
   static SceUInt64 last;
   SceCtrlData d[16];
   unsigned b = 0;
   int n, i;
   memset(d, 0, sizeof(d));
   n = sceCtrlPeekBufferPositive(0, d, 16);
   if (n <= 0)
      return 0;
   if (!have)
   {
      have = 1;
      last = d[n - 1].timeStamp;
      return 0;
   }
   for (i = 0; i < n; i++)
      if (d[i].timeStamp > last)
         b |= d[i].buttons;
   last = d[n - 1].timeStamp;
   return face_buttons(b);
}

void plat_pad_read(plat_pad *pad)
{
   SceCtrlData d;
   memset(&d, 0, sizeof(d));
   /* Peek, not Read: Read blocks until the next sample (a vblank). */
   if (sceCtrlPeekBufferPositive(0, &d, 1) < 0)
   {
      pad->buttons = 0;
      pad->lx = pad->ly = pad->rx = pad->ry = 128;
      return;
   }
   pad->buttons = face_buttons(d.buttons);  /* PLAT_BTN_* are SCE_CTRL_* */
   pad->lx = d.lx;
   pad->ly = d.ly;
   pad->rx = d.rx;
   pad->ry = d.ry;
}

void plat_pad_read_raw(plat_pad *pad)
{
   SceCtrlData d;
   memset(&d, 0, sizeof(d));
   if (sceCtrlPeekBufferPositive(0, &d, 1) < 0)
   {
      pad->buttons = 0;
      pad->lx = pad->ly = pad->rx = pad->ry = 128;
      return;
   }
   pad->buttons = d.buttons;
   pad->lx = d.lx;
   pad->ly = d.ly;
   pad->rx = d.rx;
   pad->ry = d.ry;
}

/* Player 2's port, or 0 when there is none (plat.h has the rule).
 *
 * What the SDK and the SDL / RetroArch Vita backends say: sceCtrl has five
 * ports.  Port 0 is the console's own controls (on a PS TV, the first paired
 * controller); ports 1..4 are the PAIRED controllers in order (DualShock 3 or
 * 4, or a plugin's virtual pad; SceCtrlPortInfo.port[] holds the type, 0 =
 * nobody).  On a PS TV port 0 and port 1 are the same first pad, so the
 * second pad is port 2, a third port 3, a fourth port 4 (SDL: "port 0 and 1
 * are the same controller ... start at port 2").  On a handheld the paired
 * pads come on 1.., and the plugins that pair two (ds34vita, ds4vita with
 * two pads) put the second on 2.  The answer is only "paired", never "has
 * been touched": a connected pad that lies idle counts. */
static int g_pad2_rescan;

static int pad2_port(void)
{
   static int port, age;
   if (g_pad2_rescan)
   {
      g_pad2_rescan = 0;
      age = 0;
   }
   if (age-- <= 0)
   {
      SceCtrlPortInfo info;
      age = 20;                  /* a controller appears within a third of a second */
      port = 0;
      memset(&info, 0, sizeof(info));
      if (sceCtrlGetControllerPortInfo(&info) >= 0)
         port = plat_pick_pad2_port(info.port, sceKernelIsPSVitaTV());
   }
   return port;
}

int plat_pad_ports(void)
{
   return pad2_port() ? 2 : 1;
}

/* A second controller's buttons as the app takes them: L1 and L2 are the
 * app's L, R1 and R2 its R (a DualShock has two of each and a Game Boy
 * Advance one), the sticks' clicks are nothing. */
static uint32_t pad2_buttons(unsigned b)
{
   uint32_t r = b & 0xF0F9u;      /* select start d-pad, the face buttons */
   if (b & (SCE_CTRL_L1 | SCE_CTRL_LTRIGGER))
      r |= PLAT_BTN_L;
   if (b & (SCE_CTRL_R1 | SCE_CTRL_RTRIGGER))
      r |= PLAT_BTN_R;
   return r;
}

int plat_pad_read2(plat_pad *pad)
{
   SceCtrlData d;
   int port = pad2_port();
   if (!port)
      return 0;
   memset(&d, 0, sizeof(d));
   d.lx = d.ly = d.rx = d.ry = 128;
   /* Ext2 reports a DualShock's L1/R1 and L2/R2 apart (the plain call folds
    * L1 into the Vita's L and drops L2); some setups refuse it: the plain
    * read then. */
   if (sceCtrlPeekBufferPositiveExt2(port, &d, 1) < 0 &&
       sceCtrlPeekBufferPositive2(port, &d, 1) < 0)
   {
      g_pad2_rescan = 1;         /* gone: look again at once */
      return 0;
   }
   pad->buttons = face_buttons(pad2_buttons(d.buttons));
   pad->lx = d.lx;
   pad->ly = d.ly;
   pad->rx = d.rx;
   pad->ry = d.ry;
   return 1;
}

/* The front panel, every finger on it (plat.h): the report is 1920x1088. */
int plat_touch_points(plat_touch_pt *out, int max)
{
   static int started;
   SceTouchData td;
   int i, n = 0;
   if (!started)
   {
      sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT,
                               SCE_TOUCH_SAMPLING_STATE_START);
      started = 1;
   }
   memset(&td, 0, sizeof(td));
   if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) < 0)
      return 0;
   for (i = 0; i < (int)td.reportNum && n < max; i++)
   {
      int x = td.report[i].x / 2, y = td.report[i].y / 2;
      out[n].x = x > 959 ? 959 : x;
      out[n].y = y > 543 ? 543 : y;
      n++;
   }
   return n;
}

/* The rear panel, every finger on it (plat.h): its own units (x 0..1919, y 108..889). */
int plat_rear_points(plat_touch_pt *out, int max)
{
   static int started;
   SceTouchData td;
   int i, n = 0;
   if (!started)
   {
      sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK,
                               SCE_TOUCH_SAMPLING_STATE_START);
      started = 1;
   }
   memset(&td, 0, sizeof(td));
   if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &td, 1) < 0)
      return 0;
   for (i = 0; i < (int)td.reportNum && n < max; i++)
   {
      out[n].x = td.report[i].x;
      out[n].y = td.report[i].y;
      n++;
   }
   return n;
}

/* ---- the motion sensor (plat.h) ------------------------------------------ */

static int g_motion_on;

int plat_motion_enable(int on)
{
   if (on == g_motion_on)
      return on && g_motion_on < 0 ? -1 : 0;
   if (on)
   {
      int rc = sceMotionStartSampling();
      g_motion_on = rc >= 0 ? 1 : -1;
      fe_evt("motion start rc=%08x", (unsigned)rc);
      return g_motion_on > 0 ? 0 : -1;
   }
   if (g_motion_on > 0)
      sceMotionStopSampling();
   g_motion_on = 0;
   return 0;
}

int plat_motion_read(plat_motion *m)
{
   SceMotionState st;
   if (g_motion_on <= 0)
      return -1;
   memset(&st, 0, sizeof(st));
   if (sceMotionGetState(&st) < 0)
      return -1;
   /* The accelerometer reads the reaction to gravity in g (face up on a
    * table: z = +1, held upright: y = +1): the right edge down reads
    * x = -1, the bottom edge down y = +1.  The gyro, rad/s, right-handed
    * about axes that point right, up and at the player. */
   m->right_g = -st.acceleration.x;
   m->down_g  = st.acceleration.y;
   m->rate_z  = st.angularVelocity.z;
   return 0;
}

/* ---- the camera (plat.h) --------------------------------------------------
 * Opened the way the VitaSDK camera sample does: ABGR into a CDRAM block
 * (256 KB, the unit the allocator hands out), read without waiting for the
 * next frame.  176x144 is plenty for a 128x112 picture. */
#define CAM_W 176
#define CAM_H 144
static int      g_cam_dev = -1;
static SceUID   g_cam_blk = -1;
static void    *g_cam_buf;
static int      g_cam_miss;
static int      g_cam_got;       /* a picture has arrived since it opened */

void plat_camera_close(void)
{
   if (g_cam_dev >= 0)
   {
      sceCameraStop(g_cam_dev);
      sceCameraClose(g_cam_dev);
   }
   if (g_cam_blk >= 0)
      sceKernelFreeMemBlock(g_cam_blk);
   g_cam_dev = -1;
   g_cam_blk = -1;
   g_cam_buf = NULL;
}

int plat_camera_open(int back)
{
   SceCameraInfo info;
   int rc;
   plat_camera_close();
   g_cam_blk = sceKernelAllocMemBlock("gbcamera", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                      256 * 1024, NULL);
   if (g_cam_blk < 0 || sceKernelGetMemBlockBase(g_cam_blk, &g_cam_buf) < 0)
   {
      fe_evt("camera open failed step=memblock");
      plat_camera_close();
      return -1;
   }
   memset(&info, 0, sizeof(info));
   info.size = sizeof(info);
   info.format = SCE_CAMERA_FORMAT_YUV420_PLANE;
   info.resolution = SCE_CAMERA_RESOLUTION_176_144;
   info.framerate = SCE_CAMERA_FRAMERATE_30_FPS;
   info.sizeIBase = CAM_W * CAM_H;
   info.sizeUBase = (CAM_W / 2) * (CAM_H / 2);
   info.sizeVBase = (CAM_W / 2) * (CAM_H / 2);
   info.pitch = 0;
   info.pIBase = g_cam_buf;
   info.pUBase = (uint8_t *)g_cam_buf + info.sizeIBase;
   info.pVBase = (uint8_t *)g_cam_buf + info.sizeIBase + info.sizeUBase;
   rc = sceCameraOpen(back ? SCE_CAMERA_DEVICE_BACK : SCE_CAMERA_DEVICE_FRONT, &info);
   if (rc < 0)
   {
      fe_evt("camera open failed rc=%08x", (unsigned)rc);
      plat_camera_close();
      return -1;
   }
   g_cam_dev = back ? SCE_CAMERA_DEVICE_BACK : SCE_CAMERA_DEVICE_FRONT;
   rc = sceCameraStart(g_cam_dev);
   if (rc < 0)
   {
      fe_evt("camera start failed rc=%08x", (unsigned)rc);
      plat_camera_close();
      return -1;
   }
   g_cam_miss = 0;
   g_cam_got = 0;
   fe_evt("camera open back=%d", back ? 1 : 0);
   return 0;
}

int plat_camera_read(uint8_t *out, int mirror)
{
   static uint8_t y[CAM_W * CAM_H];
   SceCameraRead rd;
   const uint8_t *p = (const uint8_t *)g_cam_buf;
   int rc;
   if (g_cam_dev < 0 || !p)
      return -1;
   memset(&rd, 0, sizeof(rd));
   rd.size = sizeof(rd);
   rd.mode = 1;
   rc = sceCameraRead(g_cam_dev, &rd);
   if (rc < 0)
   {
      /* no new frame yet (or a hiccup): the last picture stands.  A camera
       * that has been giving pictures and stops is called dead after about
       * one second of frames; a fresh one gets a few more to warm up. */
      return ++g_cam_miss > (g_cam_got ? 60 : 180) ? -1 : 1;
   }
   g_cam_miss = 0;
   g_cam_got = 1;
   /* YUV420 planar: pIBase starts with CAM_W x CAM_H Y-luma bytes (pitch 0). */
   sceClibMemcpy(y, p, sizeof(y));
   fe_gbcam_fit(y, CAM_W, CAM_H, CAM_W, mirror, out);
   return 0;
}

/* The twin's script (plat.h): never called on the console. */
int plat_script_touch(int *nx, int *ny)
{
   (void)nx; (void)ny;
   return 0;
}

const char *plat_script_ime(const char *title, const char *initial, int frames)
{
   (void)title; (void)initial; (void)frames;
   return NULL;
}
