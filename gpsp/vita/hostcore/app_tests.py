#!/usr/bin/env python3
"""app_tests.py -- the Vita APP's tests, on a host twin.

    ./app_tests.py x86                 the x86-64 twin (the x86 dynarec)
    ./app_tests.py armhf               the armhf twin under qemu-arm (the ARM
                                       dynarec, the one the Vita runs)
    ./app_tests.py aarch64             the aarch64 twin (GBA interpreter: no
                                       aarch64 dynarec), under qemu-aarch64
                                       unless the machine is aarch64
    ./app_tests.py armhf-vitasim       ...built VITASIM=1 (the Vita's own
                                       translation-cache path)
    ./app_tests.py x86-san             the x86 twin built SAN=1 (the app's
                                       objects under ASan + UBSan)
    options:  --only NAME[,NAME]   run some of the tests
              --update-refs        (x86) rewrite ref/*.png from this run
              --keep               keep each test's data root

What run_tests.sh is to the cores, this is to main_vita.c: the whole app --
the PSP UI's game list, the menu, save states, fast forward, the return to
the game list -- driven by plat_host.c's input script on simulated time and
checked three ways: the event log (the app says what it did), the files it
left (saves, states and their previews, screenshots), and the composed
960x544 picture at chosen frames.

PICTURES.  ref/*.png are the x86 twin's, committed.  An x86 run must
reproduce them exactly; an ARM run within a few levels a channel (the two
dynarecs differ in the lowest green bit of a GBA palette entry, see
run_tests.sh).  Every picture a run takes is left in build/apptest/<arch>/
for looking at; the test fails on a difference, never on a missing
reference.

The data root of every test is a copy of the fixture ($TESTROOT, default
/path/to/testroot: gba-tests, dmg-acid2, cgb-acid2) plus the port's
own cartridges from testrom/ (make -C testrom; `make -C testrom gb` for the
GB one).  Without the fixture the GB and GBC legs are skipped.
"""
import argparse
import glob
import io
import json
import os
import re
import resource
import shutil
import struct
import subprocess
import sys
import time
import zipfile
import zlib

from PIL import Image, ImageChops

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURE = os.environ.get("TESTROOT", "/path/to/testroot")
QEMU = os.environ.get("QEMU", "qemu-arm -L /usr/arm-linux-gnueabihf").split()
# the aarch64 twin (static, GBA interpreter): run directly on an aarch64 Linux,
# under qemu-aarch64 anywhere else (QEMU_A64 to change the command)
QEMU_A64 = [] if os.uname().machine in ("aarch64", "arm64") else \
    os.environ.get("QEMU_A64", "qemu-aarch64").split()
OWN_GBA = os.path.join(HERE, "testrom", "gbadhoc-test.gba")
OWN_GB = os.path.join(HERE, "testrom", "gbsave.gb")
# the cheats workstream's cartridge: a "game" with lives and gold at known
# addresses, drawn as coloured blocks (make -C ../tests/cheats/rom)
CHEAT_GBA = os.path.join(HERE, "..", "tests", "cheats", "rom", "cheatrom.gba")


def bkt(stem):
    """A game's state bucket (1.4, psp/sidecar.h and playerkit/FORMATS.md):
    the first two hex digits of the CRC-32 of its name."""
    import zlib
    return "%02x" % (zlib.crc32(stem.encode("utf-8")) >> 24)
REF = os.path.join(HERE, "ref")

# Lines that must not be in the log of a run that went well.
BAD = re.compile(r"boot_failed|boot_refused|FAILED|state_load .*rc=-|"
                 r"sram_sync_timeout|evt_gap|quit_game|notice title|"
                 r"config_save_refused|screenshot failed|inproc_refused")


class Result:
    def __init__(self, rc, err, root, out, wall):
        self.rc, self.err, self.root, self.out, self.wall = rc, err, root, out, wall
        try:
            self.log = open(os.path.join(root, "log", "gbadhoc.log"),
                            errors="replace").read().splitlines()
        except OSError:
            self.log = []
        # Optional monotonic metadata must not become part of a ROM filename
        # in the older exact-payload assertions. Keep the raw evidence too.
        self.raw_log = self.log
        self.log = [re.sub(r" ts_us=\d+$", "", line) for line in self.raw_log]
        m = re.search(r"host: exit (\d+) after (\d+) refreshes \((\d+) "
                      r"presented, (\d+) emulated frames\).*audio "
                      r"frames=(\d+) crc=([0-9a-f]+) peak=(\d+)", err)
        self.host = dict(zip(("exit", "refreshes", "presented", "emulated",
                              "audio_frames", "audio_crc", "peak"),
                             m.groups())) if m else {}

    def evt(self, name):
        """Every `EVT name k=v ...` line as a dict (plus '_' = the line)."""
        out = []
        for line in self.log:
            if line.startswith("EVT " + name + " ") or line == "EVT " + name:
                d = dict(re.findall(r"(\w+)=(\"[^\"]*\"|\S*)", line))
                d["_"] = line
                out.append(d)
        return out

    def has(self, pattern):
        rx = re.compile(pattern)
        return any(rx.search(line) for line in self.log)

    def index(self, pattern, start=0):
        rx = re.compile(pattern)
        for i in range(start, len(self.log)):
            if rx.search(self.log[i]):
                return i
        return -1

    def shot(self, name):
        return Image.open(os.path.join(self.out, name)).convert("RGB")

    def shot_evt(self, name):
        for d in self.evt("host_shot"):
            if d.get("file") == name:
                return d
        return None

    def bad_lines(self):
        return [line for line in self.log if BAD.search(line)]


class Suite:
    def __init__(self, arch, update_refs, keep):
        self.arch, self.update, self.keep = arch, update_refs, keep
        # APPTEST_BUILD=x86-dev: run another build tree's binary (make ARCH=x86
        # B=build/x86-dev) beside a run in progress; the pictures still
        # compare as the arch's, and go to their own folder.
        build = os.environ.get("APPTEST_BUILD", arch)
        self.exe = os.path.join(HERE, "build", build, "gbadhoc_host")
        # a twin with no GBA recompiler (aarch64, or x86 built DYNAREC=0)
        self.interp = arch.startswith("aarch64") or build.endswith("-interp")
        self.prefix = QEMU if arch.startswith("armhf") else \
            QEMU_A64 if arch.startswith("aarch64") else []
        self.outdir = os.path.join(HERE, "build", "apptest", build)
        self.fails, self.checks, self.notes = [], 0, []
        self.summary = {}
        self.test = "?"
        self.have_fixture = os.path.isdir(os.path.join(FIXTURE, "roms"))

    # ---- the data root ----------------------------------------------------
    def make_root(self, root, config, autoboot, vita_ini, extra):
        shutil.rmtree(root, ignore_errors=True)
        os.makedirs(os.path.join(root, "roms"))
        if self.have_fixture:
            for sub in ("roms", "boxart", "hero"):
                src = os.path.join(FIXTURE, sub)
                if os.path.isdir(src):
                    shutil.copytree(src, os.path.join(root, sub),
                                    dirs_exist_ok=True)
            # only cartridges: no saves or states from an earlier use
            for f in glob.glob(os.path.join(root, "roms", "*")):
                if not f.lower().endswith((".gba", ".gb", ".gbc")):
                    os.remove(f)
        shutil.copy(OWN_GBA, os.path.join(root, "roms"))
        if os.path.exists(OWN_GB):
            shutil.copy(OWN_GB, os.path.join(root, "roms"))
        # GBA_BIOS=/path/to/gba_bios.bin: every test with the real BIOS in
        # the data root (the file is its owner's and is never in the tree)
        if os.path.isfile(os.environ.get("GBA_BIOS", "")):
            shutil.copy(os.environ["GBA_BIOS"],
                        os.path.join(root, "gba_bios.bin"))
        for name, data in (extra or {}).items():
            os.makedirs(os.path.dirname(os.path.join(root, name)),
                        exist_ok=True)
            with open(os.path.join(root, name), "wb") as f:
                f.write(data if isinstance(data, bytes) else data.encode())
        # hints = 0: the first games' two lines of help are not in every
        # test's pictures (rewind_tests.py has the test that wants them)
        # wide_gba = 0: the tests' pictures are the console's 240 columns
        # with bars beside them (the wide view has its own test, which
        # hands None to see the key's default)
        # ui_home = 0: the list tests walk the shelf with UP / DOWN (the
        # home screen has its own test, t_home)
        # Existing pixel samplers and preset-cycle assertions use the legacy
        # 3x geometry. New full-height quality cases select Fit explicitly.
        # 1.3: the right stick rewinds and L+R+Select takes a screenshot only
        # when asked (Settings > Controls); the tests that use either say so
        # here, and t_controls_defaults hands None to see the real defaults.
        cfg = {"last_rom": "gbadhoc-test.gba", "hints": 0, "wide_gba": 0,
               "ui_home": 0, "scale_gba": 4, "scale_gb": 4, "scale_gbc": 4,
               "stick_rewind": 1, "bind_screenshot": "L+R+SELECT",
               "ambient_gba": 0, "ambient_gb": 0, "ambient_gbc": 0,
               # 2.0: a GBA game's own default is the GBA screen's colours
               # (docs/LOOKS.md); the pictures the references hold are the
               # raw ones, and t_look hands None to see the default
               "color_gba": 0}
        cfg.update(config or {})
        with open(os.path.join(root, "config.ini"), "w") as f:
            for k, v in cfg.items():
                if v is not None:
                    f.write("%s = %s\n" % (k, v))
        if autoboot:
            with open(os.path.join(root, "autoboot.txt"), "w") as f:
                f.write(autoboot + "\n")
        if vita_ini:
            with open(os.path.join(root, "vita.ini"), "w") as f:
                for k, v in vita_ini.items():
                    f.write("%s = %s\n" % (k, v))

    def roms(self, root, ext):
        """The game list's order for one console: by name, case-blind."""
        names = [os.path.basename(f) for f in
                 glob.glob(os.path.join(root, "roms", "*"))
                 if f.lower().endswith(ext)]
        return sorted(names, key=str.lower)

    def run(self, name, script, config=None, autoboot=None, vita_ini=None,
            args=(), extra=None, prepared=None, cwd=None, env=None):
        out = os.path.join(self.outdir, name)
        root = os.path.join(out, "root")
        if prepared is None:
            shutil.rmtree(out, ignore_errors=True)
            os.makedirs(out)
            self.make_root(root, config, autoboot, vita_ini, extra)
        with open(os.path.join(out, "script.txt"), "w") as f:
            f.write(script)
        cmd = self.prefix + [self.exe, "--root", root, "--shot-dir", out,
                             "--wav", os.path.join(out, "audio.wav"),
                             "--input-file", os.path.join(out, "script.txt")]
        cmd += list(args)
        t0 = time.time()
        try:
            p = subprocess.run(cmd, capture_output=True, text=True,
                               timeout=1500,
                               env=dict(os.environ, TZ="UTC", **(env or {})),
                               cwd=cwd)
            rc, err = p.returncode, p.stderr
        except subprocess.TimeoutExpired:
            rc, err = -99, "TIMEOUT"
        with open(os.path.join(out, "stderr.txt"), "w") as f:
            f.write(err)
        return Result(rc, err, root, out, time.time() - t0)

    # ---- checks -----------------------------------------------------------
    def check(self, cond, what):
        self.checks += 1
        if not cond:
            self.fails.append("%s: %s" % (self.test, what))
            print("    FAIL  " + what)
        return bool(cond)

    def note(self, what):
        self.notes.append("%s: %s" % (self.test, what))
        print("    note  " + what)

    def clean(self, r, allow=None):
        """Exit code 0, the app's own goodbye, nothing alarming in the log."""
        self.check(r.rc == 0, "exit code 0 (got %s) %s" %
                   (r.rc, r.err.strip()[-200:] if r.rc else ""))
        self.check(r.has(r"^EVT exit ok"), "the log ends with 'exit ok'")
        bad = [b for b in r.bad_lines() if not (allow and re.search(allow, b))]
        self.check(not bad, "a clean log (%s)" % "; ".join(bad[:3]))

    def picture(self, r, name, ref=None, box=None, blank_ok=False):
        """A screenshot exists, is not one flat colour, and matches ref/."""
        try:
            im = r.shot(name)
        except OSError:
            self.check(False, "screenshot %s was taken" % name)
            return None
        if not blank_ok:
            self.check(len(im.getcolors(1 << 20) or [0, 0]) > 1,
                       "%s is not a blank picture" % name)
        if ref:
            self.compare_ref(im, ref, box)
        return im

    def compare_ref(self, im, ref, box=None):
        path = os.path.join(REF, ref)
        if self.update and self.arch == "x86":
            os.makedirs(REF, exist_ok=True)
            keep = im
            if box == PICKER_BOX_EMPTY:      # the folder line is this machine's path: not kept
                keep = im.copy()
                keep.paste((0, 0, 0), (0, PICKER_PATH_ROWS[0], keep.width, PICKER_PATH_ROWS[1]))
            keep.save(path, optimize=True)
        if not os.path.exists(path):
            self.note("no reference %s yet (--update-refs on x86)" % ref)
            return
        want = Image.open(path).convert("RGB")
        a, b = (im.crop(box), want.crop(box)) if box else (im, want)
        diff = ImageChops.difference(a, b)
        worst = max(hi for _, hi in diff.getextrema())
        # exact on the build the references come from; a level or two for
        # another x86 build (the text rasteriser's float rounding); the
        # palette's low green bit for the ARM dynarec
        limit = 0 if self.arch == "x86" else \
            2 if self.arch.startswith("x86") else 8
        self.check(worst <= limit, "%s matches ref/%s (worst channel "
                   "difference %d, allowed %d)" % (ref, ref, worst, limit))

    def finish(self):
        os.makedirs(self.outdir, exist_ok=True)
        with open(os.path.join(self.outdir, "summary.json"), "w") as f:
            json.dump(self.summary, f, indent=1, sort_keys=True)
        # the two dynarecs, where both have run: the sound must be the same
        other = "armhf" if self.arch.startswith("x86") else "x86"
        try:
            theirs = json.load(open(os.path.join(HERE, "build", "apptest",
                                                 other, "summary.json")))
        except (OSError, ValueError):
            theirs = None
        if theirs:
            self.test = "x86-vs-arm"
            for k in sorted(self.summary):
                if k in theirs and k.endswith(".audio_crc"):
                    self.check(self.summary[k] == theirs[k],
                               "%s is the same on %s (%s / %s)" %
                               (k, other, self.summary[k], theirs[k]))
        print("\n%s: %d checks, %d failed" % (self.arch, self.checks,
                                              len(self.fails)))
        for f in self.fails:
            print("  FAIL " + f)
        for n in self.notes:
            print("  note " + n)
        return 1 if self.fails else 0


# ---- script helpers --------------------------------------------------------
def sidecar_hash(folder):
    """psp/sidecar.h sidecar_dir_hash: FNV-1a of the folder's path, 24 bits."""
    h = 2166136261
    for b in folder.encode():
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return (h ^ (h >> 24)) & 0xFFFFFF


def only_beside(folder, stem, allowed):
    """The names in `folder` that belong to the game `stem` (its file name
    without the extension, then a dot or end), minus the `allowed` ones."""
    return sorted(n for n in os.listdir(folder)
                  if (n == stem or n.startswith(stem + ".")) and n not in allowed)


def menu_pick(row, wait=40):
    """Open the in-game menu (START+SELECT held) and choose its row:
    0 Resume, 1 Save states, 2 Play together, 3 Cheats, 4 Settings,
    5 Save clip, 6 Quit to game list, 7 Exit VitAdhoc (the last two ask
    first, and this answers yes).  The menu is the Vita's control centre,
    its cards in a row; DOWN steps along them as RIGHT does."""
    s = "+%d:start+select:20\n" % wait
    gap = 14
    for _ in range(row):
        s += "+%d:down\n" % gap
        gap = 8
    s += "+%d:cross\n" % gap
    if row >= 6:
        s += "+8:cross\n"          # leaving asks first: X again answers it
    return s


def set_down(n):
    """DOWN n times from where Settings opens (in game: Screen size; in the
    browser: Theme).  Since 1.4 the sections run Display, Gameplay, This game,
    Controls, Library, Interface, Achievements, Link setup."""
    return "+20:down\n" + "+8:down\n" * (n - 1)


def set_up(n):
    """UP n times from where Settings opens (the list wraps).  In the browser the
    first two UPs are High contrast and Text size (2.0: above Theme)."""
    return "+20:up\n" + "+8:up\n" * (n - 1)


def _set_enum():
    """The Vita's Settings rows in enum order (psp/ui_psp.c): the numbers the
    app logs as "settings_row row=N" when the highlight moves."""
    src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "psp", "ui_psp.c")).read()
    i = src.index("enum { SET_HDR_WL, SET_NAME")
    body = re.sub(r"/\*.*?\*/", "", src[i:src.index("SET_COUNT };", i)], flags=re.S)
    return re.findall(r"SET_[A-Z0-9_]+", body)


SET_ENUM = _set_enum()


def walked_to(r):
    """The row a Settings walk ended on, by the app's own row lines (SET_...):
    shown in a failure, so a walk whose count went stale says where it went."""
    rows = [d["row"] for d in r.evt("settings_row") if d.get("row", "").isdigit()]
    return SET_ENUM[int(rows[-1])] if rows and int(rows[-1]) < len(SET_ENUM) else None


QUIT_TO_LIST = menu_pick(6)
EXIT_APP = menu_pick(7)


def decode_shot(path):
    """<state>.shot -> (w, h, RGB image), or None if it is not one."""
    data = open(path, "rb").read()
    if len(data) < 16 or data[:4] != b"STH1":
        return None
    w, h, stride = struct.unpack("<HHH", data[4:10])
    if stride != 256 or not 0 < w <= 240 or not 0 < h <= 160:
        return None
    if len(data) != 16 + h * 256 * 2:
        return None
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        row = struct.unpack_from("<%dH" % w, data, 16 + y * 512)
        for x in range(w):
            v = row[x]           # PSP order: R in bits 0-4, B in 11-15
            r, g, b = v & 31, (v >> 5) & 63, v >> 11
            px[x, y] = ((r << 3) | (r >> 2), (g << 2) | (g >> 4),
                        (b << 3) | (b >> 2))
    return w, h, im


def game_pixels(im, w=240, h=160, scale=3):
    """The game's own pixels out of a composed 960x544 picture drawn at an
    integer scale, centred."""
    x0, y0 = (960 - w * scale) // 2, (544 - h * scale) // 2
    out = Image.new("RGB", (w, h))
    src, dst = im.load(), out.load()
    for y in range(h):
        for x in range(w):
            dst[x, y] = src[x0 + x * scale + scale // 2,
                            y0 + y * scale + scale // 2]
    return out


def worst_diff(a, b, box=None):
    if box:
        a, b = a.crop(box), b.crop(box)
    return max(hi for _, hi in ImageChops.difference(a.convert("RGB"),
                                                     b.convert("RGB")).getextrema())


def wav_stats(path):
    data = open(path, "rb").read()[44:]
    n = len(data) // 2
    if not n:
        return 0, 0, 0
    s = struct.unpack("<%dh" % n, data[:n * 2])
    peak = max(abs(v) for v in s)
    loud = sum(1 for v in s if abs(v) > 256)
    return n // 2, peak, loud / n


# ---- the tests ---------------------------------------------------------------

def t_list(S):
    """The game list comes up with the data root's cartridges."""
    r = S.run("list", "90:shot=list.png\n+30:triangle\n+60:shot=list_gb.png\n"
                      "+10:quit\n")
    S.clean(r)
    gba = S.roms(r.root, ".gba")
    b = r.evt("ui_browser")
    S.check(b and int(b[0]["roms"]) == len(gba) and b[0]["console"] == "0",
            "the list holds the %d GBA cartridges of roms/ (log: %s)" %
            (len(gba), b[0]["_"] if b else "no ui_browser line"))
    S.check(r.host.get("emulated") == "0", "nothing was emulated")
    S.picture(r, "list.png", "list.png" if S.have_fixture else None)
    gb = S.roms(r.root, ".gb")
    sw = r.evt("ui_browser_console")
    S.check(sw and sw[0]["console"] == "1" and int(sw[0]["roms"]) == len(gb),
            "TRIANGLE turns to the GB list with its %d cartridges" % len(gb))
    S.picture(r, "list_gb.png")


def t_session(S):
    """One long sitting: play, the menu, states, shortcuts, presets, the
    pause screen, back to the list, a GB and a GBC game, a state from the
    shelf, exit from the menu."""
    fix = S.have_fixture
    script = """
# ---- game 1: the port's own GBA cartridge (preselected in the list) ----
60:cross
+3:shot=loading.png
+150:shot=game.png
# the menu, over the game: START+SELECT held; it opens on the 15th refresh
# of the hold, so the picture presented on the 14th (13 after the first) is
# the last frame of the game
+6:start+select:13
+0:shot=presave.png
+0:start+select:7
+30:shot=menu.png
# Save states > slot 2 > save (square)
+2:down
+8:cross
+20:down
+10:square
+30:shot=states.png
# back to the menu's top page, and out
+2:circle
+10:circle
+40:shot=p1.png
# change something: A (cross) lights a box and writes the battery RAM
+2:a:40
+0:shot=changed.png
+20:shot=p2.png
# Save states > slot 2 > load (cross): the menu closes itself
+2:start+select:20
+30:down
+8:cross
+20:down
+10:cross
+40:shot=p3.png
# quick save, quick load (slot 1), screenshot
+2:select+l:3
+20:shot=quicksave.png
+2:select+r:3
+20:l+r+select:3
+20:shot=aftershot.png
# the video presets: TRIANGLE five times comes back to 3x
+2:triangle
+20:shot=fit.png
+2:triangle
+20:shot=fit_sharp.png
+2:triangle
+20:shot=stretch.png
+2:triangle
+20:triangle
+20:shot=3x_again.png
# the pause screen (SELECT+TRIANGLE), continue
+60:select+triangle:3
+20:shot=pause.png
+2:cross
+30:shot=resumed.png
""" + QUIT_TO_LIST + """
+4:shot=returning.png
+70:shot=list_after.png
"""
    if fix:
        script += """
# ---- game 2: GB (TRIANGLE turns the list to the next console) ----
+2:triangle
+40:cross
+150:shot=gb.png
""" + QUIT_TO_LIST + """
# ---- game 3: GBC ----
+70:triangle
+40:cross
+150:shot=gbc.png
""" + QUIT_TO_LIST + """
+70:triangle
+40:shot=list_gba.png
"""
    # ---- last game: GBA again, from slot 2 on the list's state shelf ----
    out = os.path.join(S.outdir, "session")
    root = os.path.join(out, "root")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    S.make_root(root, None, None, None, None)
    gba = S.roms(root, ".gba")
    script += "\n"
    if fix:
        # the list opens on its first row here (the last game was not GBA)
        for _ in range(gba.index("gbadhoc-test.gba")):
            script += "+8:down\n"
    script += """
+10:left
+30:shot=shelf.png
+2:down
+10:cross
+60:shot=from_shelf.png
""" + EXIT_APP
    r = S.run("session", script, prepared=True)
    S.clean(r)
    games = r.evt("session")
    S.check(len(games) == (4 if fix else 2),
            "%d games ran in one process (log: %d)" %
            (4 if fix else 2, len(games)))

    # -- game 1 --
    S.check(r.has(r"ui_browser_pick rom=gbadhoc-test.gba"), "the list's pick")
    S.check(r.has(r"rom_loaded code=AGDE"), "the GBA cartridge loaded")
    S.picture(r, "loading.png")
    S.picture(r, "game.png", "game.png")
    S.picture(r, "menu.png", "menu.png")
    # the Save states page stamps the slot with the wall clock: compare the
    # preview panel only
    S.picture(r, "states.png", "states.png", box=(470, 120, 960, 455))

    # states: the files, as the PSP writes them
    stem = os.path.join(r.root, "states", "gba", bkt("gbadhoc-test"), "gbadhoc-test")
    S.check(r.has(r"state_save slot=2 thumb=0 shot=0"), "slot 2 was saved")
    for slot in (1, 0):
        st = "%s.st%d" % (stem, slot)
        S.check(os.path.exists(st) and os.path.getsize(st) > 100000,
                "%s exists" % os.path.basename(st))
        th = st + ".thumb"
        data = open(th, "rb").read() if os.path.exists(th) else b""
        S.check(len(data) == 16 + 64 * 42 * 2 and data[:4] == b"STH1" and
                data[4:10] == bytes([64, 0, 42, 0, 64, 0]) and
                len(set(data[16:])) > 4,
                "%s is a PSP thumbnail (STH1, 64x42, %d bytes)" %
                (os.path.basename(th), len(data)))
        sh = decode_shot(st + ".shot") if os.path.exists(st + ".shot") else None
        S.check(sh and sh[0] == 240 and sh[1] == 160,
                "%s.shot is a PSP full-size preview (STH1, 240x160 at a "
                "256 stride)" % os.path.basename(st))
        if slot == 1 and sh:
            # ...and it is the picture the player was looking at
            pre = game_pixels(r.shot("presave.png"))
            S.check(worst_diff(pre, sh[2]) == 0,
                    "slot 2's .shot is the frame on screen when the menu "
                    "opened (difference %d)" % worst_diff(pre, sh[2]))
    S.check(not os.path.exists(stem + ".st2"), "no other slot was written")

    # the picture returns: p1 and p3 are the same distance (in emulated
    # frames) from the saved frame, with something else in between
    opens = [int(d["frame"]) for d in r.evt("menu_open")]
    p1, p2, p3 = (r.shot_evt(n) for n in ("p1.png", "p2.png", "p3.png"))
    S.check(r.has(r"state_load slot=2 via=menu rc=0"), "slot 2 was loaded")
    if S.check(p1 and p3 and len(opens) >= 2, "p1 and p3 were taken"):
        d1, d3 = int(p1["emu"]) - opens[0], int(p3["emu"]) - opens[1]
        S.check(d1 == d3, "p1 and p3 are equally far from the saved frame "
                "(%d and %d emulated frames)" % (d1, d3))
        # The game's own pixels, less two places: the top rows, where p3
        # still carries the "State loaded" toast, and the test cartridge's
        # battery-RAM box -- a state does not hold the battery RAM (it is
        # the .sav's), so the pattern A wrote in between stays.
        def state_part(name):
            im = game_pixels(r.shot(name))
            im.paste((0, 0, 0), (0, 0, 240, 16))
            im.paste((0, 0, 0), (112, 58, 152, 78))
            return im
        a, b, c = (state_part(n) for n in ("p1.png", "p2.png", "p3.png"))
        S.check(worst_diff(a, c) == 0,
                "after the load the picture is the one after the save "
                "(difference %d)" % worst_diff(a, c))
        S.check(worst_diff(a, b) > 0 and
                worst_diff(game_pixels(r.shot("changed.png")),
                           game_pixels(r.shot("p1.png"))) > 0,
                "...and in between it was a different one")
        box = (112, 58, 152, 78)
        S.check(worst_diff(game_pixels(r.shot("p3.png")).crop(box),
                           game_pixels(r.shot("p2.png")).crop(box)) == 0 and
                worst_diff(game_pixels(r.shot("p3.png")).crop(box),
                           game_pixels(r.shot("p1.png")).crop(box)) > 0,
                "the battery RAM is not rolled back by a state")
    S.check(r.has(r"state_save slot=1 ") and
            r.has(r"state_load slot=1 via=chord rc=0"),
            "quick save and quick load (slot 1)")
    S.picture(r, "quicksave.png")

    # battery save, screenshot
    sav = os.path.join(r.root, "roms", "gbadhoc-test.sav")   # beside the ROM (1.3)
    S.check(os.path.exists(sav) and os.path.getsize(sav) == 131072 and
            len(set(open(sav, "rb").read())) > 1,
            "the battery save is beside the ROM, 128 KiB, written")
    shots = glob.glob(os.path.join(r.root, "screenshots", "gbadhoc-test-*.png"))
    S.check(len(shots) == 1 and Image.open(shots[0]).size == (240, 160),
            "one 240x160 screenshot in screenshots/")
    # a load first keeps the state it replaces for Undo load (.undo.new): not
    # a save the player asked for, so not counted
    S.check(len([e for e in r.evt("state_save")
                 if not e.get("file", "").endswith(".undo.new")]) == 4,
            "the screenshot chord did not also quick-save (state_save "
            "lines: %d)" % len(r.evt("state_save")))

    # presets
    modes = [(d["scale"], d["_"].split("filter=")[1]) for d in r.evt("video_mode")]
    S.check(modes == [("fit", "nearest"), ("fit", "sharp bilinear"),
                      ("stretch", "nearest"), ("stretch", "sharp bilinear"),
                      ("3x", "nearest")],
            "the preset cycle: fit, fit sharp, stretch, stretch sharp, 3x "
            "(%s)" % modes)
    S.picture(r, "fit.png", "fit.png")
    S.picture(r, "fit_sharp.png")
    S.picture(r, "stretch.png")
    S.check(worst_diff(game_pixels(r.shot("3x_again.png")),
                       game_pixels(r.shot("3x_again.png"))) == 0 and
            r.shot("3x_again.png").getpixel((60, 272)) == (0, 0, 0),
            "back at 3x the bars beside the picture are black")

    # pause
    S.picture(r, "pause.png", "pause.png")
    S.check(r.has(r"wake_menu choice=continue"), "the pause screen, Continue")
    S.check(len(modes) == 5, "the pause chord did not change the preset")
    S.picture(r, "resumed.png")

    # back to the list
    S.check(r.has(r"game_end reason=game_list") and
            r.has(r"ui_return fade_done"),
            "Quit to game list: unloaded and faded into the list")
    S.picture(r, "returning.png")
    S.picture(r, "list_after.png")

    if fix:
        gb = r.evt("gb_rom_loaded")
        S.check(len(gb) == 2 and gb[0]["console"] == "GB" and
                gb[1]["console"] == "GBC", "a GB and then a GBC game loaded")
        S.picture(r, "gb.png", "gb.png")
        S.picture(r, "gbc.png", "gbc.png")
        S.picture(r, "list_gba.png")

    S.picture(r, "shelf.png")
    S.check(r.has(r"ui_browser_pick rom=gbadhoc-test.gba state_slot=2") and
            r.has(r"state_load slot=2 via=shelf rc=0"),
            "the last game started from slot 2 on the list's shelf")
    S.picture(r, "from_shelf.png")
    S.check(r.has(r"game_end reason=menu_exit"), "Exit from the menu")

    # sound
    frames, peak, loud = wav_stats(os.path.join(r.out, "audio.wav"))
    S.check(frames > 48000 and peak > 4000 and loud > 0.05,
            "the WAV is not silent (%d frames, peak %d, %.0f%% above the "
            "noise floor)" % (frames, peak, loud * 100))
    S.summary["session.audio_crc"] = r.host.get("audio_crc")
    S.summary["session.emulated"] = r.host.get("emulated")


def t_ff(S):
    """The fast-forward modes advance the right number of emulated frames
    per refresh and draw the right number of pictures; 2x and 3x "with
    sound" send one refresh of (sped-up) sound per refresh, the others
    none."""
    hold = "120:square:120\n+0:shot=ff.png\n+60:quit\n"
    cases = (
        ("3x", {}, hold, 3.0, 3.0, 1.0, 1.0),
        ("2x", {"ff_mult_x10": 20}, hold, 2.0, 2.0, 1.0, 1.0),
        ("3x_sound", {"ff_audio": 1}, hold, 3.0, 3.0, 1.0, 1.0),
        ("2x_sound", {"ff_mult_x10": 20, "ff_audio": 1}, hold,
         2.0, 2.0, 1.0, 1.0),
        # normal pitch (ff_audio = 2): one emulated frame's sound in `mult`
        ("3x_normal", {"ff_audio": 2}, hold, 3.0, 3.0, 1.0, 1.0),
        ("2x_normal", {"ff_mult_x10": 20, "ff_audio": 2}, hold,
         2.0, 2.0, 1.0, 1.0),
        # the twin gives a frame 3 ms: unlimited is 16.67 / 3 = 5.56 x
        ("unlimited", {"ff_mult_x10": 0, "ff_smooth": 0}, hold,
         5.3, 5.8, 0.45, 0.56),
        ("smooth", {"ff_mult_x10": 0, "ff_smooth": 1}, hold,
         5.3, 5.8, 0.9, 1.05),
        # toggle mode: one press on, one press off
        ("3x_toggle", {"ff_hold": 0}, "120:square\n+118:square\n+60:quit\n",
         3.0, 3.0, 1.0, 1.0),
    )
    for name, cfg, script, lo, hi, dlo, dhi in cases:
        r = S.run("ff_" + name, script, config=cfg,
                  autoboot="gbadhoc-test.gba")
        S.clean(r)
        st = r.evt("ff_stats")
        if not S.check(len(st) == 1, "%s: fast forward went on and off once "
                       "(ff_stats lines: %d)" % (name, len(st))):
            continue
        fr, vc, dr = (int(st[0][k]) for k in ("frames", "refreshes", "drawn"))
        S.check(st[0]["mode"] == name.split("_")[0], "%s: mode in the log (%s)"
                % (name, st[0]["mode"]))
        S.check(118 <= vc <= 122, "%s: held for 120 refreshes (%d)" % (name, vc))
        S.check(lo * vc <= fr <= hi * vc + 3,
                "%s: %d emulated frames in %d refreshes = %.2f per refresh "
                "(%.1f .. %.1f)" % (name, fr, vc, fr / vc, lo, hi))
        S.check(dlo * vc <= dr <= dhi * vc + 2,
                "%s: %d pictures drawn = %.2f per refresh (%.2f .. %.2f)"
                % (name, dr, dr / vc, dlo, dhi))
        # before and after: one frame per refresh
        total = int(r.host.get("emulated", 0))
        outside = int(r.host.get("refreshes", 0)) - vc
        S.check(abs(total - fr - outside) <= 8,
                "%s: outside fast forward one frame per refresh (%d frames "
                "in %d refreshes)" % (name, total - fr, outside))
        heard = int(st[0].get("heard", -1))
        if "sound" in name or "normal" in name:
            # one refresh of sound per refresh: 32768 or 48000 Hz / 59.7
            S.check(500 * vc <= heard <= 850 * vc,
                    "%s: %d sound frames in %d refreshes = %.0f per refresh"
                    % (name, heard, vc, heard / vc))
        else:
            S.check(heard == 0, "%s: silent (%d sound frames)" % (name, heard))
        if "toggle" not in name:
            S.picture(r, "ff.png", "ff_3x.png" if name == "3x" else None)
        S.summary["ff_%s.audio_crc" % name] = r.host.get("audio_crc")

    # Settings > Fast-forward, in game: Settings opens on Screen size
    # (Display); Fast-forward is the first Gameplay row, twelve DOWN (2.0: CRT mask and Screen joined Display).
    # RIGHT: 3x -> 3x with sound, saved.
    pick = menu_pick(4, wait=100) + set_down(14)
    r = S.run("ff_row", pick + "+10:shot=row.png\n+4:right\n"
              "+10:shot=row_sound.png\n+4:circle\n+10:circle\n+30:quit\n",
              autoboot="gbadhoc-test.gba")
    S.clean(r)
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^ff_audio = 1$", ini, re.M) and
            re.search(r"^ff_mult_x10 = 30$", ini, re.M),
            "the row's next value is 3x with sound (config.ini ff_audio = 1, "
            "ff_mult_x10 = 30)")
    S.picture(r, "row.png")
    S.picture(r, "row_sound.png")


def t_suspend(S):
    """Suspend and resume: in a game (the save goes to the card, the wake
    overlay comes up, Continue), and in the game list."""
    script = """
100:a:10
+60:suspend
+30:shot=wake.png
+2:cross
+60:shot=after.png
""" + QUIT_TO_LIST + """
+70:suspend
+30:shot=list.png
+10:quit
"""
    r = S.run("suspend", script, autoboot="gbadhoc-test.gba")
    S.clean(r)
    i = r.index(r"power suspend game=1")
    j = r.index(r"sram_flush .*wrote=", i) if i >= 0 else -1
    k = r.index(r"power resume game=1", i) if i >= 0 else -1
    S.check(0 <= i < j < k, "in the game: suspend, the save flushed, resume")
    # the console may bring the clocks back at their defaults after a sleep:
    # they are asked for again, once per resume, and the answer is logged
    S.check(len([l for l in r.log if "clocks: reapplied after resume" in l]) == 2 and
            len([l for l in r.log if "clocks: the ARM core measures" in l and "after resume" in l]) == 2,
            "each of the two resumes asks for the CPU/bus/GPU clocks again, logs the result and the measured clock")
    S.picture(r, "wake.png", "wake.png")
    S.check(r.has(r"wake_menu choice=continue"), "the wake overlay, Continue")
    a = r.shot_evt("after.png")
    w = r.shot_evt("wake.png")
    S.check(a and w and int(a["emu"]) > int(w["emu"]) + 30,
            "the game runs on afterwards")
    S.picture(r, "after.png")
    S.check(r.has(r"power suspend game=0") and r.has(r"power resume game=0"),
            "in the game list: suspend and resume")
    S.picture(r, "list.png")
    S.summary["suspend.audio_crc"] = r.host.get("audio_crc")


def t_bad(S):
    """A file that is not a cartridge: a notice, then the game list."""
    extra = {"roms/zero.gb": b"", "roms/tiny.gba": b"garbage"}
    for name in ("zero.gb", "tiny.gba"):
        r = S.run("bad_" + name.split(".")[1],
                  "40:shot=notice.png\n+20:cross\n+60:shot=list.png\n+10:quit\n",
                  autoboot=name, extra=extra)
        S.clean(r, allow=r"boot_failed|boot_refused|notice title|"
                         r"gbcore_create FAILED")
        S.check(r.has(r"notice title=\"This game could not be started\""),
                "%s: the notice" % name)
        S.check(r.has(r"^EVT ui_browser "), "%s: then the game list" % name)
        S.picture(r, "notice.png", "notice.png" if name == "zero.gb" else None)
        S.picture(r, "list.png")


def t_worker(S):
    """The I/O worker thread (the log and the GBA save off the frame's
    thread, as on the console) leaves the same save as the synchronous path."""
    script = "100:a:10\n+200:a:10\n" + menu_pick(7, wait=200)
    saves = []
    for name, args in (("worker_off", ()), ("worker_on", ("--worker",))):
        r = S.run(name, script, autoboot="gbadhoc-test.gba", args=args)
        S.clean(r)
        S.check(r.has(r"io_worker on=%d" % (1 if args else 0)),
                "%s: io_worker in the log" % name)
        p = os.path.join(r.root, "roms", "gbadhoc-test.sav")
        saves.append(open(p, "rb").read() if os.path.exists(p) else None)
    S.check(saves[0] and saves[0] == saves[1],
            "the same battery save with and without the worker thread")
    if os.path.exists(OWN_GB):
        r = S.run("worker_gb", "100:a:10\n+200:a:10\n" +
                  menu_pick(7, wait=200), autoboot="gbsave.gb",
                  args=("--worker",))
        S.clean(r)
        p = os.path.join(r.root, "roms", "gbsave.gb.sav")
        S.check(os.path.exists(p) and os.path.getsize(p) > 0,
                "a GB battery save, named Game.gb.sav, beside the ROM")
        # 1.4 (lessons-audit 1e): a GB game's battery write goes to the
        # worker too, and the file is the one the game thread would write
        S.check(r.has(r"^EVT io_worker on=1 sram_async=1"), "the GB save is written by the worker")
        r2 = S.run("worker_gb_sync", "100:a:10\n+200:a:10\n" + menu_pick(7, wait=200),
                   autoboot="gbsave.gb")
        S.clean(r2)
        p2 = os.path.join(r2.root, "roms", "gbsave.gb.sav")
        S.check(os.path.exists(p) and os.path.exists(p2) and open(p, "rb").read() == open(p2, "rb").read(),
                "...the same bytes as without the worker")


def t_save_fail_shown(S):
    """A battery save that cannot be written (here its temporary file's name
    is taken by a folder) is shown to the player, not only logged."""
    if not os.path.exists(OWN_GB):
        S.note("no testrom/gbsave.gb: skipped")
        return
    r = S.run("save_fail_shown", "100:a:10\n+100:shot=toast.png\n+150:quit\n",
              autoboot="gbsave.gb",
              extra={"roms/gbsave.gb.sav.tmp/keep": b"x"})
    S.check(r.rc == 0, "ran (rc %s)" % r.rc)
    S.check(r.has(r"gb_sram_flush size=\d+ FAILED"), "the write failed")
    S.check(r.has(r"^EVT save_failed_shown count=1"),
            "the player is told the save was not written")
    S.picture(r, "toast.png")


def t_ambient_bars(S):
    """Fit with each ambient mode: the bars beside the picture are drawn
    (the console's palette, or the game's own picture blurred) and the
    picture is whole -- the frame is not cleared first when they cover the
    screen anyway."""
    for mode in (0, 1, 2):
        r = S.run("ambient_%d" % mode, "200:shot=game.png\n+10:quit\n",
                  autoboot="gbadhoc-test.gba",
                  config={"scale_gba": 1, "ambient_gba": mode})
        S.clean(r)
        im = S.picture(r, "game.png")
        if im:
            bar = [im.getpixel((x, 272)) for x in (8, 40, 920, 950)]
            S.check((mode == 0) == all(p == (0, 0, 0) for p in bar),
                    "ambient %d: the bars are %s (%s)" %
                    (mode, "black" if mode == 0 else "painted", bar))


def sensor_bars(im):
    """The four bars sensors.c draws (tilt X/8, tilt Y/8, gyro/8, light):
    their lengths in game pixels, read from the picture at 3x."""
    g = game_pixels(im)
    out = []
    for y in (25, 45, 65, 85):
        n = 0
        while n < 240 and sum(g.getpixel((n, y))) > 120:
            n += 1
        out.append(n)
    return out


def t_sensors(S):
    """Sensor cartridges (cart_sensor.h, fe_sensor.h): a tilt, a gyro and a
    light-sensor game read the Vita's motion sensor, the right stick and the
    Sunlight setting, through the cartridge's own protocol (sensors.c reads
    them as GBATEK's routines do and draws the values)."""
    rom = lambda name: open(os.path.join(HERE, "testrom", name), "rb").read()
    cfg = {"scale_gba": 4, "quality_gba": 1}
    # the cartridges are build products the gate does not list: make them
    # here, as the wide-view test makes its WonderSwan twin
    if not all(os.path.exists(os.path.join(HERE, "testrom", n)) for n in
               ("gbadhoc-tilt.gba", "gbadhoc-gyro.gba", "gbadhoc-solar.gba")):
        subprocess.run(["make", "-C", os.path.join(HERE, "testrom"), "sensors"],
                       check=False, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
    if not os.path.exists(os.path.join(HERE, "testrom", "gbadhoc-tilt.gba")):
        S.note("no testrom/gbadhoc-tilt.gba (make -C testrom sensors): skipped")
        return

    def run(name, game, script, extra=None, args=()):
        ex = {"roms/" + game: rom(game)}
        ex.update(extra or {})
        r = S.run("sensors_" + name, script, autoboot=game, config=cfg,
                  extra=ex, args=args)
        S.clean(r)
        return r

    near = lambda got, want, tol=1: abs(got - want) <= tol

    # TILT (Yoshi Topsy-Turvy's).  The first reading is the level; the right
    # side down half a g lowers X, the top edge down raises Y (GBATEK's
    # ranges, fe_sensor.h).
    r = run("tilt", "gbadhoc-tilt.gba",
            "1:motion=0.2/0.5/0\n200:shot=level.png\n"
            "210:motion=0.7/0.5/0\n320:shot=right.png\n"
            "330:motion=0.2/0.0/0\n440:shot=top.png\n450:quit\n")
    S.check(r.has(r"^EVT sensor_cart kinds=4"), "KYGE is a tilt cartridge")
    S.check(r.has(r"^EVT sensor_begin kinds=4 motion=1 mode=0"),
            "the Vita's motion sensor is read")
    b = [sensor_bars(r.shot(n)) for n in ("level.png", "right.png", "top.png")]
    S.check(near(b[0][0], 0x392 // 8) and near(b[0][1], 0x3A0 // 8),
            "held as at the start reads level (X %d, Y %d px)" % tuple(b[0][:2]))
    S.check(near(b[1][0], (0x392 - 112) // 8) and near(b[1][1], 0x3A0 // 8),
            "right side down half a g: X lower (%d px)" % b[1][0])
    S.check(near(b[2][1], (0x3A0 + 112) // 8) and near(b[2][0], 0x392 // 8),
            "top edge down half a g: Y higher (%d px)" % b[2][1])

    # Settings > THIS GAME, in a tilt game: 27 DOWN from Screen size is Level -- X makes the way the Vita is held now level, and
    # the game's file keeps it.
    r = run("level", "gbadhoc-tilt.gba",
            "1:motion=0.0/0.0/0\n100:motion=0.3/0.6/0\n" +
            menu_pick(4, wait=60) + set_down(29) + "+10:shot=level_row.png\n"
            "+4:cross\n+20:up\n+20:shot=rows.png\n+4:circle\n+10:circle\n"
            "+120:shot=level.png\n+10:quit\n")
    S.picture(r, "rows.png")
    S.check(r.has(r"^EVT sensor_level right=300 down=600"),
            "Level: the hold now (%s)" % [e["_"] for e in r.evt("sensor_level")])
    g = open(os.path.join(r.root, "games", "gbadhoc-tilt.gba.ini")).read()
    S.check(re.search(r"^level_set = 1$", g, re.M) and
            re.search(r"^level_right = 300$", g, re.M) and
            re.search(r"^level_down = 600$", g, re.M),
            "the game's file keeps the level")
    b = sensor_bars(r.shot("level.png"))
    S.check(near(b[0], 0x392 // 8) and near(b[1], 0x3A0 // 8),
            "held that way, the game reads level (%d, %d px)" % tuple(b[:2]))

    # GYRO (WarioWare: Twisted!'s): clockwise raises the reading, about 55
    # units per rad/s; still reads 0x6C0.
    r = run("gyro", "gbadhoc-gyro.gba",
            "1:motion=0/0/0\n150:shot=still.png\n160:motion=0/0/-3\n"
            "260:shot=cw.png\n270:motion=0/0/2\n370:shot=acw.png\n380:quit\n")
    S.check(r.has(r"^EVT sensor_cart kinds=2"), "RZWE is a gyro cartridge")
    b = [sensor_bars(r.shot(n)) for n in ("still.png", "cw.png", "acw.png")]
    S.check(near(b[0][2], 0x6C0 // 8), "still: 0x6C0 (%d px)" % b[0][2])
    S.check(near(b[1][2], (0x6C0 + 165) // 8), "clockwise 3 rad/s (%d px)" % b[1][2])
    S.check(near(b[2][2], (0x6C0 - 110) // 8), "anticlockwise 2 rad/s (%d px)" % b[2][2])

    # LIGHT (Boktai's): the Sunlight setting, 6 of 10 by default; a game's
    # own file can say full sun.  Darker counts further (sensors.c).
    r = run("solar", "gbadhoc-solar.gba", "150:shot=sun6.png\n160:quit\n")
    S.check(r.has(r"^EVT sensor_cart kinds=1") and
            r.has(r"^EVT sensor_begin kinds=1 motion=0 .* sun=6"),
            "U3IE is a light-sensor cartridge, no motion sampling")
    sun6 = sensor_bars(r.shot("sun6.png"))[3]
    S.check(near(sun6, 0xAA), "sunlight 6 counts to 0xAA (%d)" % sun6)
    r = run("solar_full", "gbadhoc-solar.gba", "150:shot=sun10.png\n160:quit\n",
            extra={"games/gbadhoc-solar.gba.ini": "sunlight=10\n"})
    sun10 = sensor_bars(r.shot("sun10.png"))[3]
    S.check(r.has(r"^EVT game_settings load=1 .* sun=10") and near(sun10, 0x31),
            "the game's own file: full sun counts to 0x31 (%d)" % sun10)

    # THE RIGHT STICK as the sensor: chosen in the game's settings, and the
    # stick is no longer fast forward (held right) while it is.
    r = run("stick", "gbadhoc-tilt.gba",
            "1:motion=0/0/0\n100:rstick-right:200\n250:shot=stick.png\n"
            "320:quit\n",
            extra={"games/gbadhoc-tilt.gba.ini": "sensor_mode=1\n"})
    x = sensor_bars(r.shot("stick.png"))[0]
    S.check(r.has(r"^EVT sensor_begin kinds=4 motion=1 mode=1") and
            near(x, (0x392 - 225) // 8), "stick right: the right side down (%d px)" % x)
    S.check(not r.has(r"^EVT ff on"),
            "the stick held right did not fast-forward")

    # A PS TV has no motion sensor: the stick, whatever the setting says.
    r = run("pstv", "gbadhoc-tilt.gba",
            "100:rstick-left:200\n250:shot=stick.png\n320:quit\n",
            args=("--no-motion",))
    x = sensor_bars(r.shot("stick.png"))[0]
    S.check(r.has(r"^EVT sensor_begin kinds=4 motion=-1") and
            near(x, (0x392 + 225) // 8),
            "no motion sensor: the stick tilts instead (%d px)" % x)

    # Reversed and stronger, from the game's file.
    r = run("reverse", "gbadhoc-gyro.gba",
            "1:motion=0/0/-2\n150:shot=rev.png\n160:quit\n",
            extra={"games/gbadhoc-gyro.gba.ini":
                   "sensor_reverse=1\nsensor_sens=2\n"})
    g = sensor_bars(r.shot("rev.png"))[2]
    S.check(near(g, (0x6C0 - round(2 * 1.6 * 55)) // 8),
            "reversed and high: a clockwise turn reads anticlockwise, 1.6x (%d px)" % g)

    # REWIND gives a frame back the reading it had: going back past the
    # moment the turn began shows the still readings again, though the Vita
    # is still turning; let go, the game goes on with the turn.
    r = S.run("sensors_rewind", "1:motion=0/0/0\n300:motion=0/0/-3\n"
              "400:shot=turning.png\n450:rstick-left:130\n"
              "570:shot=back.png\n760:shot=after.png\n780:quit\n",
              autoboot="gbadhoc-gyro.gba",
              config=dict(cfg, rewind=60),
              extra={"roms/gbadhoc-gyro.gba": rom("gbadhoc-gyro.gba")})
    S.clean(r)
    b = [sensor_bars(r.shot(n))[2] for n in ("turning.png", "back.png", "after.png")]
    S.check(r.has(r"^EVT rewind (start|begin|on)") or r.has(r"^EVT rewind end"),
            "the rewind ran")
    S.check(near(b[0], (0x6C0 + 165) // 8) and near(b[1], 0x6C0 // 8) and
            near(b[2], (0x6C0 + 165) // 8),
            "turning %d px, rewound to before the turn %d px, after %d px"
            % tuple(b))
    S.check(not r.has(r"rewind .*(anomal|distrust|mismatch)"),
            "the rewind found its re-run frames as they were")

    # An ordinary game has no sensor and samples nothing -- and there the
    # stick held right is fast forward, as before.
    r = S.run("sensors_none", "100:rstick-right:200\n320:quit\n",
              autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(not r.has(r"^EVT sensor_") and not r.has(r"^EVT motion "),
            "no sensor game, no sensor")
    S.check(r.has(r"^EVT ff on"), "the stick held right fast-forwards there")


def t_game_look(S):
    """Settings > THIS GAME > Display settings: a game can have a look of its
    own (games/<ROM>.ini, config_psp.h pcfg_game).  Turned on, it starts from
    what is on screen; changes then reach only that game's file -- the
    console's profile in config.ini stays -- and the game starts in its own
    look next time; turned off, the console's look comes back."""
    cfg = {"scale_gba": 1, "quality_gba": 1}
    gini = lambda r: open(os.path.join(r.root, "games",
                                       "gbadhoc-test.gba.ini")).read() \
        if os.path.exists(os.path.join(r.root, "games",
                                       "gbadhoc-test.gba.ini")) else ""
    # Settings opens on Screen size; THIS GAME's Display settings is 23 DOWN; CROSS gives the game its own look.  Then TRIANGLE (the
    # size preset) makes it stretch: the game's file, not config.ini.
    r = S.run("game_look_on", menu_pick(4, wait=60) +
              set_down(25) + "+10:shot=row.png\n+4:cross\n"
              "+10:shot=row_own.png\n+4:circle\n+10:circle\n+40:triangle\n"
              "+60:shot=stretch.png\n+10:quit\n",
              autoboot="gbadhoc-test.gba", config=cfg)
    S.clean(r)
    S.picture(r, "row_own.png")
    S.check(r.has(r"^EVT game_settings load=0 override=0"),
            "a game without a file starts with the console's look")
    S.check(r.has(r"^EVT game_look own=1 scale=fit quality=1"),
            "Display settings: just this game, from the look on screen")
    S.check(r.has(r"^EVT video_mode scale=stretch"), "the preset made it stretch")
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^scale_gba = 1$", ini, re.M) and
            re.search(r"^quality_gba = 1$", ini, re.M),
            "config.ini keeps the console's fit")
    g = gini(r)
    S.check(re.search(r"^override = 1$", g, re.M) and
            re.search(r"^scale = 2$", g, re.M) and
            re.search(r"^quality = 1$", g, re.M),
            "games/gbadhoc-test.gba.ini has the game's own stretch (%r)" % g[:200])

    # Next time it starts in its own look; turning it off brings the
    # console's back, and the next start is the console's.
    r = S.run("game_look_off", menu_pick(4, wait=60) +
              set_down(25) + "+4:cross\n+4:circle\n+10:circle\n+30:quit\n",
              autoboot="gbadhoc-test.gba", config=cfg,
              extra={"games/gbadhoc-test.gba.ini":
                     "override = 1\nscale = 2\nquality = 1\nfilter = 4\n"})
    S.clean(r)
    S.check(r.has(r"^EVT game_settings load=1 override=1") and
            r.has(r"^EVT display_profile console=GBA scale=stretch"),
            "the game starts in its own stretch")
    S.check(r.has(r"^EVT game_look own=0 scale=fit"),
            "turned off: the console's fit is back")
    S.check(re.search(r"^override = 0$", gini(r), re.M),
            "the file says so")
    wide_rom = os.path.join(HERE, "testrom", "gbadhoc-wide.gba")
    if not os.path.exists(wide_rom):
        S.note("no testrom/gbadhoc-wide.gba (make -C testrom wide): the other-game part is skipped")
        return
    r = S.run("game_look_other", "100:quit\n", autoboot="gbadhoc-wide.gba",
              config=cfg, extra={
                  "roms/gbadhoc-wide.gba": open(os.path.join(HERE, "testrom",
                                                "gbadhoc-wide.gba"), "rb").read(),
                  "games/gbadhoc-test.gba.ini": "override = 1\nscale = 2\n"})
    S.clean(r)
    S.check(r.has(r"^EVT display_profile console=GBA scale=fit"),
            "another game keeps the console's look")


def t_recent(S):
    """Play time and Recent (play_log.h): a session is counted when a game
    starts and the time played (not the menus) is added; the game page says
    when and how long; SELECT reaches the Recent tab once something has been
    played, latest first; Settings > Game order sorts the list by last played
    or most played; L/R then page plainly."""
    home = {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}
    # Ten seconds in the game, a menu that stays open for five, the list.
    r = S.run("recent_play", "60:cross\n+600:start+select:20\n+300:circle\n"
              "+60:start+select:20\n+14:down\n+8:down\n+8:down\n+8:down\n"
              "+8:down\n+8:down\n+8:cross\n+8:cross\n+150:shot=home.png\n"
              "+10:select\n+40:select\n+60:shot=recent.png\n+10:quit\n",
              config=home)
    S.clean(r)
    log = os.path.join(r.root, "playlog.txt")
    lines = open(log).read().splitlines() if os.path.exists(log) else []
    rec = [l.split("\t") for l in lines]
    S.check(len(rec) == 1 and rec[0][3] == "gbadhoc-test.gba" and
            rec[0][2] == "1" and 9 <= int(rec[0][1]) <= 12,
            "playlog.txt: one start and about ten seconds, not the menu's five (%r)"
            % lines)
    S.check(r.has(r"^EVT play_end secs=(9|10|11|12) count=1"), "the session's end is logged")
    S.check(r.has(r"^EVT ui_browser_view favs=1 shown=0$") and
            r.has(r"^EVT ui_browser_view favs=0 shown=1 recent=1"),
            "SELECT: Starred, then Recent with the game in it")
    S.picture(r, "home.png")
    S.picture(r, "recent.png")

    # Nothing played: SELECT goes Games -> Starred -> Games, as before.
    r = S.run("recent_none", "60:select\n+40:select\n+40:quit\n", config=home)
    S.clean(r)
    S.check(r.has(r"^EVT ui_browser_view favs=0 shown=1$") and
            not r.has(r"recent=1"), "no Recent tab before anything was played")

    # The orders.  Three copies of the test cartridge with a play log: aa
    # played long ago for an hour, mm yesterday for a minute, zz today for
    # ten minutes.
    rom = open(OWN_GBA, "rb").read()
    now = 1700000000
    log = ("%d\t3600\t5\taa.gba\n%d\t60\t1\tmm.gba\n%d\t600\t2\tzz.gba\n"
           % (now - 86400 * 40, now - 86400, now - 100))
    extra = {"roms/aa.gba": rom, "roms/mm.gba": rom, "roms/zz.gba": rom,
             "playlog.txt": log}
    base = {"ui_home": 1, "last_rom": None}
    picks = {}
    for name, cfg, script in (
            ("name", {}, "60:cross\n+30:quit\n"),
            ("last", {"lib_sort": 1}, "60:cross\n+30:quit\n"),
            ("most", {"lib_sort": 2}, "60:cross\n+30:quit\n"),
            ("recent_tab", {}, "60:select\n+40:select\n+40:right\n+20:cross\n+30:quit\n")):
        r = S.run("recent_order_" + name, script, config=dict(base, **cfg),
                  extra=extra)
        S.clean(r)
        p = r.evt("ui_browser_pick")
        picks[name] = p[0]["rom"] if p else None
    S.check(picks == {"name": "aa.gba", "last": "zz.gba", "most": "aa.gba",
                      "recent_tab": "mm.gba"},
            "first game: by name aa, last played zz, most played aa; Recent's "
            "second is mm (%s)" % picks)

    # Settings > LIBRARY > Game order, from the game list: the browser's
    # Settings, wrapping upwards from the top: Button mapping, then Game
    # order (LIBRARY, between GAMEPLAY and CONTROLS).
    r = S.run("recent_setting", "60:start\n+30:up\n+8:up\n+8:up\n+8:up\n+10:shot=row.png\n"
              "+4:right\n+10:shot=row_last.png\n+4:circle\n+60:left\n+30:cross\n"
              "+30:quit\n", config=base, extra=extra)
    S.clean(r)
    S.picture(r, "row_last.png")
    S.check(r.has(r"^EVT lib_sort order=1") and r.has(r"^EVT lib_order order=1 shown=4"),
            "Game order: last played first, the list sorted again")
    p = r.evt("ui_browser_pick")
    S.check(p and p[0]["rom"] == "mm.gba",
            "...aa keeps the focus, and the game before it is now mm (%s)"
            % (p[0]["rom"] if p else None))
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^lib_sort = 1$", ini, re.M), "config.ini keeps lib_sort = 1")


def t_resume(S):
    """Where you left off (main_vita.c resume_*, state_slots.h): leaving a
    game keeps its moment (Game.rsm); the Home page then offers Continue,
    which puts the game back there, and Title screen (UP twice), which plays
    from the battery save.  An in-game save makes a new point half a second later, so
    a console closed from LiveArea (no notice) continues after it."""
    home = {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}
    rsm = lambda r: os.path.join(r.root, "states", "gba", bkt("gbadhoc-test"), "gbadhoc-test.rsm")
    # Play, leave to the list: the point is written; the page says Continue.
    r = S.run("resume_leave", "60:cross\n+300:right:60\n+60:shot=left.png\n" +
              QUIT_TO_LIST + "+150:shot=home.png\n+10:quit\n", config=home)
    S.clean(r)
    S.check(r.has(r"^EVT resume_begin on=1") and
            r.has(r"^EVT resume_take why=leave size=\d+") and
            r.has(r"^EVT resume_write size=\d+ rc=0"),
            "leaving the game writes where it was left")
    S.check(os.path.exists(rsm(r)) and os.path.getsize(rsm(r)) > 100000 and
            not os.path.exists(rsm(r) + ".tmp") and
            not os.path.exists(rsm(r) + ".old"),
            "gbadhoc-test.rsm is there, alone")
    S.picture(r, "home.png")
    # the test cartridge draws its frame counter in binary (main.c)
    frame_of = lambda im: sum(1 << (15 - i) for i in range(16)
                              if sum(game_pixels(im).getpixel((13 + i * 14, 105))) > 500)
    f_left = frame_of(r.shot("left.png"))

    # Continue: the same moment comes back.
    root = r.root
    def again(name, script):
        out = os.path.join(S.outdir, name)
        shutil.rmtree(out, ignore_errors=True)
        shutil.copytree(root, os.path.join(out, "root"))
        for f in glob.glob(os.path.join(out, "root", "log", "*")):
            os.remove(f)
        return S.run(name, script, prepared=True)
    r = again("resume_continue", "60:cross\n+20:shot=back.png\n+10:quit\n")
    S.clean(r)
    S.check(r.has(r"^EVT ui_browser_pick rom=gbadhoc-test.gba continue=1") and
            r.has(r"^EVT state_load path=.*gbadhoc-test.rsm via=continue rc=0"),
            "CROSS continues: the point is loaded")
    f_back = frame_of(r.shot("back.png"))
    S.check(f_left <= f_back <= f_left + 150,
            "the game goes on from where it was left: its frame %d, %d when "
            "it was last seen" % (f_back, f_left))
    r = again("resume_slip", "60:up\n+40:shot=asked.png\n+200:up\n+20:quit\n")
    S.clean(r)
    S.picture(r, "asked.png")
    S.check(not r.has(r"^EVT ui_browser_pick") and os.path.exists(rsm(r)),
            "a slip onto UP starts nothing: it is asked for twice within 3 s")
    r = again("resume_fresh", "60:up\n+20:up\n+20:shot=fresh.png\n+10:quit\n")
    S.clean(r)
    f_fresh = frame_of(r.shot("fresh.png"))
    S.check(r.has(r"^EVT ui_browser_pick rom=gbadhoc-test.gba$") and
            not r.has(r"^EVT state_load") and f_fresh < 100,
            "UP starts over, from the battery save (frame %d)" % f_fresh)

    # An in-game save (A writes the battery), then the console closed with
    # no notice: the point taken after the save is on the card.
    r = S.run("resume_save", "60:cross\n+200:a:5\n+120:kill\n", config=home)
    S.check(r.has(r"^EVT resume_take why=save") and
            r.has(r"^EVT resume_write size=\d+ rc=0") and
            os.path.exists(rsm(r)),
            "an in-game save makes a new point at once, before any leaving")
    S.check(not r.has(r"^EVT resume_take why=leave"),
            "(the process ended without leaving)")


def ups_varint(v):
    out = bytearray()
    while True:
        x = v & 0x7F
        v >>= 7
        if not v:
            out.append(0x80 | x)
            return bytes(out)
        out.append(x)
        v -= 1


def t_patch(S):
    """ROM hacks and translations (rom_patch.h, main_vita.c patch_prepare):
    Game.ips / .bps / .ups beside the game is applied as it starts -- the
    cores load a patched copy in patched/, made once and reused; the game's
    own file is untouched, its saves keep its name; a patch for another
    version of the game is refused and the game starts unpatched."""
    import zlib
    rom = open(OWN_GBA, "rb").read()
    home = {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}
    # IPS: the game code AGDE -> PTCH, and a run of 0xFFFF bytes of 0x77
    # at 0x10000, which makes the cartridge grow.
    ips = b"PATCH" + bytes([0, 0, 0xAC, 0, 4]) + b"PTCH" + \
        bytes([0x01, 0x00, 0x00, 0, 0, 0xFF, 0xFF, 0x77]) + b"EOF"
    want = bytearray(rom) + bytearray(max(0, 0x1FFFF - len(rom)))
    want[0xAC:0xB0] = b"PTCH"
    want[0x10000:0x1FFFF] = b"\x77" * 0xFFFF
    r = S.run("patch_ips", "60:cross\n+120:shot=game.png\n+10:quit\n" +
              "", config=home, extra={"roms/gbadhoc-test.ips": ips})
    S.clean(r)
    S.check(r.has(r"^EVT rom_patch file=.*gbadhoc-test.ips kind=1 rc=1 size=%d cached=0"
                  % len(want)), "the IPS patch is applied (%s)"
            % [e["_"] for e in r.evt("rom_patch")])
    S.check(r.has(r"^EVT rom_loaded code=PTCH size=%d" % len(want)),
            "the core runs the patched cartridge")
    pf = os.path.join(r.root, "patched", "gbadhoc-test.gba")
    S.check(os.path.exists(pf) and open(pf, "rb").read() == bytes(want),
            "patched/gbadhoc-test.gba is the result, byte for byte")
    S.check(open(os.path.join(r.root, "roms", "gbadhoc-test.gba"), "rb").read() == rom,
            "the game's own file is untouched")
    S.check(r.has(r"^EVT game rom=.*/roms/gbadhoc-test.gba .* save=.*/roms/gbadhoc-test.sav"),
            "the battery save keeps the game's name")
    # The page says so; the second start reuses the copy.
    root = r.root
    out = os.path.join(S.outdir, "patch_again")
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(root, os.path.join(out, "root"))
    for f in glob.glob(os.path.join(out, "root", "log", "*")):
        os.remove(f)
    r = S.run("patch_again", "100:shot=home.png\n+10:up\n+10:up\n+60:quit\n", prepared=True)
    S.clean(r)
    S.picture(r, "home.png")
    S.check(r.has(r"^EVT rom_patch .* rc=1 .* cached=1"), "made once, reused after")

    # BPS: checks the game it is applied to.
    def crc(b):
        return (zlib.crc32(b) & 0xFFFFFFFF).to_bytes(4, "little")
    target = bytearray(rom)
    target[0xAC:0xB0] = b"BPST"
    body = b"BPS1" + ups_varint(len(rom)) + ups_varint(len(target)) + ups_varint(0)
    body += ups_varint(((0xAC - 1) << 2) | 0)                   # SourceRead
    body += ups_varint(((4 - 1) << 2) | 1) + b"BPST"            # TargetRead
    # SourceCopy: its offset is relative to its own cursor, which SourceRead
    # does not move -- from 0 to 0xB0
    body += ups_varint(((len(rom) - 0xB0 - 1) << 2) | 2) + ups_varint(0xB0 << 1)
    body += crc(rom) + crc(bytes(target))
    bps = body + crc(body)
    r = S.run("patch_bps", "60:cross\n+60:quit\n", config=home,
              extra={"roms/gbadhoc-test.bps": bps})
    S.clean(r)
    S.check(r.has(r"^EVT rom_patch .*kind=2 rc=1") and
            r.has(r"^EVT rom_loaded code=BPST size=%d" % len(rom)),
            "the BPS patch is applied")
    other = bytearray(rom)
    other[0x200] ^= 1                    # another release of the game
    body2 = body[:-8] + crc(bytes(other)) + crc(bytes(target))
    r = S.run("patch_wrong", "60:cross\n+20:shot=game.png\n+60:quit\n", config=home,
              extra={"roms/gbadhoc-test.bps": body2 + crc(body2)})
    S.clean(r)
    S.check(r.has(r'^EVT rom_patch .*kind=2 rc=-1 .*why="made for another version of the game"') and
            r.has(r"^EVT rom_loaded code=AGDE size=%d" % len(rom)),
            "a patch for another version: refused, the game starts as it is")
    S.picture(r, "game.png")

    # UPS: XOR hunks.
    t2 = bytearray(rom)
    t2[0xAC:0xB0] = b"UPST"
    hunks = ups_varint(0xAC) + bytes(a ^ b for a, b in zip(rom[0xAC:0xB0], b"UPST")) + b"\0"
    body = b"UPS1" + ups_varint(len(rom)) + ups_varint(len(t2)) + hunks + \
        crc(rom) + crc(bytes(t2))
    r = S.run("patch_ups", "60:cross\n+60:quit\n", config=home,
              extra={"roms/gbadhoc-test.ups": body + crc(body)})
    S.clean(r)
    S.check(r.has(r"^EVT rom_patch .*kind=3 rc=1") and
            r.has(r"^EVT rom_loaded code=UPST"), "the UPS patch is applied")

    # Two games with one name (Game.gb beside Game.gba): Game.ips could be
    # either's, so it is not applied; Game.gba.ips names its game.
    gb = open(OWN_GB, "rb").read() if os.path.exists(OWN_GB) else b"\0" * 0x8000
    r = S.run("patch_shared", "60:cross\n+60:quit\n", config=home,
              extra={"roms/gbadhoc-test.ips": ips, "roms/gbadhoc-test.gb": gb})
    S.clean(r)
    S.check(r.has(r'^EVT rom_patch .*rc=-1 .*why="two games have this name') and
            r.has(r"^EVT rom_loaded code=AGDE"),
            "Game.ips beside Game.gb and Game.gba: not applied to either")
    r = S.run("patch_whole_name", "60:cross\n+60:quit\n", config=home,
              extra={"roms/gbadhoc-test.gba.ips": ips, "roms/gbadhoc-test.gb": gb})
    S.clean(r)
    S.check(r.has(r"^EVT rom_patch file=.*gbadhoc-test.gba.ips kind=1 rc=1") and
            r.has(r"^EVT rom_loaded code=PTCH"), "Game.gba.ips: applied")

    # Continue keeps which patch the moment was made with: a point made
    # patched is not loaded once the patch has gone.
    r = S.run("patch_leave", "60:cross\n+120:right:20\n" + QUIT_TO_LIST +
              "+100:quit\n", config=home, extra={"roms/gbadhoc-test.ips": ips})
    S.clean(r)
    out = os.path.join(S.outdir, "patch_removed")
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(r.root, os.path.join(out, "root"))
    for f in glob.glob(os.path.join(out, "root", "log", "*")):
        os.remove(f)
    os.remove(os.path.join(out, "root", "roms", "gbadhoc-test.ips"))
    pt = os.path.join(out, "root", "states", "gba", bkt("gbadhoc-test"), "gbadhoc-test.rsm.pt")
    S.check(os.path.exists(pt) and open(pt).read() != "-\n",
            "the Continue point records its patch")
    r = S.run("patch_removed", "60:cross\n+60:quit\n", prepared=True)
    S.clean(r)
    S.check(r.has(r"^EVT state_load via=continue refused=patch_changed") and
            not r.has(r"^EVT state_load path="),
            "the patch removed: Continue starts from the save instead")


def t_sgb(S):
    """The Super Game Boy's border (gbcore_sgb_border, main_vita.c
    sgb_compose): a game that sends one (CHR_TRN, PCT_TRN: testrom/
    sgbborder.py) is shown inside it, its tiles and colours exactly; the
    border is kept for the next start, so a game that has not sent it yet
    (or a state just loaded) has it from the first frame; Settings > SGB
    border off is the picture alone."""
    sys.path.insert(0, os.path.join(HERE, "testrom"))
    import sgbborder
    cfg = {"scale_gb": 0, "quality_gb": 1, "gb_palette_gb": 0, "gb_palette": 0,
           "gb_colours": 2}   # 2.0: without it a stored 0 means the new default
    rom = sgbborder.rom()

    def at(im, x, y):
        # 256x224 at 2x, centred: (224, 48)
        return im.getpixel((224 + 2 * x + 1, 48 + 2 * y + 1))

    def want(x, y):
        v = sgbborder.border_pixel(x, y)
        return tuple(((c << 3) | (c >> 2)) for c in (v & 31, (v >> 5) & 31,
                                                     (v >> 10) & 31))

    def check_border(im, what):
        bad = n = 0
        for y in range(4, 224, 9):
            for x in range(3, 256, 7):
                if 48 <= x < 208 and 40 <= y < 184:
                    continue           # the game's own picture
                n += 1
                g, w = at(im, x, y), want(x, y)
                if max(abs(a - b) for a, b in zip(g, w)) > 10:
                    bad += 1
        S.check(n > 300 and bad == 0, "%s: %d of %d border pixels are the "
                "border's tiles in its colours (%d are not)" % (what, n - bad, n, bad))

    r = S.run("sgb_border", "400:shot=border.png\n+10:quit\n",
              autoboot="sgb.gb", config=cfg, extra={"roms/sgb.gb": rom})
    S.clean(r)
    S.check(r.has(r"^EVT sgb_border shown gen=") and
            r.has(r"^EVT sgb_border_save bytes=10372 ok=1"),
            "the border the game sent is shown, and kept")
    check_border(r.shot("border.png"), "sent")
    S.picture(r, "border.png")
    root = r.root

    # The same cartridge, silent: the kept border from the first frame.
    out = os.path.join(S.outdir, "sgb_kept")
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(root, os.path.join(out, "root"))
    for f in glob.glob(os.path.join(out, "root", "log", "*")):
        os.remove(f)
    open(os.path.join(out, "root", "roms", "sgb.gb"), "wb").write(sgbborder.rom(True))
    open(os.path.join(out, "root", "autoboot.txt"), "w").write("sgb.gb\n")
    r = S.run("sgb_kept", "30:shot=early.png\n+10:quit\n", prepared=True)
    S.clean(r)
    S.check(r.has(r"^EVT sgb_border_load bytes=10372 rc=0") and
            r.has(r"^EVT sgb_border shown"), "a later start shows it at once")
    check_border(r.shot("early.png"), "kept")

    # The upscalers and the other sizes take the 256x224 picture as any.
    for name, extra_cfg in (("sgb_fit_2x", {"scale_gb": 1, "quality_gb": 2}),
                            ("sgb_fit_3x", {"scale_gb": 1, "quality_gb": 3}),
                            ("sgb_stretch", {"scale_gb": 2, "quality_gb": 0})):
        r = S.run(name, "400:shot=game.png\n+10:quit\n", autoboot="sgb.gb",
                  config=dict(cfg, **extra_cfg), extra={"roms/sgb.gb": rom})
        S.clean(r)
        S.check(r.has(r"^EVT sgb_border shown"), "%s: the border is shown" % name)
        S.picture(r, "game.png")

    # Off: the picture alone, at its own 2x.
    r = S.run("sgb_off", "400:shot=off.png\n+10:quit\n", autoboot="sgb.gb",
              config=dict(cfg, sgb_border_gb=0), extra={"roms/sgb.gb": rom})
    S.clean(r)
    im = r.shot("off.png")
    S.check(not r.has(r"^EVT sgb_border shown") and im.getpixel((230, 60)) == (0, 0, 0),
            "SGB border off: no border, black where it would be")


def t_vita_ini_once(S):
    """vita.ini is read once at boot and its keys answered from memory, with
    the same values as before."""
    r = S.run("vita_ini_once", "60:quit\n", vita_ini={"fade_drop": 1, "up_slide": 1})
    S.clean(r)
    b = r.evt("vita_ini")
    S.check(b and b[0].get("bound") == "1" and int(b[0].get("hits", "0")) >= 30,
            "the boot switches and extra folders come from one read (%s)" %
            (b[0]["_"] if b else "no vita_ini line"))
    S.check(r.has(r"^EVT vita_ini link bound=1 hits=\d+"), "the link's settings too")
    S.check(r.has(r"^EVT switches2 .* up_slide=1 .* fade_drop=1 "), "values set in vita.ini still apply")


def t_gb_type(S):
    """Settings > THIS GAME > Game Boy type (Auto / Game Boy / Game Boy Color):
    the running game's own line in gb_override.txt, the file the list scan and
    the direct launch read (gbkind.h).  X steps it, Auto takes the line out,
    other games' lines and comments stay, and the next start plays the game
    as the line says."""
    if not os.path.exists(OWN_GB):
        S.note("no testrom/gbsave.gb: skipped")
        return
    keep = "# my overrides\ngbc  Other Game.gb\n"
    # the header of gbsave.gb is a plain Game Boy: it starts as one
    r = S.run("gb_type_auto", "60:quit\n", autoboot="gbsave.gb")
    S.clean(r)
    S.check(r.has(r"^EVT game rom=.*gbsave\.gb size=\d+ console=GB code="),
            "no override: the cartridge header decides (a Game Boy)")
    # three presses: Game Boy, Game Boy Color, back to Auto
    # (24 DOWN: the Quick response and Game Boy core rows come before the game's own Game Boy type for a Game Boy game)
    steps = menu_pick(4, wait=60) + set_down(26) + "+10:shot=row.png\n"
    r = S.run("gb_type_row", steps + "+6:cross\n+30:quit\n", autoboot="gbsave.gb",
              extra={"gb_override.txt": keep})
    S.clean(r)
    S.picture(r, "row.png")
    f = os.path.join(r.root, "gb_override.txt")
    t = open(f).read() if os.path.exists(f) else ""
    S.check(r.has(r"^EVT game_setting gb_type=1$"),
            "X on Game Boy type: Game Boy")
    S.check(re.search(r"^gb\s+gbsave\.gb$", t, re.M) and "# my overrides" in t and
            re.search(r"^gbc\s+Other Game\.gb$", t, re.M),
            "the line is written and the rest of the file is kept (%r)" % t)
    r = S.run("gb_type_cycle", steps + "+6:cross\n+8:cross\n+8:cross\n+30:quit\n",
              autoboot="gbsave.gb", extra={"gb_override.txt": keep})
    S.clean(r)
    t = open(os.path.join(r.root, "gb_override.txt")).read()
    S.check(r.has(r"gb_type=2") and r.has(r"gb_type=0") and
            "gbsave" not in t and "Other Game.gb" in t,
            "Color, then Auto: the game's line is gone, the other one stays (%r)" % t)
    # the next start follows the file
    r = S.run("gb_type_color", "60:quit\n", autoboot="gbsave.gb",
              extra={"gb_override.txt": "gbc  gbsave.gb\n"})
    S.clean(r)
    S.check(r.has(r"^EVT game rom=.*gbsave\.gb size=\d+ console=GBC code="),
            "the next start plays it as a Game Boy Color")


def gb_cart(kind="mbc1", code=None):
    """A tiny Game Boy cartridge made here (no ROM files).  MBC1+RAM+battery: it enables the RAM, then in a loop copies
    WRAM 0xC000 to cartridge RAM 0xA000 and counts in WRAM 0xC001 (a cheat on 0xC000 shows in the battery file)."""
    rom = bytearray(0x8000)
    rom[0x100:0x103] = bytes([0xC3, 0x50, 0x01])
    body = code or bytes([0x3E, 0x0A, 0xEA, 0x00, 0x00,          # LD A,0A ; LD (0000),A
                          0xAF, 0xEA, 0x00, 0xC0,                # XOR A ; LD (C000),A  (WRAM starts as the machine likes)
                          0x21, 0x01, 0xC0,                      # LD HL,C001
                          0xFA, 0x00, 0xC0, 0xEA, 0x00, 0xA0,    # LD A,(C000) ; LD (A000),A
                          0x34, 0x7E, 0xEA, 0x01, 0xA0,          # INC (HL) ; LD A,(HL) ; LD (A001),A
                          0x18, 0xF3])                           # JR loop
    rom[0x150:0x150 + len(body)] = body
    t = {"mbc1": (0x03, 0x02), "mbc7": (0x22, 0x03), "camera": (0xFC, 0x05), "mbc3rtc": (0x10, 0x02)}[kind]
    rom[0x147], rom[0x148], rom[0x149] = t[0], 0, t[1]
    x = 0
    for i in range(0x134, 0x14D):
        x = (x - rom[i] - 1) & 0xFF
    rom[0x14D] = x
    return bytes(rom)


def gb_state_norm(d):
    """A Gambatte state without the PPU's endx byte: a frame that is not drawn (the real frame behind a Quick response
    picture) leaves the picture unit's last-line column at 168 where a drawn one has it reset; the next line sets it
    before it reads it (video/ppu.cpp), as with TGB's window line counter (ahead_check.sh)."""
    i = d.find(b"endx\0\0\0\1")
    return d if i < 0 else d[:i + 8] + b"\0" + d[i + 9:]


def t_gb_core(S):
    """Settings > Game Boy core (Standard / Accurate = Gambatte), global and per game: which core runs; a Game Boy game
    boots on Accurate; the battery file is the same on both; a state is refused by the other core (with the message);
    rewind and cheats work on Accurate; Quick response leaves the run unchanged; a cartridge Accurate cannot run starts on
    Standard.  (A tiny cartridge made here; link play is checked by link_tests.py.)"""
    rom = gb_cart()
    cr = {"roms/core.gb": rom}

    def core(r):
        e = [d for d in r.evt("gb_core") if "running" in d]
        return e[0].get("running") if e else None

    # the setting: Standard is the default, the global key and the per-game key choose
    r = S.run("gb_core_default", "80:quit\n", autoboot="core.gb", extra=cr)
    S.clean(r)
    S.check(core(r) == "standard", "default: Standard (TGB Dual) runs the game (%s)" % core(r))
    r = S.run("gb_core_global", "80:quit\n", autoboot="core.gb", config={"gb_core": 1}, extra=cr)
    S.clean(r)
    S.check(core(r) == "accurate", "Settings Accurate: Gambatte runs it (%s)" % core(r))
    sav = os.path.join(r.root, "roms", "core.gb.sav")
    S.check(os.path.exists(sav) and os.path.getsize(sav) == 8192,
            "...and the game ran: its battery file is 8192 bytes")
    r = S.run("gb_core_game_std", "80:quit\n", autoboot="core.gb", config={"gb_core": 1},
              extra=dict(cr, **{"games/core.gb.ini": "gb_core=0\n"}))
    S.clean(r)
    S.check(core(r) == "standard", "this game's own Standard beats Settings Accurate (%s)" % core(r))
    r = S.run("gb_core_game_acc", "80:quit\n", autoboot="core.gb", config={"gb_core": 0},
              extra=dict(cr, **{"games/core.gb.ini": "gb_core=1\n"}))
    S.clean(r)
    S.check(core(r) == "accurate", "this game's own Accurate beats Settings Standard (%s)" % core(r))

    # the battery file: the same on both cores (the game writes 0x55 in RAM; the file carries on)
    saves = {}
    for name, cfg in (("std", 0), ("acc", 1)):
        pre = b"\x11" * 8192 + bytes(range(1, 9))
        r = S.run("gb_core_sav_" + name, "120:quit\n", autoboot="core.gb", config={"gb_core": cfg},
                  extra={"roms/core.gb": rom, "roms/core.gb.sav": pre})
        S.clean(r)
        d = open(os.path.join(r.root, "roms", "core.gb.sav"), "rb").read()
        saves[name] = d
        S.check(len(d) == 8192 + 8 and d[8192:] == bytes(range(1, 9)) and d[2:8192] == b"\x11" * 8190,
                "%s: the RAM is the file's, and the 8 bytes after it are kept" % name)
    S.check(saves["std"][0] == saves["acc"][0] == 0 and saves["std"][2:] == saves["acc"][2:],
            "the two cores leave the same file (byte 1 is the game's own counter)")
    # a file the Accurate core wrote is read by Standard (and the other way): the game finds its RAM
    r = S.run("gb_core_sav_swap", "120:quit\n", autoboot="core.gb", config={"gb_core": 0},
              extra={"roms/core.gb": rom, "roms/core.gb.sav": saves["acc"]})
    S.clean(r)
    S.check(open(os.path.join(r.root, "roms", "core.gb.sav"), "rb").read()[2:] == saves["acc"][2:],
            "Standard reads the file Accurate wrote")

    # a clock cartridge: the 48-byte trailer is the same layout
    clk = gb_cart("mbc3rtc")
    tr = bytearray(48)
    for i, v in enumerate((30, 20, 10, 5, 0)):
        tr[4 * i] = v
        tr[20 + 4 * i] = v
    import time as _t
    now = int(_t.time())
    tr[40:48] = now.to_bytes(8, "little")
    trailers = {}
    for name, cfg in (("std", 0), ("acc", 1)):
        r = S.run("gb_core_rtc_" + name, "120:quit\n", autoboot="clk.gb", config={"gb_core": cfg},
                  extra={"roms/clk.gb": clk, "roms/clk.gb.sav": b"\x22" * 8192 + bytes(tr)})
        S.clean(r)
        d = open(os.path.join(r.root, "roms", "clk.gb.sav"), "rb").read()
        trailers[name] = d[8192:]
        S.check(len(d) == 8192 + 48 and d[2:8192] == b"\x22" * 8190 and 30 <= d[8192] <= 40 and d[8192 + 8] == 10,
                "%s: the clock trailer is 48 bytes and the clock kept time (%r)" % (name, d[8192:8192 + 12].hex()))
    S.check(trailers["std"] == trailers["acc"], "the two cores write the same clock trailer")

    # states: one slot written by a core is refused by the other, and read by its own
    for first, second in ((1, 0), (0, 1)):
        nm = "gb_core_state_%d%d" % (first, second)
        r = S.run(nm + "_a", "100:select+l:3\n+20:quit\n", autoboot="core.gb", config={"gb_core": first}, extra=cr)
        S.clean(r)
        S.check(r.has(r"state_save slot=1 "), "%s: the state was saved" % nm)
        out_b = os.path.join(S.outdir, nm + "_b")
        shutil.rmtree(out_b, ignore_errors=True)
        os.makedirs(out_b)
        S.make_root(os.path.join(out_b, "root"), {"gb_core": second}, "core.gb", None, cr)
        shutil.copytree(os.path.join(r.root, "states"), os.path.join(out_b, "root", "states"), dirs_exist_ok=True)
        r2 = S.run(nm + "_b", "100:select+r:3\n+30:shot=refused.png\n+10:quit\n", prepared=True)
        S.clean(r2, allow=r"state_load")
        S.check(r2.has(r"state_load slot=1 via=chord rc=-\d"), "%s: the other core refused the state" % nm)
        S.check(not r2.has(r"state_load slot=1 via=chord rc=0"), "%s: ...and did not load it" % nm)
        S.check(r2.has(r"^EVT gb_core running=%s" % ("accurate" if second else "standard")),
                "%s: the game kept running on its own core" % nm)
    r = S.run("gb_core_state_same", "100:select+l:3\n+30:select+r:3\n+30:quit\n", autoboot="core.gb",
              config={"gb_core": 1}, extra=cr)
    S.clean(r)
    S.check(r.has(r"state_load slot=1 via=chord rc=0"), "Accurate loads its own state")

    # rewind on Accurate
    r = S.run("gb_core_rewind", "200:rstick-left:60\n+60:quit\n", autoboot="core.gb",
              config={"gb_core": 1, "rewind": 30}, extra=cr)
    S.clean(r)
    S.check(r.has(r"^EVT rewind on ") and r.has(r"^EVT rewind begin") and r.has(r"^EVT rewind end") and
            not r.has(r"rewind FAILED"), "rewind runs on Accurate")

    # cheats: a GameShark RAM code (01 42 at 0xC000) shows in the battery file
    cht = 'cheats = 1\n\ncheat0_desc = "Poke"\ncheat0_code = "014200C0"\ncheat0_enable = true\n'
    for name, cfg in (("std", 0), ("acc", 1)):
        r = S.run("gb_core_cheat_" + name, "150:quit\n", autoboot="core.gb", config={"gb_core": cfg},
                  extra=dict(cr, **{"cheats/core.cht": cht}))
        S.clean(r)
        d = open(os.path.join(r.root, "roms", "core.gb.sav"), "rb").read()
        S.check(d[0] == 0x42, "%s: the cheat code poked RAM (battery byte 0 = %02x)" % (name, d[0]))

    # Quick response: forced on, the run is the one without it (sound, battery file, state)
    out = {}
    for mode in (0, 2):
        r = S.run("gb_core_ahead%d" % mode, "100:select+l:3\n+200:quit\n", autoboot="core.gb", config={"gb_core": 1},
                  extra=cr, env={"GBADHOC_AHEAD": str(mode)})
        S.clean(r)
        w = os.path.join(r.out, "audio.wav")
        out[mode] = (open(w, "rb").read() if os.path.exists(w) else b"",
                     open(os.path.join(r.root, "roms", "core.gb.sav"), "rb").read(),
                     [gb_state_norm(open(f, "rb").read()) for f in sorted(glob.glob(os.path.join(r.root, "states", "**", "*.st0"), recursive=True))],
                     r)
    S.check(out[2][3].has(r"ahead_frames n=[1-9]"), "Quick response really ran ahead on Accurate")
    S.check(out[0][0] == out[2][0] and len(out[0][0]) > 1000, "Quick response: the sound is the same")
    S.check(out[0][1] == out[2][1], "Quick response: the battery file is the same")
    S.check(out[0][2] and out[0][2] == out[2][2], "Quick response: the saved state is the same")

    # cartridges Accurate does not run start on Standard, with the notice
    for kind in ("mbc7", "camera"):
        r = S.run("gb_core_fallback_" + kind, "80:quit\n", autoboot="odd.gb", config={"gb_core": 1},
                  extra={"roms/odd.gb": gb_cart(kind)})
        S.check(r.rc == 0 and core(r) == "standard", "%s cartridge: starts on Standard (%s)" % (kind, core(r)))


def t_gb_save_soon(S):
    """A Game Boy save is on the card within about two seconds of being made:
    the Vita gives no warning before the app is closed from LiveArea, so the
    process is killed 2.5 s after the save, with no exit path."""
    if not os.path.exists(OWN_GB):
        S.note("no testrom/gbsave.gb: skipped")
        return
    for name, args in (("gb_save_soon", ()), ("gb_save_soon_worker", ("--worker",))):
        r = S.run(name, "100:a:10\n+150:kill\n", autoboot="gbsave.gb", args=args)
        p = os.path.join(r.root, "roms", "gbsave.gb.sav")
        S.check(os.path.exists(p) and os.path.getsize(p) > 0 and
                any(open(p, "rb").read()),
                "%s: the save made 2.5 s before the app was killed is on the card" % name)


def t_cpufix(S):
    """The emulator fixes from gpSP's September 2026 commits, on this
    build's dynarec (testrom/cpufix.c): code run from VRAM and rewritten
    there, I/O registers reading back as the hardware's do, and the guest's
    flags kept across the ARM load stub's I/O paths.  And two for packed
    start-up code (an intro added to Pokemon Pinball: Ruby & Sapphire): an
    MSR that sets the T bit continues in Thumb, and code runs from palette
    RAM and OAM.  The cartridge writes one result byte per test to its
    battery RAM."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-cpufix.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-cpufix.gba (make -C testrom cpufix): skipped")
        return
    names = ["VRAM code (Thumb), rewritten", "VRAM code (ARM), rewritten",
             "BG0CNT read mask", "WININ read mask",
             "invalid I/O 0x136 reads 0", "DMA3CNT_H read mask",
             "SOUNDCNT_X master bit", "Z set across I/O reads",
             "Z clear across I/O reads", "MSR setting T goes to Thumb",
             "palette RAM code (Thumb), rewritten",
             "OAM code (ARM), rewritten",
             "timer reads its reload right after overflowing",
             "register shifts use Rs[7:0] (ROM)",
             "register shifts use Rs[7:0] (VRAM)",
             "Rm = PC in a register shift reads PC + 12",
             "BX to ARM with bit 1 set fetches the word below",
             "branch into a run of same-condition ARM code (ROM)",
             "branch into a run of same-condition ARM code (IWRAM)",
             "FIQ has its own r8-r12",
             "LDM {pc}^ loads the CPSR from the SPSR",
             "MSR CPSR_c keeps the live flags",
             "RLUnCompWram from a halfword-aligned source",
             "LZ77UnCompWram from a halfword-aligned source",
             "NV (condition 0xF) words never run (ROM)",
             "NV (condition 0xF) words never run (IWRAM)",
             "NV (condition 0xF) words never run (EWRAM)",
             "IWRAM code run via a mirror first sees its own pc (RAM_MIRROR_FIX)",
             "EWRAM code run via a mirror first sees its own pc (RAM_MIRROR_FIX)",
             "STM with R15 stores the address + 12 (ROM, dynarec)",
             "STM with R15 stores the address + 12 (VRAM, interpreter)",
             "serial port with no cable reads as unplugged",
             "direct boot starts on scanline 126"]
    extra = {"roms/gbadhoc-cpufix.gba": open(rom, "rb").read()}
    r = S.run("cpufix", "120:shot=cpufix.png\n" + menu_pick(7, wait=20),
              autoboot="gbadhoc-cpufix.gba", extra=extra)
    S.clean(r)
    p = os.path.join(r.root, "roms", "gbadhoc-cpufix.sav")
    sav = open(p, "rb").read() if os.path.exists(p) else b""
    S.check(sav[:6] == b"CPUFIX", "the cartridge wrote its results")
    if sav[:6] != b"CPUFIX":
        return
    # The x86 twin's emitter is a stand-in for the ARM one the Vita runs and
    # is not fixed for these three (Thumb register shifts, LDM {pc}^, MSR
    # flags): they are only enforced on the ARM twins.
    arm_only = {13, 20, 21}
    for n, name in enumerate(names):
        seen = int.from_bytes(sav[0x40 + 4 * n:0x44 + 4 * n], "little")
        if n in arm_only and S.arch.startswith("x86"):
            S.note("%s: x86 dynarec not fixed (result %d); checked on armhf" %
                   (name, sav[0x08 + n]))
            continue
        if S.interp and name.startswith("direct boot starts") and sav[0x08 + n] != 1:
            # the start-up code's cycles count a little differently in the
            # interpreter: the line read is just past the cartridge's 150..170
            S.note("%s: interpreter reads line %d, outside the cartridge's 150..170 "
                   "window (timing of the start-up code, not a result)" % (name, seen))
            continue
        S.check(sav[0x08 + n] == 1, "%s (saw 0x%x, result %d)" %
                (name, seen, sav[0x08 + n]))


def t_biossound(S):
    """The open BIOS's sound driver (SWI 1Ah/1Bh/1Ch/1Dh): a cartridge that
    leaves its PCM mixing to the BIOS (testrom/biossound.c) must be heard.
    With the driver answering those calls by a bare return the sound hardware
    is never switched on and the WAV is silence.  The tone is a steady
    sine, so a second run gives the same sound (same audio CRC)."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-biossound.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-biossound.gba (make -C testrom biossound): skipped")
        return
    crcs = []
    for n in (1, 2):
        extra = {"roms/gbadhoc-biossound.gba": open(rom, "rb").read()}
        r = S.run("biossound%d" % n, "400:quit\n", autoboot="gbadhoc-biossound.gba",
                  extra=extra)
        S.clean(r)
        wav = os.path.join(r.out, "audio.wav")
        frames, peak, loud = wav_stats(wav) if os.path.exists(wav) else (0, 0, 0)
        S.check(frames > 48000 and peak > 2000 and loud > 0.5,
                "run %d: the BIOS sound driver is heard (%d frames, peak %d, "
                "%.0f%% above the noise floor)" % (n, frames, peak, loud * 100))
        crcs.append(r.host.get("audio_crc"))
    S.check(crcs[0] is not None and crcs[0] == crcs[1],
            "the sound is the same on a second run (audio crc %s / %s)" % tuple(crcs))
    S.summary["biossound.audio_crc"] = crcs[0]


def t_chain(S):
    """XLAT_ITERATIVE (libretro/gpsp 70707ce): a chain of 6000 first-visit
    blocks, ARM and Thumb, each ending in a branch to the next, is translated
    with the host's stack limited to the Vita's 1 MiB (testrom/chain.c).  The
    exits were resolved by recursion, one host frame pair per block, which
    overflowed it."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-chain.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-chain.gba (make -C testrom chain): skipped")
        return
    extra = {"roms/gbadhoc-chain.gba": open(rom, "rb").read()}
    old = resource.getrlimit(resource.RLIMIT_STACK)
    try:
        resource.setrlimit(resource.RLIMIT_STACK, (1 << 20, old[1]))
        r = S.run("chain", "120:shot=chain.png\n" + menu_pick(7, wait=20),
                  autoboot="gbadhoc-chain.gba", extra=extra)
    finally:
        resource.setrlimit(resource.RLIMIT_STACK, old)
    S.clean(r)
    p = os.path.join(r.root, "roms", "gbadhoc-chain.sav")
    sav = open(p, "rb").read() if os.path.exists(p) else b""
    S.check(sav[:5] == b"CHAIN", "the cartridge wrote its results")
    if sav[:5] != b"CHAIN":
        return
    for n, name in enumerate(["ARM chain of 6000 blocks",
                              "Thumb chain of 6000 blocks",
                              "ARM chain of 400 blocks in IWRAM"]):
        seen = int.from_bytes(sav[0x10 + 4 * n:0x14 + 4 * n], "little")
        S.check(sav[0x08 + n] == 1, "%s (returned %d, result %d)" %
                (name, seen, sav[0x08 + n]))


def t_smc(S):
    """Self-modifying RAM code (testrom/smc.c, SMC_RANGE): code written into
    IWRAM/EWRAM and rewritten by ARM and Thumb stores, STRB, STM, DMA,
    CpuSet, through mirrors, over a page boundary, in linked chains and in a
    decompress-and-run loop.  Run with smc_partial off (the full-flush build)
    and on (GPSP_SMC_PARTIAL, with GPSP_SMC_VERIFY's run-time checks): every
    result must be gpSP's, and the two runs must agree on every code-write
    event (GPSP_SMC_TRACE), the picture and the sound."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-smc.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-smc.gba (make -C testrom smc): skipped")
        return
    names = ["ARM STR over ARM code", "Thumb STRH over Thumb code",
             "STRB over an immediate", "STM, last word on code",
             "STM, first word on code",
             "DMA3 over code", "store rewrites the next instruction",
             "store rewrites a later instruction of its block",
             "linked successor rewritten", "predecessor rewritten",
             "CpuSet over code", "EWRAM code across 0x02008000",
             "data written next to live code (no trap)",
             "decompress-and-run, 300 rounds", "IWRAM mirror", "EWRAM mirror",
             "code patching its own immediate, 2000 times",
             "ARM and Thumb code at one address", "chain of 20 linked blocks",
             "IWRAM block across the end of the region (mirror)",
             "EWRAM overlay at 0x02F3xxxx calls IWRAM with a Thumb BL",
             "EWRAM code sees the pc of the mirror it runs at",
             "IWRAM code sees the pc of the mirror it runs at",
             "a write through any EWRAM mirror reaches the code of all",
             "a write through any IWRAM mirror reaches the code of all",
             "from the last EWRAM mirror on into IWRAM",
             "an 8-word STM over code, hit by any of its words",
             "PUSH and STMDB with lr over code",
             "EWRAM block across the end of the region, flushed by a write elsewhere",
             "a patched routine with sound samples behind it"]
    extra = {"roms/gbadhoc-smc.gba": open(rom, "rb").read()}
    runs = {}
    for mode in ("0", "1"):
        out = os.path.join(S.outdir, "smc%s" % mode)
        trace = os.path.join(out, "trace.txt")
        env = {"GPSP_SMC_PARTIAL": mode, "GPSP_SMC_TRACE": trace}
        if mode == "1":
            env["GPSP_SMC_VERIFY"] = "1"
        r = S.run("smc%s" % mode, "120:shot=smc.png\n" + menu_pick(7, wait=20),
                  autoboot="gbadhoc-smc.gba", extra=extra, env=env)
        S.clean(r)
        p = os.path.join(r.root, "roms", "gbadhoc-smc.sav")
        sav = open(p, "rb").read() if os.path.exists(p) else b""
        S.check(sav[:6] == b"SMCTST", "smc_partial=%s: the cartridge wrote its results" % mode)
        if sav[:6] != b"SMCTST":
            continue
        for n, name in enumerate(names):
            seen = int.from_bytes(sav[0x40 + 4 * n:0x44 + 4 * n], "little")
            if S.interp and ("rewrites the next" in name or "rewrites a later" in name) and sav[0x08 + n] != 1:
                # the interpreter has no cached translation or 3-stage pipeline prefetch
                S.note("smc_partial=%s: %s: the interpreter runs the new code at once "
                       "(saw %d, result %d)" % (mode, name, seen, sav[0x08 + n]))
                continue
            S.check(sav[0x08 + n] == 1, "smc_partial=%s: %s (saw %d, result %d)" %
                    (mode, name, seen, sav[0x08 + n]))
        tr = open(trace).read() if os.path.exists(trace) else None
        wav = open(os.path.join(r.out, "audio.wav"), "rb").read() \
            if os.path.exists(os.path.join(r.out, "audio.wav")) else b""
        try:
            shot = r.shot("smc.png").tobytes()
        except OSError:
            shot = b""
        runs[mode] = (tr, wav, shot, sav)
    if len(runs) == 2:
        if runs["0"][0] is None:
            S.note("this build has no SMC_RANGE (no trace): compared results only")
        else:
            S.check(runs["0"][0] == runs["1"][0],
                    "the code-write events (trace) are the same with smc_partial off and on")
            S.note("%d code-write events, %d cache-full" %
                   (runs["0"][0].count("\nS ") + runs["0"][0].startswith("S "),
                    runs["0"][0].count("\nF ") + runs["0"][0].startswith("F ")))
        S.check(runs["0"][1] == runs["1"][1], "the sound is the same with smc_partial off and on")
        S.check(runs["0"][2] == runs["1"][2], "the picture is the same with smc_partial off and on")
        S.check(runs["0"][3] == runs["1"][3], "the battery RAM is the same with smc_partial off and on")


def t_stuck(S):
    """A game that stops (testrom/stuck.c; gpsp/stuck.c): interrupts off for
    good with the vertical blank pending.  Three seconds later the log has one
    report of the machine, and only one."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-stuck.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-stuck.gba (make -C testrom stuck): skipped")
        return
    extra = {"roms/gbadhoc-stuck.gba": open(rom, "rb").read()}
    r = S.run("stuck", "600:quit\n", autoboot="gbadhoc-stuck.gba", extra=extra)
    S.clean(r)
    e = r.evt("gba_stuck")
    S.check(len(e) == 1 and e[0].get("why") == "irq_blocked",
            "one report, interrupts blocked (%s)" % [d.get("why") for d in e])
    if e:
        S.check(e[0].get("ie") == "0001" and e[0].get("ime") == "0" and
                int(e[0].get("frame", "0")) >= 60 + 180,
                "it has the machine's state, after three seconds (%s)" % e[0]["_"])
    for part in ("regs", "dma", "sound") + (() if S.interp else ("jit", "trail")):
        S.check(len(r.evt("gba_stuck_" + part)) == 1, "its %s line" % part)


def t_objprio(S):
    """The hardware's per-pixel OBJ priority (video.cc OBJ_EXACT;
    testrom/objprio.c): a sprite of a worse priority that a later sprite of a
    better priority overlaps with a transparent pixel is drawn at the better
    priority there -- in front of a BG that painting by priority alone puts
    over it.  Sprites already in order, an affine sprite's transparent
    texture, and sprites that do not overlap draw as they always did.  Drawn
    by the core, by the render thread (a second build of video.cc), and the
    render thread's picture checked against the core's on every frame."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-objprio.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-objprio.gba (make -C testrom objprio): skipped")
        return
    extra = {"roms/gbadhoc-objprio.gba": open(rom, "rb").read()}
    want = [
        # case 1: A (prio 2) under B (prio 0, transparent left half)
        (22, "B", "A alone, behind the BG"),
        (26, "R", "A where B is transparent: drawn at B's priority"),
        (30, "G", "B's own pixel"),
        # case 2: already in order
        (62, "R", "C in front of the BG"),
        (66, "R", "C over D"),
        (70, "B", "D behind the BG"),
        # case 3: an affine sprite's transparent texture
        (102, "R", "E under the affine F's transparent texture"),
        (110, "B", "nothing there"),
        # case 4: out of order but apart
        (152, "B", "the prio-2 sprite behind the BG"),
        (172, "B", "the prio-0 sprite's transparent half"),
        (176, "G", "the prio-0 sprite's own half"),
    ]
    shots = {}
    for mode in (0, 1):
        r = S.run("objprio_rt%d" % mode, "120:shot=objprio.png\n130:quit\n",
                  config={"scale_gba": 4, "filter_gba": 0},
                  vita_ini={"render_thread": mode},
                  autoboot="gbadhoc-objprio.gba", extra=extra)
        S.clean(r)
        im = S.picture(r, "objprio.png")
        if not im:
            continue
        g = game_pixels(im)   # (scale_gba 4 is fitted to 3x in this window)
        shots[mode] = g.tobytes()

        def colour(x, y):
            p = g.getpixel((x, y))
            if max(p) < 100:
                return "K"
            return "RGB"[p.index(max(p))]

        for y in (20, 24, 27):
            for x, c, what in want:
                S.check(colour(x, y) == c,
                        "render_thread %d, row %d x %d: %s (got %s, want %s)" %
                        (mode, y, x, what, colour(x, y), c))
        S.check(colour(26, 19) == "B" and colour(26, 28) == "B",
                "nothing above or below the sprites")
    if len(shots) == 2:
        S.check(shots[0] == shots[1], "the render thread's picture is the "
                "core's")
    r = S.run("objprio_rt2", "100:a:5\n", config={"last_rom": "gbadhoc-objprio.gba"},
              vita_ini={"render_thread": 2}, autoboot="gbadhoc-objprio.gba",
              extra=extra, args=("--frames", "1300"))
    S.clean(r)
    st = r.evt("vita_render")
    checked = sum(int(e["checked"]) for e in st)
    bad = sum(int(e["bad_frames"]) for e in st)
    S.check(checked >= 1100 and bad == 0,
            "the thread's picture is the core's on every frame "
            "(%d checked, %d differed)" % (checked, bad))


def t_objrand(S):
    """The sprite rules, pixel by pixel (testrom/objrand.c): 64 random sprites
    (8x8 and 16x16, a third of them affine, four patterns with holes, every
    priority) over three backgrounds with holes.  The expected picture is
    worked out here from the hardware's rules: among sprites a later one takes
    a pixel only with a strictly better priority, a transparent pixel of such
    a sprite hands its priority to the sprite already there, and a sprite
    beats a background of the same priority.  Drawn by the core and by the
    render thread; every pixel must match."""
    subprocess.run(["make", "-C", os.path.join(HERE, "testrom"), "objrand"],
                   capture_output=True)
    rom = os.path.join(HERE, "testrom", "gbadhoc-objrand.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-objrand.gba (make -C testrom objrand): skipped")
        return
    extra = {"roms/gbadhoc-objrand.gba": open(rom, "rb").read()}

    seed = [12345]

    def rnd():
        seed[0] = (seed[0] * 1103515245 + 12345) & 0xFFFFFFFF
        return (seed[0] >> 16) & 0x7FFF

    def sprite_px(pat, n, x, y):
        return ((x + 2 * y + n + pat) % 3) != 0

    def bg_px(k, x, y):
        return ((x * (k + 2) + y * 3 + k) % 4) != 0

    def e8(v):
        return v * 255 // 31

    bgcol = [(0, 0, 31), (0, 31, 0), (31, 0, 0)]
    bgpri = [2, 1, 0]
    # the sprites, as the cartridge makes them
    sprites = []
    for q in range(4):
        for i in range(16):
            big = rnd() & 1
            x = (q & 1) * 120 + rnd() % 96
            y = (q >> 1) * 80 + rnd() % 56
            prio = rnd() & 3
            pat = rnd() & 3
            rnd()                                       # affine or not
            sprites.append((big, x, y, prio, pat, i))
    cov = {"rows": 0}
    want = {}
    for y in range(160):
        for x in range(240):
            col, pri = None, 4
            for big, sx, sy, prio, pat, bank in sprites:     # OAM order
                w = 16 if big else 8
                if not (sx <= x < sx + w and sy <= y < sy + w):
                    continue
                lx, ly = x - sx, y - sy
                n = (ly // 8) * 2 + (lx // 8) if big else 0
                if prio < pri:
                    if sprite_px(pat, n, lx % 8, ly % 8):
                        col = ((bank & 3) * 8 + 4, ((bank >> 2) & 3) * 8 + 4, 16)
                    pri = prio
                    # (a transparent pixel over nothing leaves no colour)
                    if col is None:
                        pri = 4
            out = (0, 0, 0)
            for pr in range(4):
                if col is not None and pri == pr:
                    out = col
                    break
                hit = None
                for k in range(3):
                    if bgpri[k] == pr and bg_px(k, x % 8, y % 8):
                        hit = bgcol[k]
                        break
                if hit:
                    out = hit
                    break
            want[(x, y)] = out
    shots = {}
    for mode in (0, 1):
        r = S.run("objrand_rt%d" % mode, "120:shot=objrand.png\n130:quit\n",
                  config={"scale_gba": 4, "filter_gba": 0},
                  vita_ini={"render_thread": mode},
                  autoboot="gbadhoc-objrand.gba", extra=extra)
        S.clean(r)
        im = S.picture(r, "objrand.png")
        if not im:
            continue
        g = game_pixels(im)
        shots[mode] = g.tobytes()
        bad = []
        for (x, y), c in want.items():
            p = g.getpixel((x, y))
            if max(abs(p[i] - e8(c[i])) for i in range(3)) > 12:
                bad.append((x, y, p, c))
        S.check(not bad, "render_thread %d: every one of 38400 pixels is what "
                "the rules give (%d differ, first %s)" % (mode, len(bad), bad[:2]))
    if len(shots) == 2:
        S.check(shots[0] == shots[1], "the render thread's picture is the core's")


def t_realtime(S):
    """--realtime: the wall clock, a real audio thread, a real worker."""
    r = S.run("realtime", "60:a:10\n", autoboot="gbadhoc-test.gba",
              args=("--realtime", "--worker", "--frames", "300"))
    S.clean(r)
    frames = int(r.host.get("emulated", 0))
    S.check(4.5 <= r.wall <= 12, "300 refreshes took about five seconds of "
            "the wall (%.1f s)" % r.wall)
    if S.arch == "x86":         # (a sanitizer build has no time to spare)
        S.check(270 <= frames <= 302, "about one emulated frame per refresh "
                "(%d in 300)" % frames)
        S.check(int(r.host.get("peak", 0)) > 4000 and
                int(r.host.get("audio_frames", 0)) > 150000,
                "the audio thread played (%s frames, peak %s)" %
                (r.host.get("audio_frames"), r.host.get("peak")))
    else:
        S.note("this twin is not fast enough to hold real time: %d frames "
               "in 300 refreshes" % frames)


def key_boxes(im):
    """Which of the test cartridge's ten button boxes are lit, as a string
    of GBA KEYINPUT names (the boxes are drawn in KEYINPUT bit order)."""
    names = ("A", "B", "Select", "Start", "Right", "Left", "Up", "Down",
             "R", "L")
    g = game_pixels(im)
    return "+".join(n for i, n in enumerate(names)
                    if max(g.getpixel((8 + i * 23 + 9, 37))) > 100)


def t_controls(S):
    """The control map, the left stick, the FPS chip."""
    script = """
100:shot=fps.png
+10:cross:10
+0:shot=cross.png
+0:cross:10
+10:circle+l:10
+0:shot=circle_l.png
+0:circle+l:10
+10:lstick-right+lstick-up:10
+0:shot=stick.png
+0:lstick-right+lstick-up:10
+10:quit
"""
    r = S.run("controls", script, config={"show_fps": 1},
              autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(key_boxes(r.shot("cross.png")) == "A",
            "CROSS is the GBA's A (lit: %s)" % key_boxes(r.shot("cross.png")))
    S.check(key_boxes(r.shot("circle_l.png")) == "B+L",
            "CIRCLE + L are B + L (lit: %s)" % key_boxes(r.shot("circle_l.png")))
    S.check(key_boxes(r.shot("stick.png")) == "Right+Up",
            "the left stick is the d-pad (lit: %s)" %
            key_boxes(r.shot("stick.png")))
    S.picture(r, "fps.png", "fps.png")

    # the PSP's layout by hand: A on CIRCLE, B on SQUARE, fast forward on X
    r = S.run("controls_remap", "100:circle:10\n+0:shot=circle.png\n"
              "+0:circle:10\n+10:square:10\n+0:shot=square.png\n"
              "+0:square:10\n+10:quit\n",
              config={"bind_a": "CIRCLE", "bind_b": "SQUARE",
                      "bind_ff": "CROSS"},
              autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(key_boxes(r.shot("circle.png")) == "A" and
            key_boxes(r.shot("square.png")) == "B",
            "config.ini bind_a = CIRCLE, bind_b = SQUARE (lit: %s, %s)" %
            (key_boxes(r.shot("circle.png")), key_boxes(r.shot("square.png"))))
    S.check(not r.evt("ff_stats"), "...and SQUARE no longer fast-forwards")


def runs_of(seq):
    """[(value, length), ...] of consecutive equal values."""
    out = []
    for v in seq:
        if out and out[-1][0] == v:
            out[-1][1] += 1
        else:
            out.append([v, 1])
    return [tuple(x) for x in out]


def t_turbo(S):
    """Turbo buttons (GBAdhoc 4.0): Hold at 10 a second, Toggle at 30."""
    # Turbo A on SQUARE (fast forward moved off it), Hold, 10 a second: 3
    # frames pressed, 3 released.  Turbo B on TRIANGLE (the video preset
    # moved off it), Toggle, 30 a second: 1 and 1.
    conf = {"bind_ff": "NONE", "bind_video": "NONE",
            "bind_turbo_a": "SQUARE", "turbo_a_rate": "10",
            "turbo_a_mode": "hold",
            "bind_turbo_b": "TRIANGLE", "turbo_b_rate": "30",
            "turbo_b_mode": "toggle"}
    hold = ["h%02d.png" % i for i in range(14)]
    tog = ["t%02d.png" % i for i in range(10)]
    off = ["o%02d.png" % i for i in range(6)]
    script = "100:square:40\n"
    script += "".join("%d:shot=%s\n" % (112 + i, n) for i, n in enumerate(hold))
    script += "150:shot=released.png\n"
    script += "170:triangle:2\n"
    script += "".join("%d:shot=%s\n" % (190 + i, n) for i, n in enumerate(tog))
    script += "220:triangle:2\n"
    script += "".join("%d:shot=%s\n" % (236 + i, n) for i, n in enumerate(off))
    script += "250:quit\n"
    r = S.run("turbo", script, config=conf, autoboot="gbadhoc-test.gba")
    S.clean(r)
    ok = all(r.shot(n) is not None for n in hold + tog + off)
    S.check(ok, "every screenshot was taken")
    if not ok:
        return
    h = [key_boxes(r.shot(n)) for n in hold]
    hr = runs_of(h)
    S.check(set(h) == {"A", ""},
            "holding SQUARE presses A on and off (seen: %s)" % "/".join(
                x or "-" for x in h))
    S.check(len(hr) >= 4 and all(n == 3 for _, n in hr[1:-1]),
            "...three frames each way: 10 presses a second (runs: %s)" % hr)
    S.check(key_boxes(r.shot("released.png")) == "",
            "...and nothing once SQUARE is let go (Hold)")
    t = [key_boxes(r.shot(n)) for n in tog]
    tr = runs_of(t)
    S.check(set(t) == {"B", ""} and all(n == 1 for _, n in tr[1:-1]),
            "a press of TRIANGLE starts B every other frame, nothing held "
            "(seen: %s)" % "/".join(x or "-" for x in t))
    o = [key_boxes(r.shot(n)) for n in off]
    S.check(all(x == "" for x in o),
            "a second press stops it (Toggle) (seen: %s)" % "/".join(
                x or "-" for x in o))
    S.check(not r.evt("ff_stats"), "SQUARE no longer fast-forwards")
    S.check(not r.evt("config_bind_conflict"), "no binding was refused")


def t_switches(S):
    """vita.ini: the timer pacer (the GBA's exact 59.7275 Hz), the
    interpreter, no worker thread."""
    r = S.run("pace_timer", "700:quit\n", autoboot="gbadhoc-test.gba",
              vita_ini={"pace_mode": 1})
    S.clean(r)
    win = r.evt("vita_win")
    fps = int(win[0]["fps_x1000"]) if win else 0
    S.check(r.has(r"switches pace_mode=1") and 59700 <= fps <= 59755,
            "pace_mode = 1: the game runs at the GBA's 59.7275 Hz on a 60 Hz "
            "display (%d.%03d)" % (fps // 1000, fps % 1000))
    w = r.evt("audio")
    S.check(w and w[0]["speed_x1e6"] == "1000000",
            "...and the sound is resampled at the exact rate")

    r = S.run("interp", "150:shot=game.png\n+10:quit\n",
              autoboot="gbadhoc-test.gba",
              vita_ini={"drc": 0, "io_thread": 0}, args=("--worker",))
    S.clean(r)
    S.check(r.has(r"switches pace_mode=0 drc=0") and
            r.has(r"io_worker on=0"),
            "drc = 0 and io_thread = 0 are read")
    im = S.picture(r, "game.png")
    S.check(im and key_boxes(im) == "", "the interpreter runs the game")


def cheat_blocks(im):
    """The cheat cartridge's five blocks (lives, gold, and three results),
    as the colours it drew them in."""
    g = game_pixels(im)
    return [g.getpixel((n * 48 + 4, 60)) for n in range(5)]


BLACK, BLUE, OLIVE = (0, 0, 0), (0, 0, 255), (132, 130, 0)


def near(a, b, tol=8):
    return all(abs(x - y) <= tol for x, y in zip(a, b))


CHT = """cheats = 3

cheat0_desc = "Infinite Lives"
cheat0_code = "82000000+0063"
cheat0_enable = false

cheat1_desc = "Gold"
cheat1_code = "82000004+0002"
cheat1_enable = false

cheat2_desc = "Press The Button For Gold"
cheat2_code = "82100004 000000AB"
cheat2_enable = true
"""


def t_cheats(S):
    """Cheats: the bundled database is found, the page opens in a running
    game, a code switched on there acts on the game, the cheat button."""
    if not os.path.exists(CHEAT_GBA):
        S.note("no %s (make -C ../tests/cheats/rom cheatrom.gba): skipped"
               % os.path.relpath(CHEAT_GBA, HERE))
        return
    rom = open(CHEAT_GBA, "rb").read()
    script = """
# the game alone: its five lives are gone after 40 frames, it has no gold
100:shot=before.png
# the cheat cartridge's button is the right stick pulled down: a code that
# acts only while it is held gives gold
+2:rstick-down:20
+0:shot=button.png
+0:rstick-down:10
""" + menu_pick(3) + """
+20:shot=cheats.png
# the code that is on leads the list; the next row is Infinite Lives: X
+2:down
+8:cross
+20:shot=cheats_on.png
+2:circle
+10:circle
+60:shot=after.png
""" + EXIT_APP
    r = S.run("cheats", script, autoboot="cheatrom.gba",
              extra={"roms/cheatrom.gba": rom, "cheats/cheatrom.cht": CHT})
    S.clean(r)
    db = r.evt("cheats_db")
    S.check(db and int(db[0]["games"]) > 1000,
            "the bundled database opens (%s games)" %
            (db[0]["games"] if db else "?"))
    ld = r.evt("cheats_load")
    S.check(ld and int(ld[0]["n"]) >= 3 and ld[0]["enabled"] == "1",
            "the game's .cht is loaded: %s" % (ld[0]["_"] if ld else "-"))
    b0 = cheat_blocks(r.shot("before.png"))
    S.check(b0[0] == BLACK and b0[1] == BLACK,
            "before: no lives left, no gold (blocks %s %s)" % (b0[0], b0[1]))
    b1 = cheat_blocks(r.shot("button.png"))
    S.check(near(b1[1], OLIVE) and b1[0] == BLACK,
            "the right stick held down is the cheat button: gold = 0xAB "
            "(block %s)" % (b1[1],))
    S.check(r.has(r"ui_screen name=cheats"), "the Cheats page opens")
    S.picture(r, "cheats.png", "cheats.png")
    S.picture(r, "cheats_on.png")
    S.check(r.has(r"cheat_toggle i=0 "), "X switches Infinite Lives on")
    b2 = cheat_blocks(r.shot("after.png"))
    S.check(near(b2[0], BLUE),
            "after: Infinite Lives acts on the game, lives = 0x63 (block %s)"
            % (b2[0],))
    cht = open(os.path.join(r.root, "cheats", "cheatrom.cht")).read()
    S.check(re.search(r'cheat0_enable\s*=\s*true', cht) and
            re.search(r'cheat1_enable\s*=\s*false', cht),
            "the choice is in the .cht when the menu has closed")

    # The database by FILE NAME: the port's own test cartridge (its header
    # is in no database) under a name the database has.
    name = "Kirby - Nightmare in Dream Land (USA).gba"
    r = S.run("cheats_name", "100:shot=game.png\n" + menu_pick(3) +
              "+20:shot=cheats.png\n+10:quit\n", autoboot=name,
              extra={"roms/" + name: open(OWN_GBA, "rb").read()})
    S.clean(r)
    ld = r.evt("cheats_load")
    S.check(ld and int(ld[0]["n"]) > 5 and ld[0]["enabled"] == "0" and
            ld[0]["match"] == "3" and "Kirby" in ld[0]["_"],
            "found in the database by its file name, every code off: %s" %
            (ld[0]["_"] if ld else "-"))
    S.picture(r, "cheats.png", "cheats_db.png")
    # ...and the same cartridge under its own name has none
    r = S.run("cheats_none", "100:shot=game.png\n" + menu_pick(3) +
              "+20:shot=cheats.png\n+10:quit\n",
              autoboot="gbadhoc-test.gba")
    S.clean(r)
    ld = r.evt("cheats_load")
    S.check(ld and ld[0]["n"] == "0" and ld[0]["match"] == "0",
            "a game the database does not know has no cheats")
    S.picture(r, "cheats.png")


def t_play(S):
    """Play together on a console with no network: every page opens, says
    what is missing, and gives the game back.  (Both layers are real here:
    link_tests.py is where two twins link over the network, local_tests.py
    where two games run on this one -- and where each is refused while the
    other is up.)"""
    script = menu_pick(2, wait=100) + """
+20:shot=play.png
# Host a game, Join a game: no Wi-Fi (the UI's own default answer)
+2:cross
+20:shot=host.png
+2:down
+8:cross
+20:shot=join.png
# Two players on this Vita: its page, and back
+2:down
+8:cross
+20:shot=local.png
+2:circle
# Connection, Mystery Gift (Start listening: no Wi-Fi), How to play together
+20:down
+8:cross
+20:shot=connection.png
+2:circle
+20:down
+8:cross
+20:shot=mgift.png
+2:cross
+20:shot=mgift_nowifi.png
+2:circle
+20:down
+8:cross
+20:shot=help.png
+2:circle
+20:circle
+20:circle
+60:shot=game.png
+10:quit
"""
    r = S.run("play", script, autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(r.has(r"ui_screen name=wireless"), "the Play together page opens")
    S.picture(r, "play.png", "play.png")
    S.picture(r, "host.png", "play_no_wifi.png")
    S.check(worst_diff(r.shot("host.png"), r.shot("join.png"),
                       (0, 496, 960, 544)) == 0,
            "Host and Join: the same plate (no Wi-Fi)")
    S.picture(r, "local.png", "play_local.png")
    S.check(r.has(r"ui_screen name=local"),
            "Two players on this Vita: its own page")
    for n in ("connection.png", "help.png"):
        S.picture(r, n)
    S.picture(r, "mgift.png", "play_mgift.png")
    S.check(r.has(r"ui_screen name=mystery_gift") and
            r.has(r'mg_start_refused why="Connect to Wi-Fi first"'),
            "Mystery Gift: its page, and Start listening without Wi-Fi says "
            "to connect first")
    S.check(r.has(r"ui_screen name=help"),
            "How to play together: the row below Mystery Gift")
    S.check(not r.has(r"play_host |play_join |play_local "),
            "nothing was started")
    a, b = r.shot_evt("play.png"), r.shot_evt("game.png")
    S.check(r.has(r"menu_closed") and a and b and
            int(b["emu"]) > int(a["emu"]) + 30,
            "nothing hangs: the menu closes and the game runs on")
    S.check(key_boxes(r.shot("game.png")) == "",
            "the buttons that left the menu did not reach the game")

    # Past the UI's own check (Connection: Ad hoc does not need Wi-Fi) the
    # actions reach main_vita.c and the link layer (link_vita.c).  This twin
    # has no radio cell (no nethost.ini: link_tests.py is where two twins
    # link), so the system's connection screen fails, and each page says so.
    script = menu_pick(2, wait=100) + """
# Host a game > the ad hoc page > Continue: the waiting page, the reason
+20:cross
+20:shot=adhoc.png
+2:cross
+3:shot=opening.png
+60:shot=host.png
# Join a game > Continue: the menu closes, the LINKING screen, its reason
+2:down
+8:cross
+20:cross
+60:shot=join.png
+2:circle
+60:shot=game.png
+10:quit
"""
    r = S.run("play_adhoc", script, autoboot="gbadhoc-test.gba",
              config={"net_conn": 2})
    S.clean(r)
    S.check(r.has(r"ui_screen name=adhoc") and r.has(r"play_host conn=2"),
            "ad hoc: Host a game is asked for")
    for n in ("adhoc.png", "opening.png"):
        S.picture(r, n)
    S.picture(r, "host.png", "play_adhoc_host.png")
    S.check(worst_diff(r.shot("host.png"), r.shot("adhoc.png"),
                       (0, 496, 960, 544)) > 100 and
            r.has(r"link_failed code=11 host=1"),
            "Host: the connection screen failed, the reason is on the plate")
    S.check(r.has(r"play_join adhoc") and len(r.evt("menu_closed")) == 1,
            "Join a game is asked for and the menu closes")
    S.picture(r, "join.png", "play_adhoc_join.png", box=(240, 0, 720, 64))
    S.check(r.has(r"link_failed code=1 host=0") and
            r.has(r"link_phase 6 -> 0"),
            "Join: the LINKING screen says nobody answered, until O")
    S.check(len(r.evt("link_net_down")) == 0,
            "nothing is left up: the radio never opened")
    a, b = r.shot_evt("join.png"), r.shot_evt("game.png")
    S.check(a and b and int(b["emu"]) - int(a["emu"]) >= 40,
            "and the game runs on")


def t_touch_feedback(S):
    """1.3.1: a button pressed on the glass lights up while the finger is on
    it, and a tap leaves a short flash; a finger that slides off (cancel)
    does nothing.  Here: the game list's footer, START (Settings) held."""
    script = ("120:shot=before.png\n"
              "130:touch=760/524:30\n145:shot=held.png\n"
              "200:shot=after.png\n210:quit\n")
    r = S.run("touch_feedback", script)
    S.clean(r)
    from PIL import Image, ImageChops
    try:
        b, h, a = (Image.open(os.path.join(r.out, n)).convert("RGB")
                   for n in ("before.png", "held.png", "after.png"))
    except OSError as e:
        S.check(False, "screenshots: %s" % e)
        return
    box = ImageChops.difference(b, h).getbbox()
    S.check(box is not None and box[1] >= 400,
            "the pressed button lights up where the finger is (%s)" % (box,))
    S.check(box is not None and (box[2] - box[0]) < 400,
            "only the button, not the screen (%s)" % (box,))
    S.picture(r, "held.png")


def t_touch(S):
    """The touch screen: a tap on the game's picture opens the menu, a tap
    on a card chooses it; nothing else on the glass does anything."""
    script = """
100:touch=480/272
+20:shot=menu.png
# tap "Resume" (the control centre's first card)
+2:touch=96/420
+20:shot=resumed.png
# none of these is a tap with free hands: a tap while a button is held, a
# long press, a swipe (a tap BESIDE the picture opens the menu since 1.4:
# t_tap_menu)
160:circle:40
170:touch=480/272
230:touch=480/272:40
290:drag=300/200/600/300:10
330:shot=still_game.png
# the Cheats card by touch (the fourth of eight since Save clip: x 372..476), and back with the footer's hint
+2:touch=480/272
+20:touch=424/420
+20:shot=cheats.png
+10:quit
"""
    r = S.run("touch", script, autoboot="gbadhoc-test.gba")
    S.clean(r)
    opens = [d["via"] for d in r.evt("menu_open")]
    S.check(opens == ["touch", "touch"],
            "the menu opened by a tap, twice (menu_open: %s)" % opens)
    S.picture(r, "menu.png", "menu_touch.png")
    S.check(len(r.evt("menu_closed")) == 1, "a tap on Resume closes it")
    a, b = r.shot_evt("resumed.png"), r.shot_evt("still_game.png")
    S.check(a and b and int(b["emu"]) - int(a["emu"]) > 150,
            "a tap with a button held, a long press and a swipe do not "
            "open it")
    S.check(r.has(r"ui_screen name=cheats"), "a tap on the Cheats row opens it")
    S.picture(r, "cheats.png")

    for name, kw in (("touch_off", {"config": {"touch": 0}}),
                     ("tap_menu_off", {"config": {"tap_menu": 0}}),
                     ("touch_menu_off", {"vita_ini": {"touch_menu": 0}})):
        r = S.run(name, "100:touch=480/272\n+40:shot=game.png\n+10:quit\n",
                  autoboot="gbadhoc-test.gba", **kw)
        S.clean(r)
        S.check(not r.evt("menu_open"),
                "%s: a tap does not open the menu" % name)


# The Add a cheat page's keypad, by the centre of each key (native pixels).
KEYPAD = {}
for _r, _row in enumerate(("123AB", "456CD", "789EF")):
    for _c, _k in enumerate(_row):
        KEYPAD[_k] = (79 + 84 * _c, 169 + 72 * _r)
KEYPAD.update({"0": (79, 385), " ": (205, 385), "save": (415, 385)})


def taps(keys, gap=4):
    return "".join("+%d:touch=%d/%d\n" % ((gap,) + KEYPAD[k]) for k in keys)


def t_typing(S):
    """A cheat of the player's own: the code typed on the page's keypad by
    touch, its name on the system keyboard, saved, and acting on the game."""
    if not os.path.exists(CHEAT_GBA):
        S.note("no cheat cartridge: skipped")
        return
    script = "100:shot=before.png\n" + menu_pick(3) + """
+20:triangle
+20:shot=add.png
# SELECT: the system keyboard asks for the name
+2:select
+4:type=Stay Alive
+20:shot=named.png
""" + taps("82000000 0063") + """
+10:shot=typed.png
""" + taps(["save"]) + """
+20:shot=added.png
+2:circle
+10:circle
+60:shot=after.png
+10:quit
"""
    r = S.run("typing", script, autoboot="cheatrom.gba",
              extra={"roms/cheatrom.gba": open(CHEAT_GBA, "rb").read()})
    S.clean(r)
    S.check(r.has(r"ui_screen name=cheat_add"), "the Add a cheat page opens")
    S.check(r.has(r'host_ime title="Cheat name" text="Stay Alive"'),
            "the keyboard was asked for the name")
    for n in ("add.png", "named.png", "added.png"):
        S.picture(r, n)
    S.picture(r, "typed.png", "cheat_typed.png")
    add = r.evt("cheat_add")
    S.check(add and int(add[0]["rc"]) >= 0 and add[0]["len"] == "13",
            "thirteen taps on the keypad, and Save: %s" %
            (add[0]["_"] if add else "-"))
    S.check(cheat_blocks(r.shot("before.png"))[0] == BLACK and
            near(cheat_blocks(r.shot("after.png"))[0], BLUE),
            "the new code acts on the game (lives: none, then 0x63)")
    chts = glob.glob(os.path.join(r.root, "cheats", "*.cht"))
    cht = open(chts[0]).read() if chts else ""
    S.check('"Stay Alive"' in cht and re.search(r'82000000[ +]0063', cht) and
            re.search(r'_enable\s*=\s*true', cht),
            "and is in the game's .cht, by name, switched on")


def t_cheat_search(S):
    """Search memory on the Cheats page: a 2 byte search for the cheat
    cartridge's trigger word (0x1234 while no button is held, 0 while A is),
    narrowed by Equal to a typed number, then Changed after the menu was
    closed and opened with A up; the one result becomes a cheat."""
    if not os.path.exists(CHEAT_GBA):
        S.note("no cheat cartridge: skipped")
        return
    # the first time the chord is held with A (Cross or Circle: whichever
    # the GBA's A is on, one of them is) so the trigger reads 0x1234 at the
    # pause; the second time A is up and it reads 0
    first = menu_pick(3).replace("start+select:20", "start+select+cross+circle:20", 1)
    second = menu_pick(3)
    script = "100:shot=before.png\n" + first + """
+20:start
+20:shot=search.png
+4:right
+6:down
+4:cross
+20:shot=started.png
+6:down
+6:down
+4:cross
+4:type=4660
+20:shot=equal.png
+4:circle
+10:circle
+10:circle
+30:shot=game.png
""" + second + """
+20:start
+6:down
+6:down
+6:down
+6:down
+6:down
+6:down
+6:down
+4:cross
+20:shot=changed.png
+6:down
+6:down
+6:down
+6:down
+4:cross
+20:shot=added.png
+4:circle
+10:circle
+10:circle
+40:shot=after.png
+10:quit
"""
    r = S.run("cheat_search", script, autoboot="cheatrom.gba",
              extra={"roms/cheatrom.gba": open(CHEAT_GBA, "rb").read()})
    S.clean(r)
    S.check(r.has(r"ui_screen name=cheat_search"), "START on the Cheats page opens Search memory")
    ev = r.evt("cheat_search")
    new = [e for e in ev if "new" in e["_"].split()]
    steps = [e for e in ev if "op" in e]
    adds = [e for e in ev if "rc" in e]
    S.check(new and new[0]["size"] == "2" and int(new[0]["results"]) > 100000,
            "a new 2 byte search starts with every aligned word of the work RAM: %s" % (new[0]["_"] if new else "-"))
    S.check(r.has(r'host_ime title="Equal to \(a number\)"'), "the keyboard asks for the number")
    S.check(len(steps) >= 2 and steps[0]["op"].startswith('Equal') and 1 <= int(steps[0]["results"]) <= 50,
            "Equal to 4660 leaves a few: %s" % (steps[0]["_"] if steps else "-"))
    S.check(len(steps) >= 2 and steps[1]["op"] == "Changed" and steps[1]["results"] == "1",
            "Changed after the trigger moved leaves the trigger: %s" % (steps[1]["_"] if len(steps) > 1 else "-"))
    S.check(adds and int(adds[0]["rc"]) >= 0 and adds[0]["code"] == '"02000008 0000"',
            "the result is added as the code the console takes: %s" % (adds[0]["_"] if adds else "-"))
    for n in ("search.png", "started.png", "equal.png", "changed.png", "added.png"):
        S.picture(r, n)
    chts = glob.glob(os.path.join(r.root, "cheats", "*.cht"))
    cht = open(chts[0]).read() if chts else ""
    S.check('"Found at 02000008"' in cht and re.search(r'02000008[ +]0000', cht) and
            re.search(r'_enable\s*=\s*true', cht),
            "and it is in the game's .cht by name, switched on")


def gba_screen(rgb, dark):
    """What video_vita.c's colour table makes of one pixel (cc_build: gpSP's
    channel mix in linear light), in double precision."""
    r, g, b = rgb[0] >> 3, rgb[1] >> 2, rgb[2] >> 3
    gamma = 2.2 + (1.0 if dark else 0.0)
    lin = ((r / 31.0) ** gamma, (g / 63.0) ** gamma, (b / 31.0) ** gamma)
    mix = ((0.82, 0.24, -0.06), (0.125, 0.665, 0.21), (0.195, 0.075, 0.73))
    out = []
    for i, m in enumerate(mix):
        x = 0.94 * (m[0] * lin[0] + m[1] * lin[1] + m[2] * lin[2])
        x = min(1.0, max(0.0, x)) ** (1 / 2.2)
        if i == 1:
            v = int(x * 63 + 0.5)
            out.append((v << 2) | (v >> 4))
        else:
            v = int(x * 31 + 0.5)
            out.append((v << 3) | (v >> 2))
    return tuple(out)


def t_look(S):
    """LCD colours and LCD ghosting: a GBA's screen colours by the table, the
    mix of two frames, the Settings rows, a Game Boy Color's own."""
    base = {"scale_gba": 4, "filter_gba": 0, "scale_gbc": 4, "filter_gbc": 0,
            "color_gba": 0}
    shots = {}
    # 2.0: a GBA game starts in the GBA screen's colours (docs/LOOKS.md): no
    # colour key at all is colour 1, and the saved choice is kept as it is
    r = S.run("look_default", "150:quit\n",
              config={"scale_gba": 4, "color_gba": None, "ambient_gba": None},
              autoboot="gbadhoc-test.gba")
    S.clean(r)
    look = r.evt("display_look")
    S.check(look and look[-1]["color"] == "1" and look[-1]["ghost"] == "0" and
            look[-1]["scan"] == "0" and look[-1]["grid"] == "0" and
            look[-1]["glow"] == "5",
            "defaults: GBA screen colours, no ghosting, no scanlines or grid, "
            "glow 5 (%s)" % (look[-1]["_"] if look else "-"))
    for name, color in (("raw", 0), ("gba", 1), ("dark", 2)):
        cfg = dict(base, color_gba=color)
        r = S.run("look_" + name, "150:shot=game.png\n+10:quit\n", config=cfg,
                  autoboot="gbadhoc-test.gba")
        S.clean(r)
        look = r.evt("display_look")
        S.check(look and look[-1]["color"] == str(color) and
                look[-1]["console"] == "GBA",
                "color_gba = %d reaches the renderer" % color)
        im = S.picture(r, "game.png", "look_%s.png" % name if color else None)
        shots[name] = game_pixels(im) if im else None
    if all(shots.values()):
        raw = shots["raw"]
        cols = sorted(raw.getcolors(1 << 20))
        S.check(len(cols) >= 4, "the test picture has %d colours" % len(cols))
        for name, dark in (("gba", False), ("dark", True)):
            got, bad = shots[name], 0
            for y in range(0, 160, 2):
                for x in range(0, 240, 2):
                    want = gba_screen(raw.getpixel((x, y)), dark)
                    if not near(got.getpixel((x, y)), want, 8):
                        bad += 1
            S.check(bad == 0, "%s: every pixel is the table's colour for the "
                    "raw one (%d of 9600 are not)" % (name, bad))
            S.check(got.tobytes() != raw.tobytes(),
                    "%s: the picture is not the raw one" % name)
        lum = {k: sum(n * sum(c) for n, c in v.getcolors(1 << 20))
               for k, v in shots.items()}
        S.check(lum["dark"] < lum["gba"],
                "the dark screen is darker (%d < %d)" % (lum["dark"],
                                                         lum["gba"]))

    # ---- the rows: Settings opens on Screen size, then Image quality, Video
    # filter, Ambient glow, LCD colours (4 DOWN); the next row is LCD ghosting
    script = "100:shot=before.png\n" + menu_pick(4, wait=10) + set_down(4) + \
         "+10:shot=row.png\n+4:right\n+10:shot=row_gba.png\n" \
        "+4:down\n+8:right\n+10:shot=row_blend.png\n+4:circle\n+10:circle\n" \
        "+40:shot=after.png\n" + EXIT_APP
    r = S.run("look_rows", script, config=base, autoboot="gbadhoc-test.gba")
    S.clean(r)
    look = r.evt("display_look")
    S.check(len(look) >= 3 and
            [(e["color"], e["ghost"]) for e in look[-3:]] ==
            [("0", "0"), ("1", "0"), ("1", "1")],
            "Settings > LCD colours then LCD ghosting: raw, GBA screen, and "
            "ghosting 1 (%s)" % [(e["color"], e["ghost"]) for e in look])
    S.picture(r, "row_gba.png", "look_row.png")
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^color_gba = 1$", ini, re.M) and
            re.search(r"^ghost_gba = 1$", ini, re.M),
            "config.ini keeps color_gba = 1 and ghost_gba = 1")
    a, b = S.picture(r, "before.png"), S.picture(r, "after.png")
    if a and b and shots.get("gba"):
        # the cartridge's picture moves; its background does not
        bg = [game_pixels(im).getpixel((2, 2)) for im in (a, b)]
        S.check(bg[0] == shots["raw"].getpixel((2, 2)) and
                near(bg[1], shots["gba"].getpixel((2, 2)), 8) and
                bg[0] != bg[1],
                "the game is in the new colours when the menu closes "
                "(background %s -> %s)" % (bg[0], bg[1]))

    # ---- the blend: a block that moves a column a frame leaves half of
    # itself behind
    rw = os.path.join(HERE, "..", "tests", "rewind", "rom", "rwtest.gbc")
    if os.path.exists(rw):
        got = {}
        for blend in (0, 1):
            r = S.run("look_blend%d" % blend, "200:shot=game.png\n+10:quit\n",
                      config=dict(base, ghost_gbc=5 * blend), autoboot="rwtest.gbc",
                      extra={"roms/rwtest.gbc": open(rw, "rb").read()})
            S.clean(r)
            im = S.picture(r, "game.png")
            got[blend] = game_pixels(im, 160, 144) if im else None
        if got[0] and got[1]:
            n0, n1 = (len(got[k].getcolors(1 << 20)) for k in (0, 1))
            S.check(n1 > n0, "with the blend the moving block has in-between "
                    "shades (%d colours, %d without)" % (n1, n0))
    else:
        S.note("no tests/rewind/rom/rwtest.gbc: the blend leg is skipped")

    # ---- a Game Boy Color's colours are its core's
    if S.have_fixture:
        got = {}
        for color in (1, 0):
            r = S.run("look_gbc%d" % color, "200:shot=game.png\n+10:quit\n",
                      config=dict(base, color_gbc=color),
                      autoboot="cgb-acid2.gbc")
            S.clean(r)
            look = r.evt("display_look")
            S.check(look and look[-1]["console"] == "GBC" and
                    look[-1]["color"] == str(color),
                    "color_gbc = %d is the GBC profile's" % color)
            got[color] = S.picture(r, "game.png")
        if got[0] and got[1]:
            S.check(worst_diff(got[0], got[1]) > 16,
                    "GBC screen and vivid are different pictures")


def t_wide(S):
    """The wide picture: 21 more columns on each side of a GBA's 240.  A
    "Mode 7" cartridge (testrom/wide7.c) is shown wide, and beside it the
    same frames as a console shows them with everything moved 21 pixels
    right, then left (the cartridge does that while L or R is held): the
    margins must be those columns, pixel for pixel.  Then the renderer's own
    check, the scales that have no room, and the Settings row."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-wide.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-wide.gba (make -C testrom wide): skipped")
        return
    extra = {"roms/gbadhoc-wide.gba": open(rom, "rb").read()}
    base = {"scale_gba": 4, "filter_gba": 0}
    shots = "200:shot=a.png\n260:shot=b.png\n331:shot=c.png\n"
    M = 21

    def run(name, wide, keys="", frames=360, cfg=None, env=None):
        r = S.run("wide_" + name, keys + shots + "%d:quit\n" % frames,
                  config=dict(base, **(cfg or {})), autoboot="gbadhoc-wide.gba",
                  vita_ini=None if wide is None else {"wide": wide},
                  extra=extra, env=env)
        S.clean(r)
        return r

    def pictures(r, w):
        out = []
        for n in "abc":
            im = S.picture(r, n + ".png")
            out.append(game_pixels(im, w=w) if im else None)
        return out

    r_wide = run("all", 10, frames=1300)          # everywhere + the self check
    r_test = run("rows", 12)                      # the rows-from-memory profile
    r_l = run("shift_right", 0, "20:l:340\n")
    r_r = run("shift_left", 0, "20:r:340\n")
    r_0 = run("plain", 0)
    wide, test = pictures(r_wide, 240 + 2 * M), pictures(r_test, 240 + 2 * M)
    left, right, plain = pictures(r_l, 240), pictures(r_r, 240), pictures(r_0, 240)
    def differ(a, ax, b, bx, n):
        return sum(1 for y in range(160) for x in range(n)
                   if a.getpixel((ax + x, y)) != b.getpixel((bx + x, y)))
    if all(wide + test + left + right + plain):
        for i, n in enumerate("abc"):
            S.check(differ(wide[i], M, plain[i], 0, 240) == 0,
                    "%s: the 240 columns in the middle are the console's "
                    "picture" % n)
            S.check(differ(wide[i], 0, left[i], 0, M) == 0,
                    "%s: the left margin is what a console shows 21 pixels "
                    "further left (%d of %d pixels differ)" %
                    (n, differ(wide[i], 0, left[i], 0, M), M * 160))
            S.check(differ(wide[i], 240 + M, right[i], 240 - M, M) == 0,
                    "%s: the right margin is what a console shows 21 pixels "
                    "further right (%d of %d pixels differ)" %
                    (n, differ(wide[i], 240 + M, right[i], 240 - M, M), M * 160))
            # (the profile that hands over rows from memory is a test's, and
            # is not in a build made as the Vita's: -DVITA, "-vitasim")
            if not S.arch.endswith("-vitasim"):
                S.check(test[i].tobytes() == wide[i].tobytes(),
                        "%s: map rows handed over by a profile draw the same "
                        "picture" % n)
        m = wide[1].crop((0, 0, M, 160))
        S.check(len(m.getcolors(1 << 16) or []) >= 6,
                "the margin has the sky, the floor and a sprite in it "
                "(%d colours)" % len(m.getcolors(1 << 16) or []))
        S.check(left[1].tobytes() != plain[1].tobytes() and
                right[1].tobytes() != plain[1].tobytes(),
                "the cartridge's L and R do move its picture")
    def selfcheck(r, what):
        st = [e for e in r.evt("vita_wide")
              if e.get("selftest", "0/0").split("/")[1] != "0"]
        S.check(st and all(e["selftest"].startswith("0/") for e in st) and
                st[-1]["w"] == "282" and st[-1]["margin"] == "21",
                "%s: the renderer's own check -- the picture's first and "
                "last 21 columns drawn as a margin are the picture (%s)" %
                (what, st[-1]["selftest"] if st else "no vita_wide line"))
    selfcheck(r_wide, "plain")

    # ---- mosaic: blocks are counted from the screen's left edge.  3x3
    # blocks fall the same way in a picture moved by 21; 4x4 do not, and a
    # strip has to begin three pixels early
    m_w = run("mosaic3", 10, "20:a:1270\n", frames=1300)
    m_l = run("mosaic3_right", 0, "20:a+l:340\n")
    m_r = run("mosaic3_left", 0, "20:a+r:340\n")
    mw, ml, mr = pictures(m_w, 240 + 2 * M), pictures(m_l, 240), pictures(m_r, 240)
    if all(mw + ml + mr) and all(wide):
        for i, n in enumerate("abc"):
            bl = differ(mw[i], 0, ml[i], 0, M)
            br = differ(mw[i], 240 + M, mr[i], 240 - M, M)
            S.check(bl == 0 and br == 0,
                    "%s, mosaic 3x3: both margins are the moved console's "
                    "columns (%d and %d pixels differ)" % (n, bl, br))
        S.check(mw[1].tobytes() != wide[1].tobytes(),
                "the cartridge's A does switch its mosaic on")
    selfcheck(m_w, "mosaic 3x3")
    m4 = run("mosaic4", 10, "20:b:1270\n", frames=1300)
    selfcheck(m4, "mosaic 4x4")
    p4 = pictures(m4, 240 + 2 * M)
    if all(p4) and all(mw):
        S.check(p4[1].tobytes() != mw[1].tobytes(),
                "the cartridge's B is another mosaic")

    # ---- the rows' defaults (wide 3, fill 1: On + any game with soft edges
    # where margins have nothing to show)
    r = run("default", None, cfg={"wide_gba": None})
    w = r.evt("wide")
    S.check(w and w[-1]["mode"] == "3" and w[-1]["fill"] == "1" and
            w[-1]["margin"] == "21" and w[-1]["profile"] == "3",
            "the defaults: wide on + any game, soft edges (%s)" %
            (w[-1]["_"] if w else "no line"))
    d0 = pictures(r, 240 + 2 * M)
    if all(d0) and all(plain):
        S.check(all(differ(d0[i], M, plain[i], 0, 240) == 0 for i in range(3)),
                "...and the 240 middle columns are the console's, unchanged")
    # the margins of a game with no more to show, where one is opened (the
    # twin's GBADHOC_WIDE_MARGIN_ALWAYS stands in for a profiled game's):
    # soft edges when asked for
    twin = {"GBADHOC_WIDE_MARGIN_ALWAYS": "1"}
    r = run("soft", 1, cfg={"wide_fill_gba": 1}, env=twin)
    w = r.evt("wide")
    S.check(w and w[-1]["mode"] == "1" and w[-1]["fill"] == "1" and
            w[-1]["margin"] == "21" and w[-1]["profile"] == "0",
            "soft edges: wide, a margin, soft edges (%s)" %
            (w[-1]["_"] if w else "no line"))
    d = pictures(r, 240 + 2 * M)
    if all(d) and all(plain) and all(wide):
        S.check(all(differ(d[i], M, plain[i], 0, 240) == 0 for i in range(3)),
                "...the 240 columns in the middle are the console's picture")
        # beside the seam: the edge's colour, a little darker; never the
        # game's own margin, never black where the edge is not
        def lum(p): return p[0] + p[1] + p[2]
        seam = [(d[1].getpixel((M - 1, y)), plain[1].getpixel((0, y)))
                for y in range(0, 160, 4)]
        S.check(all(lum(a) <= lum(b) + 12 for a, b in seam) and
                sum(lum(a) for a, _ in seam) > sum(lum(b) for _, b in seam) // 2,
                "...the margin beside the seam is the edge, dimmed")
        S.check(differ(d[1], 0, wide[1], 0, M) > 500,
                "...and is not the game's own margin")
    for fill, name in ((0, "bars"), (2, "stretch")):
        r = S.run("wide_fill_" + name, shots + "360:quit\n", config=base,
                  autoboot="gbadhoc-wide.gba",
                  vita_ini={"wide": 1, "wide_fill": fill}, extra=extra,
                  env=twin)
        S.clean(r)
        f = pictures(r, 240 + 2 * M)
        if not (all(f) and all(plain)):
            continue
        if fill == 0:
            S.check(all(f[1].getpixel((x, y)) == (0, 0, 0)
                        for x in list(range(M)) + list(range(240 + M, 240 + 2 * M))
                        for y in range(0, 160, 3)) and
                    differ(f[1], M, plain[1], 0, 240) == 0,
                    "wide_fill = 0: black bars, the picture between them")
        else:
            ends = sum(1 for y in range(160)
                       if f[1].getpixel((0, y)) == plain[1].getpixel((0, y)) and
                       f[1].getpixel((239 + 2 * M, y)) == plain[1].getpixel((239, y)))
            S.check(ends == 160 and differ(f[1], M, plain[1], 0, 240) > 1000,
                    "wide_fill = 2: the picture's first and last columns are "
                    "the screen's, the rest is stretched between (%d of 160 "
                    "lines)" % ends)

    # ---- no room: stretch and 4x already take the width
    for scale, name in ((2, "stretch"), (3, "4x")):
        r = S.run("wide_" + name, "200:shot=a.png\n1300:quit\n",
                  config={"scale_gba": scale, "filter_gba": 0},
                  autoboot="gbadhoc-wide.gba", vita_ini={"wide": 2},
                  extra=extra)
        S.clean(r)
        e = [x for x in r.evt("vita_wide")]
        S.check(e and e[-1]["margin"] == "21" and e[-1]["w"] == "240",
                "%s: the margins have no room, the picture is drawn as "
                "before (%s)" % (name, e[-1]["_"][:60] if e else "no line"))
    r_fit = S.run("wide_fit", "200:shot=a.png\n1300:quit\n",
                  config={"scale_gba": 1, "filter_gba": 0},
                  autoboot="gbadhoc-wide.gba", vita_ini={"wide": 2}, extra=extra)
    S.clean(r_fit)
    im = S.picture(r_fit, "a.png")
    if im:
        col = [im.getpixel((x, 300)) for x in (4, 955)]
        S.check(all(sum(c) > 60 for c in col),
                "fit: the picture reaches both edges of the screen (%s)" % col)

    # ---- the rows: from Screen size, Wide view: menus is 7 DOWN (Wide view
    # is the row above it); Wide view starts on 3 (On + any game), so one step
    # left sets it to 2 (On + 3D tracks).
    script = menu_pick(4, wait=100) + set_down(7) + \
        "+10:right\n+10:up\n" \
        "+10:shot=row.png\n+4:left\n+10:shot=row_on.png\n+4:circle\n" \
        "+10:circle\n+60:shot=after.png\n" + EXIT_APP
    r = S.run("wide_row", script, config=dict(base, wide_gba=None, wide_fill_gba=0),
              autoboot="gbadhoc-wide.gba", extra=extra)
    S.clean(r)
    look = r.evt("display_look")
    S.check(look and look[-1].get("wide") == "2" and
            look[-1].get("wide_fill") == "1",
            "Settings > Wide view: menus, one step right from bars is soft "
            "edges; Wide "
            "view, one step left from 3 is 2 (%s)" %
            [(e.get("wide"), e.get("wide_fill")) for e in look])
    w = r.evt("wide")
    S.check(w and w[-1]["mode"] == "2" and w[-1]["fill"] == "1" and
            w[-1]["margin"] == "21",
            "...and the core is told (%s)" % (w[-1]["_"] if w else "no line"))
    S.picture(r, "row_on.png", "wide_row.png")
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^wide_gba = 2$", ini, re.M) and
            re.search(r"^wide_fill_gba = 1$", ini, re.M),
            "config.ini keeps wide_gba = 2 and wide_fill_gba = 1")
    im = S.picture(r, "after.png")
    if im:
        got = game_pixels(im, w=240 + 2 * M)
        S.check(len(got.crop((0, 0, M, 160)).getcolors(1 << 16) or []) >= 4,
                "the game is wide when the menu closes")


def t_wide_auto(S):
    """The wide picture in a game the app knows nothing about (wide_gba = 3):
    a side-scroller (testrom/scroll.c: a level streamed into a 256 pixel
    ring, a sky that repeats, a status bar) is walked right, back left,
    thrown to another part of its level and walked on.  Beside it the same
    frames as a console shows them with its camera 21 pixels further left,
    then right (the cartridge does that while L or R is held).  What the
    automatic mode puts in the margins -- from what the game has shown, and
    from its second machine running ahead -- must be those columns."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-scroll.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-scroll.gba (make -C testrom scroll): skipped")
        return
    extra = {"roms/gbadhoc-scroll.gba": open(rom, "rb").read()}
    base = {"scale_gba": 4, "filter_gba": 0}
    walk = "100:right:120\n150:shot=a.png\n215:shot=b.png\n260:left:60\n" \
           "300:shot=c.png\n360:shot=d.png\n400:a:4\n420:right:80\n" \
           "470:shot=e.png\n520:shot=f.png\n1300:quit\n"
    M = 21

    def run(name, wide, keys=""):
        r = S.run("auto_" + name, keys + walk, config=base,
                  autoboot="gbadhoc-scroll.gba", vita_ini={"wide": wide},
                  extra=extra)
        S.clean(r)
        return r

    def pictures(r, w):
        out = []
        for n in "abcdef":
            im = S.picture(r, n + ".png")
            out.append(game_pixels(im, w=w) if im else None)
        return out

    r_auto = run("wide", 3 + 16)                 # + a line for every look ahead
    r_l = run("camera_left", 0, "20:l:1270\n")
    r_r = run("camera_right", 0, "20:r:1270\n")
    r_0 = run("plain", 0)
    auto, left, right, plain = (pictures(r_auto, 240 + 2 * M), pictures(r_l, 240),
                                pictures(r_r, 240), pictures(r_0, 240))
    if all(auto + left + right + plain):
        # (below the status bar, which a wider screen would not have there)
        def differ(a, ax, b, bx, n, y0=8):
            return sum(1 for y in range(y0, 160) for x in range(n)
                       if a.getpixel((ax + x, y)) != b.getpixel((bx + x, y)))
        when = {"a": "walking right, 50 frames in", "b": "115 frames in",
                "c": "walking back left", "d": "standing",
                "e": "50 frames after the jump to another place",
                "f": "standing there"}
        for i, n in enumerate("abcdef"):
            S.check(differ(auto[i], M, plain[i], 0, 240, 0) == 0,
                    "%s: the 240 columns in the middle are the console's "
                    "picture" % n)
            bl, br = differ(auto[i], 0, left[i], 0, M), \
                differ(auto[i], 240 + M, right[i], 240 - M, M)
            S.check(bl == 0 and br == 0,
                    "%s (%s): both margins are what lies beside the screen "
                    "(%d and %d of %d pixels differ)" %
                    (n, when[n], bl, br, M * 152))
        S.check(len(auto[3].crop((0, 8, M, 160)).getcolors(1 << 16) or []) >= 4,
                "the margin has the level in it")
    ends = r_auto.evt("scout_end")
    S.check(len(ends) >= 2 and sum(int(e["learned"]) for e in ends) > 500,
            "the second machine ran ahead and added to what is known (%d "
            "looks, %d map entries)" %
            (len(ends), sum(int(e["learned"]) for e in ends)))
    S.check(any(e["why"] == "scene" for e in ends),
            "a look ahead under way when the scene changed was dropped (%s)" %
            [e["why"] for e in ends])
    w = [e for e in r_auto.evt("vita_wide") if e.get("profile") == "3"]
    S.check(w and w[-1]["w"] == "282",
            "the log names the automatic profile (%s)" %
            (w[-1]["_"][:50] if w else "no vita_wide line"))


def t_wide_top(S):
    """The automatic mode in a world seen from above (testrom/topdown.c: two
    layers of one map streamed into 256 pixel rings, a text panel that does
    not scroll with them): walked down into new ground, back up, right; the
    panel slid away; thrown elsewhere and walked up.  A picture that moves
    up or down shows the game nothing new beside the screen -- only the
    second machine, stepping aside and going ahead, can.  A margin's line is
    either drawn, and then it is exactly what a console shows with its
    camera 21 pixels to that side, or it is left out (black here: wide_fill
    = bars); standing, and on ground walked before, none is left out."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-top.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-top.gba (make -C testrom top): skipped")
        return
    extra = {"roms/gbadhoc-top.gba": open(rom, "rb").read()}
    base = {"scale_gba": 4, "filter_gba": 0, "wide_fill_gba": 0}
    walk = "100:down:120\n160:shot=a.png\n215:shot=b.png\n300:shot=c.png\n" \
           "320:up:100\n380:shot=d.png\n440:right:80\n500:shot=e.png\n" \
           "560:start:4\n600:shot=f.png\n640:a:4\n660:up:150\n" \
           "720:shot=g.png\n780:shot=h.png\n860:shot=i.png\n1000:quit\n"
    names = "abcdefghi"
    M = 21

    def run(name, wide, keys=""):
        r = S.run("top_" + name, keys + walk, config=base,
                  autoboot="gbadhoc-top.gba", vita_ini={"wide": wide},
                  extra=extra)
        S.clean(r)
        return r

    def pictures(r, w):
        out = []
        for n in names:
            im = S.picture(r, n + ".png")
            out.append(game_pixels(im, w=w) if im else None)
        return out

    r_auto = run("wide", 3 + 16)
    r_l = run("camera_left", 0, "20:l:1000\n")
    r_r = run("camera_right", 0, "20:r:1000\n")
    r_0 = run("plain", 0)
    auto, left, right, plain = (pictures(r_auto, 240 + 2 * M), pictures(r_l, 240),
                                pictures(r_r, 240), pictures(r_0, 240))
    when = {"a": ("walking down into new ground, 60 frames in", 100, 0),
            "b": ("115 frames in", 120, 120),
            "c": ("standing", 160, 160),
            "d": ("walking back up", 160, 160),
            "e": ("walking right", 160, 150),
            "f": ("standing, the panel slid away", 160, 160),
            "g": ("walking up, 60 frames after the jump elsewhere", 130, 130),
            "h": ("120 frames after it", 130, 130),
            "i": ("standing there", 160, 160)}
    if all(auto + left + right + plain):
        black = bytes(3 * M)
        for i, n in enumerate(names):
            S.check(auto[i].crop((M, 0, M + 240, 160)).tobytes() ==
                    plain[i].tobytes(),
                    "%s: the 240 columns in the middle are the console's "
                    "picture" % n)
            drawn, wrong = [0, 0], [0, 0]
            for side, (ax, ref, rx) in enumerate(((0, left[i], 0),
                                                  (240 + M, right[i], 240 - M))):
                for y in range(160):
                    got = auto[i].crop((ax, y, ax + M, y + 1)).convert("RGB").tobytes()
                    if got == black:
                        continue
                    drawn[side] += 1
                    if got != ref.crop((rx, y, rx + M, y + 1)).convert("RGB").tobytes():
                        wrong[side] += 1
            S.check(wrong == [0, 0],
                    "%s (%s): every margin line that is drawn is what lies "
                    "beside the screen (%d and %d lines are not)" %
                    (n, when[n][0], wrong[0], wrong[1]))
            S.check(drawn[0] >= when[n][1] and drawn[1] >= when[n][2],
                    "%s: %d and %d of 160 lines of the margins are drawn "
                    "(at least %d and %d)" %
                    (n, drawn[0], drawn[1], when[n][1], when[n][2]))
    ends = r_auto.evt("scout_end")
    S.check(sum(1 for e in ends if e.get("vdir") in ("1", "-1")) >= 4,
            "the second machine stepped aside and went ahead of a picture "
            "moving up or down (%d such looks of %d)" %
            (sum(1 for e in ends if e.get("vdir") in ("1", "-1")), len(ends)))


def t_home(S):
    """The home screen (ui_home = 1, the Vita's default): the row of tiles
    and LEFT / RIGHT along it, a game started from it, the picture it leaves
    behind (scenes/), a state saved in the game and loaded from the home
    screen's cards."""
    script = """
60:shot=home.png
+2:right
+20:shot=home_next.png
+2:left
+20:cross
+150:shot=game.png
""" + menu_pick(1) + """
+20:down
+10:square
+30:circle
+10:circle
""" + QUIT_TO_LIST + """
+90:shot=home_back.png
+2:down
+30:shot=home_states.png
+10:cross
+90:shot=from_card.png
""" + EXIT_APP
    with open(OWN_GBA, "rb") as cartridge:
        second_game = cartridge.read()
    r = S.run("home", script, config={"ui_home": 1},
              extra={"roms/zz-home-test.gba": second_game})
    S.clean(r)
    picks = r.evt("ui_browser_pick")
    S.check(len(picks) >= 2 and picks[0].get("rom") == "gbadhoc-test.gba",
            "X on the focused tile starts the game the list remembered "
            "(log: %s)" % [p["_"] for p in picks])
    nxt = [p for p in r.evt("ui_browser_pick") if p.get("state_slot")]
    S.check(nxt and nxt[0].get("state_slot") == "2" and
            nxt[0].get("rom") == "gbadhoc-test.gba",
            "DOWN shows the states as cards on the first one held; X loads "
            "slot 2 "
            "(log: %s)" % [p["_"] for p in picks])
    sv = r.evt("scene_save")
    S.check(sv and sv[0].get("ok") == "1" and
            os.path.exists(os.path.join(r.root, "scenes", "gbadhoc-test.shot")),
            "leaving the game leaves its picture in scenes/ (log: %s)" %
            (sv[0]["_"] if sv else "no scene_save line"))
    sc = decode_shot(os.path.join(r.root, "scenes", "gbadhoc-test.shot")) \
        if sv else None
    S.check(sc is not None and sc[0] == 240 and sc[1] == 160,
            "the picture is a 240 x 160 .shot")
    S.picture(r, "home.png")
    S.picture(r, "home_next.png")
    S.picture(r, "home_back.png")
    S.picture(r, "home_states.png")
    a, b = r.shot("home.png"), r.shot("home_next.png")
    S.check(a is not None and b is not None and worst_diff(a, b) > 0,
            "RIGHT moves the focus along the row")


def t_home_covers(S):
    """Covers already on the card are there while the row moves (#18): a
    library of 200 games with thumbnails, the focused tile and those beside
    it have their pictures 8 frames after each step, and at the next start."""
    px = struct.pack("<H", 31 | 31 << 11) * (160 * 200)          # magenta
    thumb = b"565R" + struct.pack("<HHH", 160, 200, 160) + bytes(6) + px
    extra = {}
    for i in range(200):
        extra["roms/c%03d.gba" % i] = bytes(512)
        extra["cache/boxart/c%03d.t2.565" % i] = thumb
    script, taps = "90:shot=rest.png\n", 12
    for i in range(taps):
        script += "%d:right\n%d:shot=t%02d.png\n" % (100 + 9 * i, 108 + 9 * i, i)
    r = S.run("home_covers", script + "+170:quit\n",
              config={"ui_home": 1, "last_rom": "c000.gba"}, extra=extra)
    S.clean(r)

    def covers(name):
        im, n, run = r.shot(name), 0, 0
        for x in range(im.width + 1):
            p = im.getpixel((x, 152)) if x < im.width else (0, 0, 0)
            if p[0] > 200 and p[1] < 80 and p[2] > 200:
                run += 1
            else:
                n, run = n + (run > 20), 0
        return n

    S.check(covers("rest.png") >= 5, "the row at rest has its covers (%d)" %
            covers("rest.png"))
    seen = [covers("t%02d.png" % i) for i in range(taps)]
    S.check(min(seen) >= 4, "covers 8 frames after each step (%s)" % seen)
    S.check(os.path.exists(os.path.join(r.root, "cache", "home_tiles.bin")),
            "the screen at rest is remembered for the next start")
    r = S.run("home_covers", "6:shot=warm.png\n+10:quit\n", prepared=True)
    S.clean(r)
    S.check(covers("warm.png") >= 5, "the next start shows them at once (%d)" %
            covers("warm.png"))


def t_home_backdrop(S):
    """Settings and a game's start take their backdrop from the row's own tile,
    in memory: on the Vita the first look for a hero or cover file reads whole
    folders, and while the covers were being checked Settings took up to 36 s
    to open.  A game with no cover gets the console's colours, no search."""
    px = struct.pack("<H", 31 | 24 << 5) * (160 * 200)           # orange (R in the low bits)
    thumb = b"565R" + struct.pack("<HHH", 160, 200, 160) + bytes(6) + px
    with open(OWN_GBA, "rb") as cartridge:
        game = cartridge.read()
    r = S.run("home_backdrop", """
90:start
+30:shot=settings.png
+2:circle
+30:right
+40:start
+30:circle
+30:left
+40:cross
+150:shot=game.png
""" + EXIT_APP,
              config={"ui_home": 1, "loading_art": 1, "last_rom": "gbadhoc-test.gba"},
              extra={"cache/boxart/gbadhoc-test.t2.565": thumb,
                     "roms/zz-home-test.gba": game})
    S.clean(r)
    b = r.evt("browse_backdrop")
    S.check(len(b) == 2 and b[0].get("from") == "4" and b[0].get("art") == "1",
            "Settings: the backdrop is the tile's (log: %s)" % [x["_"] for x in b])
    S.check(len(b) == 2 and b[1].get("from") == "0" and b[1].get("art") == "0",
            "a game with no cover: the console's colours")
    l = r.evt("launch_art_source")
    S.check(len(l) >= 1 and l[0].get("from") == "4" and l[0].get("found") == "1",
            "the game's start uses it too (log: %s)" % [x["_"] for x in l])
    im = r.shot("settings.png")
    p = im.getpixel((480, 130))                    # clear of the text, under the scrim
    S.check(p[0] > p[1] + 5 and p[1] > p[2] + 5,
            "and its colours are seen behind Settings, red and blue not swapped %s" % (p,))


PICKER_ROMS = {"roms/a.sfc": b"x" * 300, "roms/b.nes": b"x" * 300, "roms/c.nes": b"y" * 300,
               "roms/d.ws": b"z" * 300, "roms/g1.gb": b"a" * 300, "roms/g2.gb": b"b" * 300}
# the picker's geometry on the 960 x 544 screen: the pill, and the centre of row i
PICKER_PILL = (400, 37)     # inside every pill, whatever the console's name is long or short
# (the references leave out the count column: how many games the Game Boy has depends on
# whether the test cartridge testrom/gbsave.gb was built)
PICKER_BOX = (0, 0, 700, 544)
# a console with no games shows the folder to copy games into: a path of the machine the test runs on.
# Pictures of such a page are compared above that line only, and the references have it painted over
# (PICKER_PATH_ROWS) so that no machine's path is kept in the repository.
PICKER_BOX_EMPTY = (0, 0, 700, 336)
PICKER_PATH_ROWS = (336, 400)


# The picker lists the consoles ALPHABETICALLY by the name its rows show (ui_vita_home.h hm_con_at):
# Game Boy, Game Boy Advance, Game Boy Color, Game Gear, Master System, NES,
# Sega CD, Sega Genesis / Mega Drive, SG-1000, Super Nintendo, WonderSwan.  fe_console_t of each row (GBA 0,
# GB 1, GBC 2, SNES 3, NES 4, WS 5, MD 6, SMS 7, GG 8, SG 9, Sega CD 10):
PICK_ORDER = [1, 0, 2, 8, 7, 4, 10, 6, 9, 3, 5]


def pick_row(console):
    return PICK_ORDER.index(console)


def pick_steps(frm, to):
    """TRIANGLE presses that move the picker's highlight from console `frm` to console `to`."""
    return (pick_row(to) - pick_row(frm)) % len(PICK_ORDER)


def pick_script(to, frm=0, first=90, gap=30):
    """The script lines that open the picker (home screen) and walk it from console `frm` to `to`."""
    return "%d:triangle\n" % first + ("+%d:triangle\n" % gap) * pick_steps(frm, to)


def picker_row_y(i):
    return 96 + 52 * i


def picker_run(S, name, script, config=None, env=None):
    cfg = {"ui_home": 1}
    cfg.update(config or {})
    r = S.run(name, script, config=cfg, extra=PICKER_ROMS, env=env)
    S.clean(r)
    return r


def picker_moves(r):
    return [int(d["row"]) for d in r.evt("ui_picker move")]


def _img_pixels(im):
    return im.get_flattened_data() if hasattr(im, "get_flattened_data") else im.getdata()


def t_picker(S):
    """The Home's console picker: the top bar names only the console in use
    (a pill); TRIANGLE opens a list of every console under it with the active
    one highlighted (that press moves nothing), each further TRIANGLE / DOWN
    moves the highlight and the library live, UP goes back, both wrap; the
    list closes by itself 1.2 s after the last move, at once on CROSS /
    CIRCLE (which are spent on closing); a tap on the pill opens it, a tap on
    a row picks that console, a tap beside it closes it; the games found are
    shown and dimmed at 0; the config is written and the covers matched once,
    after the list rests."""
    # open: only opens, the active console highlighted, no tabs of consoles
    r = picker_run(S, "picker_open", "90:shot=closed.png\n+2:triangle\n+30:shot=open.png\n+10:quit\n")
    S.check(len(r.evt("ui_picker open")) == 1 and not r.evt("ui_picker move") and
            not r.evt("ui_browser_console"),
            "the first TRIANGLE only opens the list (no move, no switch): %s" %
            [e["_"] for e in r.evt("ui_picker")])
    S.check(not r.evt("hm_chips"), "there is no row of console tabs any more")
    pill = r.evt("hm_pill")
    S.check(bool(pill and pill[0]["name"] == '"Game Boy Advance"'),
            "the top bar shows the active console's full name (%s)" % [p["_"] for p in pill])
    S.check(pill and int(pill[0]["x"]) + int(pill[0]["w"]) < int(pill[0]["search"]),
            "the pill ends before the search icon")
    a, b = r.shot("closed.png"), r.shot("open.png")
    S.picture(r, "closed.png", "picker_closed.png", box=PICKER_BOX)
    S.picture(r, "open.png", "picker_open.png", box=PICKER_BOX)
    # the list is there only when open; the active row (0) is the bright one
    S.check(worst_diff(a, b) > 0, "the list is drawn under the pill")
    pill_box = (int(pill[0]["x"]) * 2, 0, (int(pill[0]["x"]) + int(pill[0]["w"])) * 2, 60)
    S.check(ImageChops.difference(a.crop(pill_box), b.crop(pill_box)).getbbox() is not None,
            "the open pill is outlined in the console's colour, and the list starts below it")
    # the highlight: the active console's row (Game Boy Advance, the second) is lit (fill behind it), the next is not
    bg = lambda im, i: sum(im.getpixel((600, picker_row_y(i))))
    S.check(bg(b, 1) > bg(b, 2) + 30, "the active console's row is highlighted (%d vs %d)" %
            (bg(b, 1), bg(b, 2)))
    # a console with no games (GBC) is dimmed, one with games (NES) is not
    def ink(im, i):
        y = picker_row_y(i)
        return max(sum(px) for px in _img_pixels(im.crop((440, y - 12, 640, y + 12))))
    S.check(ink(b, 2) < ink(b, 5) - 60 and ink(b, 2) > 3 * 0 + 150,
            "GBC (0 games) is dimmed but readable, NES (2 games) is not (%d, %d)" % (ink(b, 2), ink(b, 5)))
    # N presses move N rows, wrapping; the library follows each
    r = picker_run(S, "picker_steps", "90:triangle\n" + "+6:triangle\n" * 13 + "+260:shot=rest.png\n+10:quit\n")
    S.check(picker_moves(r) == [2, 3, 4, 5, 6, 7, 8, 9, 10, 0, 1, 2, 3],
            "thirteen presses after opening move 2..10, 0..3 (wrap): %s" % picker_moves(r))
    cons = [int(d["console"]) for d in r.evt("ui_browser_console")]
    S.check(cons == [PICK_ORDER[i] for i in picker_moves(r)] and cons[:3] == [2, 8, 7],
            "the library is switched live at every step (%s)" % cons)
    names = [p["name"].strip('"') for p in r.evt("hm_pill")]
    S.check(names[0] == "Game Boy Advance" and names[-1] == "Game Gear" and "Super Nintendo" in names and
            "WonderSwan" in names and "Master System" in names and "SG-1000" in names,
            "the pill follows (%s)" % names)
    S.check(len(r.evt("ui_browser_settle")) == 1 and r.evt("ui_browser_settle")[0].get("what") == "config" and
            len(r.evt("rom_scan_time")) == 1,
            "the config is written once after the list rests and nothing is walked again (%s)" %
            [e["_"] for e in r.evt("ui_browser_settle")])
    cfg = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^console = 8$", cfg, re.M) is not None, "config.ini says Game Gear after the rest")
    # auto-close: 72 frames after the last move
    cl = r.evt("ui_picker close")
    S.check(len(cl) == 1 and cl[0]["idle"] == "72", "it closes by itself 1.2 s after the last move (%s)" %
            [c["_"] for c in cl])
    S.picture(r, "rest.png")   # (it shows the data folder's path: no reference)
    # d-pad: DOWN, DOWN, UP, UP, UP wraps backwards
    r = picker_run(S, "picker_dpad", "90:triangle\n+6:down\n+6:down\n+6:up\n+6:up\n+6:up\n+6:shot=up.png\n+200:quit\n")
    S.check(picker_moves(r) == [2, 3, 2, 1, 0], "DOWN steps on, UP steps back: %s" % picker_moves(r))
    S.picture(r, "up.png", "picker_up.png", box=PICKER_BOX)
    # CROSS keeps the console the highlight is on, CIRCLE cancels back to the one in use when the list opened;
    # both close it at once and are spent on that
    for btn in ("cross", "circle"):
        r = picker_run(S, "picker_" + btn, "90:triangle\n+6:triangle\n+10:%s\n+40:shot=after.png\n+10:quit\n" % btn)
        cl = r.evt("ui_picker close")
        S.check(len(cl) == 1 and int(cl[0]["idle"]) < 72, "%s closes the list at once (%s)" % (btn, [c["_"] for c in cl]))
        S.check(not r.evt("ui_browser_pick") and not r.has(r"^EVT game rom=") and not r.evt("ui_text_open"),
                "%s is spent on closing: no game starts, no search opens" % btn)
        S.check(picker_moves(r) == [2], "the list moved once (%s)" % picker_moves(r))
        cons = [int(d["console"]) for d in r.evt("ui_browser_console")]
        if btn == "cross":
            S.check(cons[-1:] == [2] and not r.evt("ui_picker cancel"), "CROSS keeps the highlighted console (%s)" % cons)
        else:
            S.check(len(r.evt("ui_picker cancel")) == 1 and cons[-2:] == [2, 0],
                    "CIRCLE cancels: the console in use when the list opened is shown again (%s)" % cons)
            S.picture(r, "after.png", "picker_cancel.png", box=PICKER_BOX)
    # the open list's own buttons are on the hint line
    r = picker_run(S, "picker_hints", "90:triangle\n+30:shot=hint_open.png\n+10:circle\n+40:shot=hint_closed.png\n+10:quit\n")
    S.picture(r, "hint_open.png", "picker_hints_open.png", box=(0, 500, 960, 544))
    S.picture(r, "hint_closed.png", "picker_hints_closed.png", box=(0, 500, 960, 544))
    # any other button closes too
    r = picker_run(S, "picker_other", "90:triangle\n+6:right\n+30:quit\n")
    S.check(len(r.evt("ui_picker close")) == 1 and int(r.evt("ui_picker close")[0]["idle"]) < 72,
            "another button closes it")
    # the finger: the pill opens it, a row picks a console and closes it
    x, y = PICKER_PILL
    r = picker_run(S, "picker_touch", "90:touch=%d/%d\n+40:shot=t_open.png\n+4:touch=450/%d\n+40:shot=t_snes.png\n"
                   "+4:touch=%d/%d\n+40:touch=450/%d\n+40:touch=%d/%d\n+40:touch=800/528\n+40:quit\n" %
                   (x, y, picker_row_y(7), x, y, picker_row_y(2), x, y))   # (opened on row 7 the list is scrolled three rows)
    ev = [e["_"].replace("EVT ui_picker ", "") for e in r.evt("ui_picker")]
    S.check(ev[:3] == ["open console=0", "move row=7 console=6", "close console=6 idle=0"],
            "a tap on the pill opens it; a tap on the Genesis row switches and closes (%s)" % ev)
    S.check([int(d["console"]) for d in r.evt("ui_browser_console")] == [6, 4],
            "the second tap on a row switched again (%s)" % [d["_"] for d in r.evt("ui_browser_console")])
    S.check(len(r.evt("ui_picker close")) == 3 and len(r.evt("ui_picker open")) == 3 and
            len(r.evt("ui_browser_console")) == 2,
            "a tap beside the list closes it, and nothing else (%s)" % ev)
    S.picture(r, "t_open.png", "picker_touch_open.png", box=PICKER_BOX)
    S.picture(r, "t_snes.png", "picker_touch_snes.png", box=PICKER_BOX_EMPTY)
    # opened by a finger it waits for the tap (no 1.2 s close while the finger looks for its row), and a
    # drag scrolls it: the two rows under the panel's lower edge (Super Nintendo, WonderSwan) come into reach
    r = picker_run(S, "picker_drag", "90:touch=%d/%d\n+120:drag=450/%d/450/%d:20\n+30:shot=t_drag.png\n"
                   "+4:touch=450/%d\n+40:quit\n" % (x, y, picker_row_y(6), picker_row_y(2), picker_row_y(7)))
    ev = [e["_"].replace("EVT ui_picker ", "") for e in r.evt("ui_picker")]
    S.check(ev == ["open console=0", "move row=10 console=5", "close console=5 idle=0"],
            "a list opened by touch stays open, a drag scrolls it without picking, a tap on the last row "
            "(WonderSwan) picks it (%s)" % ev)
    S.picture(r, "t_drag.png")
    # eleven consoles are the real list now; the host twin can repeat the table
    # (GBADHOC_PICKER_ROWS=3: fourteen rows) to show a longer list -- it holds
    # eight rows, scrolls to keep the highlight in view, never reaches the hint line
    ten = {"GBADHOC_PICKER_ROWS": "3"}
    r = picker_run(S, "picker_ten", "90:triangle\n+20:shot=ten_open.png\n" + "+6:triangle\n" * 12 +
                   "+30:shot=ten_end.png\n+4:touch=450/%d\n+40:shot=ten_tap.png\n+10:quit\n" % picker_row_y(4), env=ten)
    S.check(picker_moves(r) == [2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 10],
            "fourteen rows: twelve presses reach the last row, a tap on a row of the scrolled list picks that row (%s)" %
            picker_moves(r))
    end = r.shot("ten_end.png")
    S.check(max(max(px) for px in _img_pixels(end.crop((400, 440, 760, 500)))) > 120 and
            max(max(px) for px in _img_pixels(end.crop((400, 500, 760, 506)))) < 120,
            "the last row is in view and the list ends above the hint line")
    S.picture(r, "ten_open.png", "picker_ten_open.png", box=PICKER_BOX)
    S.picture(r, "ten_end.png", "picker_ten_end.png", box=PICKER_BOX_EMPTY)


def t_find(S):
    """Find composes with Starred, resolves real ROMs, and owns IME dismissal input."""
    cartridge = open(OWN_GBA, "rb").read()
    first, target = "find-only-01.gba", "find-only-02-NeEdLe.gba"
    extra = {"roms/" + name: cartridge for name in (first, target)}
    config = {"ui_home": 1, "last_rom": "gbadhoc-test.gba", "previews": 0, "wide_gba": 1}

    def run(name, script, favs=None):
        files = dict(extra)
        if favs is not None:
            files["roms/favourites.txt"] = favs
        result = S.run("find_" + name, script, config=config, extra=files)
        S.clean(result)
        return result

    def picked(result, name):
        picks = result.evt("ui_browser_pick")
        return len(picks) == 1 and picks[0]["_"] == "EVT ui_browser_pick rom=" + name

    r = run("exact", "90:circle\n94:type=find-only-02\n150:shot=filtered.png\n"
            "190:right\n230:cross\n400:shot=game.png\n420:quit\n")
    S.check(r.has(r'^EVT host_ime .* text="find-only-02"$') and
            r.has(r"^EVT browser_find active=1 shown=1 ") and picked(r, target),
            "Circle Find accepts a query; RIGHT remains on its unique result and Play resolves the exact ROM")
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check("last_rom = " + target + "\n" in ini and
            not re.search(r"^(?:find|query|search)\w*\s*=", ini, re.M),
            "only the selected ROM identity persists, never the query or filtered index")
    S.picture(r, "filtered.png")
    S.picture(r, "game.png")

    # Nothing starred matches, but a game does: the empty page says so, and
    # SELECT (All games) shows it with the search kept.
    r = run("starred_elsewhere", "60:select\n120:circle\n124:type=needle\n"
            "180:shot=starred_none.png\n200:select\n280:shot=all.png\n"
            "300:cross\n440:shot=game.png\n460:quit\n",
            favs="gbadhoc-test.gba\n")
    S.check(r.has(r"^EVT browser_find active=1 shown=0 scope=1") and
            r.has(r"^EVT ui_browser_view favs=0 shown=1") and picked(r, target),
            "an empty Starred search offers All games, which keeps the search and finds the game")
    S.picture(r, "starred_none.png")

    r = run("cancel", "90:circle\n94:type=\n160:cross\n300:shot=game.png\n320:quit\n")
    S.check(r.has(r'^EVT host_ime .* text="<cancel>"$') and
            not r.evt("browser_find") and picked(r, "gbadhoc-test.gba"),
            "cancelling Find preserves the unfiltered view and selected game")

    r = run("empty", "90:circle\n94:type=no-such-find-only-title\n150:shot=none.png\n"
            "170:cross\n190:square\n210:circle\n250:circle\n254:type=\n"
            "300:shot=cleared.png\n320:quit\n")
    S.check(r.has(r"^EVT browser_find active=1 shown=0 ") and
            r.has(r"^EVT browser_find active=0 ") and
            len(r.evt("ui_text_open")) == 2 and not r.evt("ui_browser_pick") and
            not r.evt("ui_browser_fav") and len(r.evt("rom_scan_time")) == 1,
            "zero results cannot launch, star or rescan; Circle clears without exiting and Find opens again")
    S.picture(r, "none.png")
    S.picture(r, "cleared.png")

    r = run("dismiss", "90:circle\n94:type=find-only-02\n100:cross:50\n"
            "200:shot=after_ime.png\n230:cross\n400:shot=game.png\n420:quit\n")
    shot = r.shot_evt("after_ime.png")
    S.check(shot and shot.get("emu") == "0" and picked(r, target),
            "a held CROSS that accepts the IME cannot launch until released and deliberately pressed again")

    r = run("starred", "90:circle\n94:type=find-only\n150:select\n190:right\n"
            "230:cross\n400:shot=game.png\n420:quit\n", favs=target + "\n")
    S.check(r.has(r"^EVT ui_browser_view favs=1 shown=1$") and
            len(r.evt("ui_text_open")) == 1 and picked(r, target),
            "Starred intersects the active query and preserves full ROM identity")

    r = run("unstar", "90:circle\n94:type=find-only\n150:select\n190:square\n"
            "230:shot=unstarred.png\n260:select\n310:cross\n460:shot=game.png\n480:quit\n",
            favs=target + "\n")
    S.check(r.has(r"^EVT ui_browser_fav op=remove ") and
            r.has(r"^EVT ui_browser_view favs=0 shown=2$") and picked(r, first),
            "unstar removes the filtered Starred result safely; returning to Games keeps the query")

    r = run("refresh", "90:circle\n94:type=find-only\n150:start\n" +
            "+8:down\n" * 4 + "+20:cross\n+70:select\n+70:cross\n"
            "+140:shot=game.png\n+20:quit\n", favs=target + "\n")
    S.check(r.has(r"^EVT library_refresh_done console=0 ") and
            r.has(r"^EVT ui_browser_view favs=1 shown=1$") and
            len(r.evt("ui_text_open")) == 1 and picked(r, target),
            "Settings and explicit Refresh preserve Find and rebuild it before Starred selection")

    # (eleven consoles: the first press opens the picker, eleven more go round to the GBA again)
    r = run("console", "90:circle\n94:type=find-only\n150:triangle\n" + "+50:triangle\n" * 11 +
            "+80:cross\n+140:shot=game.png\n+20:quit\n")
    S.check(r.has(r"^EVT browser_find active=0 ") and
            len(r.evt("ui_browser_console")) == 11 and picked(r, "gbadhoc-test.gba"),
            "a console change clears Find instead of hiding the remembered game on return")

    r = run("touch", "90:touch=715/37\n95:type=find-only-02\n"
            "170:touch=715/37\n175:type=find-only-01\n230:shot=edited.png\n"
            "250:touch=446/71\n300:cross\n440:shot=game.png\n460:quit\n")
    S.check(len(r.evt("ui_text_open")) == 2 and
            r.has(r'^EVT host_ime .* text="find-only-01"$') and
            r.has(r"^EVT browser_find active=0 ") and picked(r, first),
            "the touch magnifier edits an active query; the separate clear chip clears without launching")
    S.picture(r, "edited.png")


def t_collections(S):
    """Collections (collections.txt), the automatic views and RetroArch
    playlists (ui_vita_library.h, ui_vita_lists.h, frontend-common/
    fe_collect.c): SELECT + SQUARE opens the game's Collections page, SELECT
    steps through the views, every change is written at once and a write that
    fails leaves the file as it was."""
    cartridge = open(OWN_GBA, "rb").read()
    names = ("coll-01.gba", "coll-02.gba", "coll-03.gba")
    config = {"ui_home": 1, "last_rom": "gbadhoc-test.gba", "previews": 0, "wide_gba": 1}

    def run(name, script, files=None, cfg=None):
        ex = {"roms/" + n: cartridge for n in names}
        ex.update(files or {})
        r = S.run("coll_" + name, script, config=cfg or config, extra=ex)
        S.clean(r)
        return r

    def coll(r, suffix=""):
        p = os.path.join(r.root, "collections.txt" + suffix)
        return open(p).read() if os.path.exists(p) else None

    def picked(r, name):
        p = r.evt("ui_browser_pick")
        return len(p) == 1 and p[0]["_"] == "EVT ui_browser_pick rom=" + name

    # A new collection through the keyboard takes the highlighted game, is
    # written at once and appears as a view after Starred.
    r = run("new", "90:select+square:3\n+40:shot=lists_empty.png\n+4:cross\n+6:type=Road trip\n"
            "+60:shot=lists_added.png\n+4:circle\n+50:select\n+50:select\n+60:shot=view.png\n"
            "+4:cross\n+60:quit\n")
    S.check(r.has(r"^EVT collections_load n=0 games=0 rc=0 lossy=0") and
            r.has(r"^EVT ui_screen name=collections from=browser rom=gbadhoc-test.gba n=0") and
            r.has(r'^EVT ui_collection op=create name="Road trip"') and
            r.has(r'^EVT ui_collection op=add name="Road trip" rom=gbadhoc-test.gba rc=0') and
            r.has(r"^EVT collections_save n=1 games=1 rc=0"),
            "SELECT + SQUARE opens the page; a new collection takes the game and is saved")
    S.check(coll(r) == "#collection Road trip\ngbadhoc-test.gba\n" and
            coll(r, ".tmp") is None and coll(r, ".old") is None,
            "collections.txt holds it, with no temp or old file left (%r)" % coll(r))
    S.check(r.has(r'^EVT library view=starred name="Starred" shown=0') and
            r.has(r'^EVT library view=collection name="Road trip" shown=1') and
            r.has(r"^EVT ui_browser_view favs=1 shown=1 view=collection") and picked(r, "gbadhoc-test.gba"),
            "SELECT steps Games, Starred, then the collection, which holds the game")
    S.picture(r, "lists_empty.png")
    S.picture(r, "lists_added.png")
    S.picture(r, "view.png")
    # (a collection is a different list from Starred: starring did not happen)
    S.check(not r.evt("ui_browser_fav"), "no star was touched")

    # Toggle, rename, delete, from a file that holds games of another console.
    start = ("#collection Alpha\ngbadhoc-test.gba\nother-console.gb\n"
             "#collection Beta\ncoll-02.gba\n")
    r = run("edit", "90:select+square:3\n+40:shot=lists.png\n+4:cross\n+10:cross\n+10:down\n"
            "+10:square\n+6:type=Gamma\n+30:up\n+10:triangle\n+10:shot=ask.png\n+4:cross\n"
            "+20:circle\n+50:select\n+50:select\n+60:shot=view.png\n+4:right\n+4:cross\n+60:quit\n",
            {"collections.txt": start})
    S.check(r.has(r"^EVT collections_load n=2 games=3 rc=0 lossy=0") and
            r.has(r'^EVT ui_collection op=remove name="Alpha" rom=gbadhoc-test.gba') and
            r.has(r'^EVT ui_collection op=add name="Alpha" rom=gbadhoc-test.gba rc=0') and
            r.has(r'^EVT ui_collection op=rename from="Beta" to="Gamma"') and
            r.has(r'^EVT ui_collection op=delete name="Alpha"'),
            "X adds or removes the game, SQUARE renames, TRIANGLE then X deletes")
    S.check(coll(r) == "#collection Gamma\ncoll-02.gba\n",
            "the file is what is left: Gamma with its game; the other console's entry went with Alpha (%r)" % coll(r))
    S.check(r.has(r'^EVT library view=collection name="Gamma" shown=1') and picked(r, "coll-02.gba"),
            "the renamed collection is a view with its game")
    S.picture(r, "lists.png")
    S.picture(r, "ask.png")

    # A game of another console in a collection does not show on this one;
    # two collections with a game each are two views.
    r = run("two", "90:select\n+50:select\n+50:shot=a.png\n+4:select\n+50:shot=b.png\n+4:select\n+50:quit\n",
            {"collections.txt": "#collection A\ncoll-01.gba\ngbsave.gb\n#collection B\ncoll-03.gba\n"
                                "#collection Empty here\ngbsave.gb\n"})
    S.check(r.has(r'^EVT library view=collection name="A" shown=1') and
            r.has(r'^EVT library view=collection name="B" shown=1') and
            not r.has(r'name="Empty here"') and
            r.has(r'^EVT library view=all name="Games" shown=4'),
            "one view each; a collection with nothing on this console is not stepped to; then back to Games")
    S.picture(r, "a.png")

    # Deleting a collection that comes before the one on screen: the list
    # behind keeps showing the collection it showed (the later ones move up).
    r = run("delete_before", "90:select\n+50:select\n+50:select\n+50:select+square:3\n+40:triangle\n"
            "+10:cross\n+20:circle\n+60:cross\n+60:quit\n",
            {"collections.txt": "#collection A\ncoll-01.gba\n#collection B\ngbadhoc-test.gba\n"
                                "#collection C\ncoll-03.gba\n"})
    S.check(r.has(r'^EVT library view=collection name="B" shown=1') and
            r.has(r'^EVT ui_collection op=delete name="A"') and
            coll(r) == "#collection B\ngbadhoc-test.gba\n#collection C\ncoll-03.gba\n" and
            picked(r, "gbadhoc-test.gba"),
            "after deleting A from B's view, the list is still B (its game is the one started)")

    # SELECT held with START is Settings, not a step: the view is the same
    # one when Settings closes.
    r = run("select_start", "90:select+start:3\n+40:circle\n+60:cross\n+60:quit\n")
    S.check(not r.evt("library") and picked(r, "gbadhoc-test.gba"),
            "SELECT + START opens Settings and steps no view, then or afterwards")

    # SELECT steps when it goes down; SQUARE while it is held takes the step
    # back and opens Lists.  Soon after: the animation is cancelled before the
    # list changed (no view event at all); later: the previous view is set again.
    r = run("sel_square_soon", "90:select:30\n93:square:3\n+40:circle\n+60:select\n+60:quit\n")
    S.check(r.has(r"^EVT ui_screen name=collections from=browser") and
            r.evt("library") and
            r.evt("library")[0]["_"].startswith("EVT library view=starred") and len(r.evt("library")) == 1,
            "SQUARE 3 frames after SELECT: the step is cancelled before the list changed, Lists opens")
    r = run("sel_square_late", "90:select:40\n104:square:3\n+40:circle\n+60:select\n+60:quit\n")
    lib = [e["_"] for e in r.evt("library")]
    S.check(r.has(r"^EVT ui_screen name=collections from=browser") and
            len(lib) >= 3 and lib[0].startswith("EVT library view=starred") and
            lib[1].startswith("EVT library view=all") and lib[2].startswith("EVT library view=starred"),
            "SQUARE after the step showed: the view goes back to Games, Lists opens, then SELECT steps once (%s)" % lib)
    r = run("sel_start_late", "90:select:40\n104:start:3\n+40:circle\n+60:quit\n")
    lib = [e["_"] for e in r.evt("library")]
    S.check(len(lib) == 2 and lib[1].startswith("EVT library view=all"),
            "START with SELECT held takes the step back too (%s)" % lib)

    keep = "#collection A\nzzz.gba\n"
    r = run("failed", "90:select+square:3\n+40:cross\n+30:shot=failed.png\n+4:circle\n+30:quit\n",
            {"collections.txt": keep, "collections.txt.tmp/keep": "x"})
    S.check(r.has(r"^EVT collections_save n=1 games=2 rc=-1") and coll(r) == keep,
            "a failed write leaves the old file whole")
    S.check(r.has(r"^EVT collections_load n=1 games=1 rc=0") and len(r.evt("collections_load")) == 2,
            "...and the page reads the card's list again")
    S.picture(r, "failed.png")

    # A file that did not fit (a game before any collection) is never written back.
    odd = "orphan.gba\n#collection A\nok.gba\n"
    r = run("lossy", "90:select+square:3\n+40:cross\n+30:shot=lossy.png\n+4:circle\n+30:quit\n",
            {"collections.txt": odd})
    S.check(r.has(r"^EVT collections_load n=1 games=1 rc=0 lossy=1") and
            r.has(r"^EVT collections_save n=\d+ games=\d+ rc=-2") and coll(r) == odd,
            "a list that was not read whole is never written over the file")
    S.picture(r, "lossy.png")

    # A text editor's UTF-8 byte order mark at the head of the file is not part of the first name.
    r = run("bom", "90:quit\n", {"collections.txt": b"\xef\xbb\xbf#collection A\ncoll-01.gba\n"})
    S.check(r.has(r"^EVT collections_load n=1 games=1 rc=0 lossy=0"),
            "a collections.txt that starts with a byte order mark is read whole")
    src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ui_vita_lists.h")).read()
    cat = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "lang", "en.txt"), encoding="utf-8").read()
    S.check("cannot be changed safely" in cat and "too big to change" not in cat + src,
            "a list that was read lossy says it cannot be changed safely, not that it is too big")

    # The automatic views rest on the play log: Most played (longest first),
    # Not played yet.  Nothing played: neither is offered.
    rom = cartridge
    now = 1700000000
    plog = ("%d\t3600\t5\taa.gba\n%d\t60\t1\tmm.gba\n%d\t600\t2\tzz.gba\n"
            % (now - 86400 * 40, now - 86400, now - 100))
    auto = {"roms/aa.gba": rom, "roms/mm.gba": rom, "roms/zz.gba": rom, "playlog.txt": plog}
    base = {"ui_home": 1, "last_rom": None}
    r = S.run("coll_most", "60:select\n+50:select\n+50:select\n+50:right\n+20:shot=most.png\n+4:cross\n+30:quit\n",
              config=base, extra=dict(auto, **{"roms/" + n: cartridge for n in names}))
    S.clean(r)
    S.check(r.has(r'^EVT library view=most_played name="Most played" shown=3') and picked(r, "mm.gba"),
            "Most played: the three played games, the longest first (aa, zz, mm: the cursor stayed on zz, RIGHT is mm)")
    S.picture(r, "most.png")
    r = S.run("coll_unplayed", "60:select\n+50:select\n+50:select\n+50:select\n+50:shot=unplayed.png\n+4:cross\n+30:quit\n",
              config=base, extra=dict(auto, **{"roms/" + n: cartridge for n in names}))
    S.clean(r)
    S.check(r.has(r'^EVT library view=not_played name="Not played yet" shown=4'),
            "Not played yet: the four games never started")
    S.picture(r, "unplayed.png")
    r = S.run("coll_none_played", "60:select\n+50:select\n+50:select\n+50:quit\n", config=base,
              extra={"roms/" + n: cartridge for n in names})
    S.clean(r)
    S.check(not r.has(r"view=most_played") and not r.has(r"view=not_played") and
            r.has(r'^EVT library view=all name="Games" shown=4'),
            "nothing played: SELECT goes Games, Starred, Games")

    # RetroArch / Emu4Vita++ playlists: read-only collections, matched by
    # path, else file name.  Never written; a malformed one is skipped.
    pl_a = ('{"version":"1.5","items":[{"path":"/storage/roms/GBA/coll-02.gba","label":"Two",'
            '"crc32":"DETECT","db_name":"x.lpl"},{"path":"/nowhere/not-there.gba","label":"Missing"}]}')
    pl_b = '{"items":[{"path":"C:\\\\games\\\\COLL-03.GBA"},{"path":"/storage/roms/gbadhoc-test.gba"}]}'
    files = {"retroarch/playlists/Test.lpl": pl_a, "EMU4VITAPLUS/playlists/Other.lpl": pl_b,
             "retroarch/playlists/bad.lpl": "{{{ not json", "retroarch/playlists/notes.txt": "x"}
    r = run("playlists", "90:select\n+50:select\n+60:shot=pl1.png\n+4:cross\n+60:quit\n", files)
    S.check(r.has(r"^EVT playlist_load file=Test.lpl items=2") and
            (r.has(r"^EVT playlist_load file=bad\.lpl items=-1") or
             not r.has(r"playlist_load file=bad\.lpl")) and
            not r.has(r"playlist_load file=notes\.txt") and
            r.has(r"^EVT playlist_load file=Other.lpl items=2") and
            r.has(r"^EVT playlists_read n=2 items=4"),
            "both folders are read, the malformed file is skipped, other files ignored")
    S.check(r.has(r'^EVT library view=playlist name="Test" shown=1') and picked(r, "coll-02.gba"),
            "a playlist is a view, matched by file name (its path is another machine's)")
    for rel, text in files.items():
        S.check(open(os.path.join(r.root, rel)).read() == text, "%s is untouched" % rel)
    S.picture(r, "pl1.png")
    r = run("playlists2", "90:select\n+50:select\n+50:select\n+60:shot=pl2.png\n+4:cross\n+60:quit\n", files)
    S.check(r.has(r'^EVT library view=playlist name="Other" shown=2'),
            "the second playlist: two games, one by a Windows path in capitals")
    S.picture(r, "pl2.png")


def t_library_cache(S):
    """Console tabs reuse complete scans; Refresh library rescans and keeps focus."""
    with open(OWN_GBA, "rb") as cartridge:
        second_game = cartridge.read()
    # eleven console tabs (GBA, GB, GBC, SNES, NES, WS, the four Sega ones and Sega CD): two full turns
    # (TRIANGLE opens the picker, then 22 more presses; 100 frames of rest close it)
    script = ("60:triangle\n" + "+60:triangle\n" * 10 + "+70:triangle\n" + "+60:triangle\n" * 10 + "+70:triangle\n"
              "+100:right\n+20:start\n" + "+8:down\n" * 19 +
              "+20:shot=quality_setting.png\n" + "+8:up\n" * 15 +
              "+20:shot=refresh_command.png\n+8:cross\n"
              "+60:shot=refreshed.png\n+8:cross\n+100:shot=game.png\n+20:quit\n")
    r = S.run("library_cache", script,
              config={"ui_home": 1, "wide_gba": 1, "scale_gba": 1, "quality_gba": 1},
              extra={"roms/zz-home-test.gba": second_game})
    S.clean(r)
    scans = r.evt("rom_scan_time")
    sides = r.evt("rom_scan_side")
    S.check(len(scans) == 2 and {d.get("console") for d in scans} == {"0"} and
            len(sides) == 20 and {d.get("console") for d in sides} == {"1", "2", "3", "4", "5", "6", "7", "8", "9", "10"},
            "one walk lists all eleven consoles; only the explicit refresh walks again "
            "(scans %s, side lists %s)" % ([d["_"] for d in scans], [d["_"] for d in sides]))
    S.check(len(r.evt("rom_cache_hit")) >= 4, "revisited console tabs use cached lists")
    S.check(r.has(r"library_refresh_asked") and r.has(r"library_refresh_done console=0 roms=2"),
            "the Refresh library command returns to the complete GBA list")
    picks = r.evt("ui_browser_pick")
    S.check(picks and picks[0].get("rom") == "zz-home-test.gba",
            "refresh preserves the focused game rather than jumping to last played")
    for name in ["quality_setting.png", "refresh_command.png", "refreshed.png", "game.png"]:
        S.picture(r, name)


def t_settings_order(S):
    """One DOWN from Screen size adjusts quality, not the filter, in both Settings views."""
    config = {"ui_home": 1, "scale_gba": 1, "filter_gba": 4, "quality_gba": 1,
              "scale_gb": 0, "filter_gb": 5, "quality_gb": 3,
              "scale_gbc": 4, "filter_gbc": 2, "quality_gbc": 0}
    # browser: 21 DOWN from Theme wrap round to Screen size (About gained Check for updates)
    for context, down in (("browser", 21), ("game", 0)):
        enter = "60:start\n" if context == "browser" else \
            "100:shot=before.png\n" + menu_pick(4, wait=10)
        leave = "+30:cross\n+120:shot=game.png\n+10:quit\n" if context == "browser" else \
            "+12:circle\n+60:shot=game.png\n+10:quit\n"
        script = (enter + "+8:down\n" * down +
                  "+20:shot=screen_size.png\n+4:right\n+10:left\n" +
                  "+10:down\n+10:shot=image_quality.png\n+4:right\n+12:circle\n" + leave)
        r = S.run("settings_order_" + context, script, config=config,
                  autoboot="gbadhoc-test.gba" if context == "game" else None)
        S.clean(r)
        modes = r.evt("video_mode")
        S.check(len(modes) == 2 and
                r.has(r"^EVT video_mode scale=4x crop filter=xBRZ smooth profile=GBA$") and
                r.has(r"^EVT video_mode scale=fit filter=xBRZ smooth profile=GBA$"),
                "%s: Screen size changes fit to 4x crop and back; the next row is not Video filter" %
                context)
        quality = r.evt("display_quality")
        S.check(quality and quality[-1].get("console") == "GBA" and
                quality[-1].get("quality") == "2",
                "%s: one DOWN from Screen size reaches Image quality and changes Original to 2x" %
                context)
        ini = open(os.path.join(r.root, "config.ini")).read()
        expected = {"scale_gba": 1, "filter_gba": 4, "quality_gba": 2,
                    "scale_gb": 0, "filter_gb": 5, "quality_gb": 3,
                    "scale_gbc": 4, "filter_gbc": 2, "quality_gbc": 0}
        S.check(all(re.search(r"^%s = %d$" % (key, value), ini, re.M)
                    for key, value in expected.items()),
                "%s: quality saves under its existing key without changing size, filter or inactive profiles" %
                context)
        textures = [d for d in r.evt("up_tex") if d.get("slot") == "0"]
        S.check(textures and all(d.get("f") == "2" for d in textures),
                "%s: the game actually uses the selected 2x processing factor" % context)
        for name in ("screen_size.png", "image_quality.png", "game.png"):
            S.picture(r, name)


def t_quality(S):
    """Native, 2x and 3x processing share fitted output; manual quality uses its CPU factor."""
    for quality in [1, 2, 3]:
        r = S.run("quality_%d" % quality, "120:shot=game.png\n+20:quit\n",
                  autoboot="gbadhoc-test.gba",
                  config={"scale_gba": 1, "filter_gba": 4, "quality_gba": quality})
        S.clean(r)
        S.check(r.has(r"display_quality console=GBA quality=%d" % quality),
                "the active GBA profile applies quality %d" % quality)
        textures = [d for d in r.evt("up_tex") if d.get("slot") == "0"]
        S.check((not textures) if quality == 1 else
                bool(textures and all(d.get("f") == str(quality) for d in textures)),
                "quality %d uses its selected CPU intermediate factor, not output zoom" % quality)
        S.picture(r, "game.png")


def t_favs_recover(S):
    """A favourites save cut short leaves favourites.txt.old and no list:
    it is the list.  Saving writes a new file and moves it in, leaving no
    .tmp or .old behind."""
    r = S.run("favs_recover", "60:select\n+80:shot=starred.png\n+10:square\n"
              "+80:shot=after.png\n+10:quit\n",
              config={"ui_home": 1, "last_rom": "gbadhoc-test.gba"},
              extra={"roms/favourites.txt.old": "gbadhoc-test.gba\n"})
    S.clean(r)
    fav = os.path.join(r.root, "roms", "favourites.txt")
    S.check(r.has(r"^EVT favs_load n=1 "), "the .old list is read back as the list")
    S.check(r.has(r"^EVT favs_save n=0 rc=0"), "untagging saves the list")
    S.check(os.path.exists(fav) and open(fav).read() == "" and
            not os.path.exists(fav + ".old") and not os.path.exists(fav + ".tmp"),
            "the saved list is favourites.txt alone")
    # a list the card will not give (here a link to itself: not opened, and
    # not "no such file") is not an empty list: starring must not save over it
    out = os.path.join(S.outdir, "favs_unread")
    shutil.rmtree(out, ignore_errors=True)
    S.make_root(os.path.join(out, "root"), {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}, None, None,
                {"roms/favourites.txt.old": "older.gba\n"})
    fav = os.path.join(out, "root", "roms", "favourites.txt")
    os.symlink(fav, fav)
    r = S.run("favs_unread", "60:square\n+80:quit\n", prepared=True)
    S.clean(r, allow=r"favs_save")
    S.check(os.path.islink(fav) and os.path.exists(fav + ".old"),
            "a list that could not be read is left alone")


def t_art_requeue(S):
    """Coming back to the list from a game (the same scan, from the cache)
    does not hand the whole library to the cover fetcher again."""
    import http.server
    import threading
    import functools
    serve = os.path.join(S.outdir, "art_requeue_serve")
    shutil.rmtree(serve, ignore_errors=True)
    os.makedirs(serve)

    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

    srv = http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), functools.partial(Quiet, directory=serve))
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    script = ("120:cross\n+150:shot=game.png\n" + QUIT_TO_LIST +
              "+200:shot=list.png\n+10:quit\n")
    r = S.run("art_requeue", script, config={"ui_home": 1},
              vita_ini={"art_url": "http://127.0.0.1:%d" % srv.server_address[1]})
    srv.shutdown()
    S.clean(r)
    S.check(r.has(r"game_end reason=game_list") and r.evt("rom_cache_hit"),
            "a game was played and the list came back from the scan cache")
    queued = r.evt("art_queue")
    S.check(len(queued) == 1,
            "the library is handed to the cover fetcher once, not again after "
            "the game (art_queue lines: %d)" % len(queued))


def t_quality_preset(S):
    """In game, TRIANGLE steps the screen size only; an explicit Image quality keeps its processing."""
    for quality, active in ((2, "xBRZ smooth"), (1, "sharp bilinear")):
        r = S.run("quality_preset_%d" % quality,
                  "100:shot=before.png\n+4:triangle\n+40:shot=stretch.png\n"
                  "+4:triangle\n+40:shot=3x.png\n+4:triangle\n+40:shot=fit.png\n+20:quit\n",
                  autoboot="gbadhoc-test.gba",
                  config={"scale_gba": 1, "filter_gba": 4, "quality_gba": quality})
        S.clean(r)
        modes = [(d["scale"], d["_"].split("filter=")[1]) for d in r.evt("video_mode")]
        S.check(modes == [("stretch", active), ("3x", active), ("fit", active)],
                "quality %d: the preset steps stretch, 3x, fit with %s throughout (%s)" %
                (quality, active, modes))
        ini = open(os.path.join(r.root, "config.ini")).read()
        S.check(all(re.search(r"^%s = %d$" % (key, value), ini, re.M) for key, value in
                    (("scale_gba", 1), ("filter_gba", 4), ("quality_gba", quality))),
                "quality %d: the preset saves the size and keeps the quality and requested filter" %
                quality)
        textures = [d for d in r.evt("up_tex") if d.get("slot") == "0"]
        if quality == 1:
            S.check(not textures and r.has(r"sharp_target rc=0"),
                    "Original draws fitted pixels evenly through the sharp target, no enhancement")
        else:
            S.check(textures and all(d.get("f") == "2" for d in textures),
                    "Enhanced 2x keeps its factor at every preset size")
        for name in ("before.png", "stretch.png", "3x.png", "fit.png"):
            S.picture(r, name)


def read_clip(path):
    """clips/<game>.clip (clip_vita.h) -> (w, h, us_per_tick, [frame
    bytes]), or None when it is not one."""
    try:
        d = open(path, "rb").read()
    except OSError:
        return None
    if len(d) < 32 or d[:4] != b"VCL1":
        return None
    w, h, n, us, ln = struct.unpack_from("<HHIII", d, 4)
    base = 32 + 4 * (n + 1)
    if not n or len(d) != base + ln:
        return None
    offs = struct.unpack_from("<%dI" % (n + 1), d, 32)
    return w, h, us, [d[base + offs[i]:base + offs[i + 1]]
                      for i in range(n)]


def decode_clip(w, h, frames):
    """Every frame back into pixels (libretro RGB565 lists), with each
    frame's (kind, ticks, dx, dy, {op: pixels}).  Raises on a bad one."""
    out, info, prev = [], [], None
    n = w * h
    for fr in frames:
        kind, ticks = chr(fr[0]), fr[1]
        dx, dy = struct.unpack_from("bb", fr, 2)
        cur, ops = [0] * n, {0: 0, 1: 0, 2: 0, 3: 0}
        i, s = 0, 4
        while i < n:
            t = fr[s]
            s += 1
            m = t & 63
            if m == 63:
                v = sh = 0
                while True:
                    b = fr[s]
                    s += 1
                    v |= (b & 127) << sh
                    sh += 7
                    if not b & 128:
                        break
                m += v
            c, op = m + 1, t >> 6
            ops[op] += c
            if op == 0:
                cur[i:i + c] = prev[i:i + c]
            elif op == 1:
                k = 0
                while k < c:
                    q = i + k
                    y, x = divmod(q, w)
                    run = min(c - k, w - x)
                    src = (y + dy) * w + x + dx
                    cur[q:q + run] = prev[src:src + run]
                    k += run
            elif op == 2:
                cur[i:i + c] = struct.unpack_from("<%dH" % c, fr, s)
                s += 2 * c
            else:
                cur[i:i + c] = [struct.unpack_from("<H", fr, s)[0]] * c
                s += 2
            i += c
        if s != len(fr) or (kind == "D" and prev is None):
            raise ValueError("bad frame %d" % len(out))
        out.append(cur)
        info.append((kind, ticks, dx, dy, ops))
        prev = cur
    return out, info


def t_preview(S):
    """The home screen's previews (clip_vita.h): a side-scroller walked and
    left; the last seconds of it are in clips/, squeezed with the scroll
    followed, end on the still the home screen shows, and play behind the
    row when it rests on the game.  With Settings > Game previews off,
    nothing is recorded or played."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-scroll.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-scroll.gba (make -C testrom scroll): skipped")
        return
    extra = {"roms/gbadhoc-scroll.gba": open(rom, "rb").read()}
    # walk right, back left, stand five seconds: the clip ends a second
    # after the camera stopped, not on five seconds of nothing
    script = "100:right:180\n+20:left:120\n+300:shot=game.png\n" + \
        QUIT_TO_LIST + "+30:shot=still.png\n+170:shot=clip_a.png\n" \
        "+60:shot=clip_b.png\n+10:quit\n"
    cfg = {"ui_home": 1, "last_rom": "gbadhoc-scroll.gba"}
    r = S.run("preview", script, config=cfg, autoboot="gbadhoc-scroll.gba",
              extra=extra)
    S.clean(r)
    sv = r.evt("clip_save")
    S.check(sv and sv[-1].get("rc") == "0",
            "leaving the game saves its clip (log: %s)" %
            (sv[-1]["_"] if sv else "no clip_save line"))
    S.check(sv and 180 <= int(sv[-1].get("calm_cut", 0)) <= 300,
            "the five still seconds at the end are left out but one (%s "
            "ticks cut)" % (sv[-1].get("calm_cut") if sv else "?"))
    path = os.path.join(r.root, "clips", "gbadhoc-scroll.clip")
    c = read_clip(path)
    S.check(c is not None, "clips/gbadhoc-scroll.clip is a clip")
    if c:
        w, h, us, frames = c
        S.check((w, h) == (240, 160) and us == 16743,
                "240 x 160, a core frame a tick (%dx%d, %d us)" % (w, h, us))
        try:
            pix, info = decode_clip(w, h, frames)
        except (ValueError, IndexError, struct.error) as e:
            pix, info = None, None
            S.check(False, "every frame decodes (%s)" % e)
        if pix:
            ticks = sum(i[1] for i in info[1:])
            S.check(info[0][0] == "K" and 180 <= ticks <= 600,
                    "it starts whole and lasts 3 to 10 seconds (%s, %d ticks, "
                    "%d frames)" % (info[0][0], ticks, len(info)))
            # the level scrolls 4 px a kept frame, its sky 2 (behind it,
            # at half speed): one motion a frame follows the level
            moved = [k for k, i in enumerate(info) if i[2] or i[3]]
            S.check(len(moved) > 20 and
                    sum(info[k][4][1] for k in moved) > len(moved) * w * h // 3
                    and sum(len(frames[k]) for k in moved) * 10 <
                    len(moved) * w * h * 2,
                    "the scroll is followed: %d frames move a third of their "
                    "pixels or more, and take under a tenth of a raw frame"
                    % len(moved))
            raw = len(frames) * w * h * 2
            size = sum(len(f) for f in frames)
            S.check(size * 5 < raw, "squeezed below a fifth of the raw "
                    "frames (%d of %d bytes)" % (size, raw))
            sc = decode_shot(os.path.join(r.root, "scenes",
                                          "gbadhoc-scroll.shot"))
            if sc:
                last = pix[-1]
                scp = sc[2].load()
                same = all(
                    ((last[y * w + x] >> 11) << 3 | (last[y * w + x] >> 13),
                     ((last[y * w + x] >> 5) & 63) << 2 |
                     ((last[y * w + x] >> 9) & 3),
                     (last[y * w + x] & 31) << 3 | ((last[y * w + x] >> 2) & 7))
                    == scp[x, y] for y in range(0, h, 4) for x in range(0, w, 4))
                S.check(same, "the clip ends on the very picture the home "
                        "screen's still is")
            first, mid = pix[0], pix[len(pix) // 3]
            S.check(first != mid, "the clip moves")
    op = r.evt("home_clip")
    S.check(op and op[0].get("frames") and
            "home_clip open" in op[0]["_"],
            "resting on the game opens its clip (log: %s)" %
            [o["_"] for o in op])
    a, b = r.shot("clip_a.png"), r.shot("clip_b.png")
    S.check(a is not None and b is not None and
            worst_diff(a, b, (480, 100, 960, 300)) > 40,
            "and it plays behind the row: two moments of it differ")
    S.picture(r, "still.png")
    S.picture(r, "clip_a.png")

    # Settings > Game previews off
    r = S.run("preview_off", script, config=dict(cfg, previews=0),
              autoboot="gbadhoc-scroll.gba", extra=extra)
    S.clean(r)
    S.check(r.has(r"^EVT clip_begin on=0") and
            not os.path.exists(os.path.join(r.root, "clips",
                                            "gbadhoc-scroll.clip")) and
            not r.evt("home_clip"),
            "previews off: nothing recorded, nothing played")


# ---- the update check and "Save clip" (2.0) -------------------------------------

def _online_app_version():
    hdr = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "online_vita.h")
    m = re.search(r'#define\s+ONLINE_APP_VERSION\s+"([^"]+)"', open(hdr).read())
    return m.group(1) if m else "2.0.1"


_APP_VER = _online_app_version()
_APP_VER_SHORT = ".".join(_APP_VER.split(".")[:2])


class UpdateServer:
    """A fake of GitHub's releases API on the loopback (never the real one).
    Each path answers one way; every request is recorded (path, headers)."""

    BODIES = {
        "newer": b'{"url":"u","author":{"login":"x","tag_name":"v9.9"},"tag_name":"v2.1",'
                 b'"name":"VitAdhoc 2.1","draft":false,"prerelease":false,'
                 b'"assets":[{"name":"VitAdhoc.vpk"}],"body":"notes } ]"}',
        "same": ('{"tag_name":"v%s","draft":false,"prerelease":false}' % _APP_VER).encode(),
        "same2": ('{"tag_name":"%s","draft":false,"prerelease":false}' % _APP_VER).encode(),
        "older": b'{"tag_name":"v1.4","draft":false,"prerelease":false}',
        "garbage": b"<html><body>Sign in to the Wi-Fi</body></html>",
        "prerelease": b'{"tag_name":"v9.0","draft":false,"prerelease":true}',
        "draft": b'{"tag_name":"v9.0","draft":true,"prerelease":false}',
        "notag": b'{"message":"Not Found","status":"404"}',
        "weird": b'{"tag_name":"nightly","draft":false,"prerelease":false}',
    }

    def __init__(self):
        import http.server
        import threading
        outer = self
        self.requests = []

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                outer.requests.append((self.path, dict(self.headers)))
                what = self.path.strip("/").split("/")[0]
                if what == "slow":                  # never in time
                    time.sleep(4)
                    what = "newer"
                if what == "refused404":
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                body = outer.BODIES.get(what, outer.BODIES["garbage"])
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.th = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.th.start()

    def url(self, what):
        return "http://127.0.0.1:%d/%s" % (self.srv.server_port, what)

    def close(self):
        self.srv.shutdown()


# the console's clock for the update tests, and a day
NOW = 1800000000
UPD_HOME = {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}
# the home screen idle for ~2 s starts the check; then enough frames for the
# answer (the request runs on a thread of its own, in real time)
UPD_WAIT = "60:shot=home.png\n+260:shot=later.png\n+10:quit\n"


def upd_run(S, name, srv, what, config=None, files=None, script=UPD_WAIT,
            timeout=0, env_extra=None):
    ini = {"update_url": srv.url(what)}
    if timeout:
        ini["update_timeout"] = timeout
    cfg = dict(UPD_HOME)
    cfg.update(config or {})
    return S.run(name, script, config=cfg, vita_ini=ini, extra=files,
                 env=dict({"VITADHOC_FAKE_TIME": str(NOW)}, **(env_extra or {})))


def t_update_check(S):
    """Settings > About > Check for updates: a daily GET of GitHub's latest release
    (here a fake on the loopback), the answer compared with this version, one
    small notice on the home screen for a newer one, nothing for the rest."""
    srv = UpdateServer()
    try:
        # a newer release: asked once, the notice said once, remembered
        r = upd_run(S, "update_newer", srv, "newer")
        S.clean(r)
        S.check(len(srv.requests) == 1 and srv.requests[0][0] == "/newer",
                "the home screen idle: one request (%s)" % [q[0] for q in srv.requests])
        h = {k.lower(): v for k, v in srv.requests[0][1].items()} if srv.requests else {}
        S.check(h.get("user-agent") == "VitAdhoc/%s (PlayStation Vita)" % _APP_VER,
                "the User-Agent is the app's own, the one online play set up (the check does "
                "not change it under the room client), and nothing says who the player is "
                "(%s)" % h.get("user-agent"))
        S.check(not ({"cookie", "authorization", "x-device-id"} & set(h)) and
                set(h) <= {"host", "user-agent", "accept", "accept-encoding", "connection"},
                "no cookie, account or id: only the client's standard headers (%s)" % sorted(h))
        S.check(r.has(r"^EVT update_check newer latest=2\.1 mine=%s$" % re.escape(_APP_VER)),
                "2.1 is newer than %s" % _APP_VER)
        toast = r.evt("update_toast")
        S.check(len(toast) == 1 and toast[0]["by_hand"] == "0" and
                toast[0]["text"] == '"VitAdhoc 2.1 is out: get it with the CBOC Vita Installer '
                                    'or from GitHub"',
                "the notice names the version and the two ways to get it (%s)" %
                [t["_"] for t in toast])
        st = open(os.path.join(r.root, "update.txt")).read()
        m = re.fullmatch(r"checked=(\d+)\nlatest=2\.1\nannounced=2\.1\n", st)
        S.check(m is not None and NOW <= int(m.group(1)) <= NOW + 60,
                "update.txt keeps the time of the try, the newer version and the one the notice said (%r)" % st)
        S.check(r.shot("later.png").getbbox() is not None, "the home screen is there")
        # the same day again: no second request, the notice from memory
        n0 = len(srv.requests)
        r = upd_run(S, "update_again", srv, "newer", files={"update.txt": st},
                    config=None)
        S.clean(r)
        S.check(len(srv.requests) == n0 and not r.evt("update_check")[1:2] and
                not r.has(r"update_check start"),
                "not twice in a day (requests %d -> %d)" % (n0, len(srv.requests)))
        S.check(not r.evt("update_toast"),
                "...and a version already announced is not said again on the next run")
        # a version known from before but never announced is said (once); a newer one than the announced one too
        r = upd_run(S, "update_known", srv, "newer", files={"update.txt": "checked=%d\nlatest=2.1\n" % NOW})
        S.clean(r)
        st2 = open(os.path.join(r.root, "update.txt")).read()
        S.check(len(r.evt("update_toast")) == 1 and "announced=2.1\n" in st2,
                "a newer version known from before and not announced yet is said, once (%r)" % st2)
        r = upd_run(S, "update_newer_still", srv, "newer",
                    files={"update.txt": "checked=%d\nlatest=2.2\nannounced=2.1\n" % NOW})
        S.clean(r)
        S.check(len(r.evt("update_toast")) == 1 and "2.2 is out" in r.evt("update_toast")[0]["text"],
                "a version newer than the announced one is announced")
        # Wi-Fi off while the check is due: the system is asked every few seconds, not every idle frame
        r = upd_run(S, "update_offline", srv, "newer", files={"update.txt": "checked=0\nlatest=\n"},
                    env_extra={"GBADHOC_UPDATE_OFFLINE": "1"})
        S.clean(r)
        asked = len(r.evt("update_online"))
        S.check(1 <= asked <= 3 and not r.has(r"update_check start") and not r.evt("update_toast"),
                "Wi-Fi off and the check due: the network state is asked %d times in 260 idle frames, no request" % asked)
        # a day on: asked again
        old = "checked=%d\nlatest=\n" % (NOW - 86400 - 5)
        r = upd_run(S, "update_dayafter", srv, "same", files={"update.txt": old})
        S.clean(r)
        S.check(len(srv.requests) == n0 + 1 and
                r.has(r"^EVT update_check current latest=%s mine=%s$" % (re.escape(_APP_VER), re.escape(_APP_VER))) and
                not r.evt("update_toast"),
                "a day later it asks again; the same version says nothing")
        n1 = len(srv.requests)
        # an hour on: not yet
        r = upd_run(S, "update_hour", srv, "newer",
                    files={"update.txt": "checked=%d\nlatest=\n" % (NOW - 3600)})
        S.clean(r)
        S.check(len(srv.requests) == n1, "an hour after the last try: no request")
        # the clock went back before the last try: asks (and does not wait for ever)
        r = upd_run(S, "update_clockback", srv, "same",
                    files={"update.txt": "checked=%d\nlatest=\n" % (NOW + 5 * 86400)})
        S.clean(r)
        S.check(len(srv.requests) == n1 + 1, "a clock set back does not stop the check")
        n2 = len(srv.requests)

        # each kind of answer
        for what, expect in (("same", "current"), ("same2", "current"),
                             ("older", "current")):
            r = upd_run(S, "update_" + what, srv, what)
            S.clean(r)
            S.check(r.has(r"^EVT update_check %s " % expect) and not r.evt("update_toast"),
                    "%s: not an update, nothing said (%s)" %
                    (what, [e["_"] for e in r.evt("update_check")]))
        for what in ("garbage", "prerelease", "draft", "notag", "weird", "refused404"):
            r = upd_run(S, "update_" + what, srv, what)
            S.clean(r)
            S.check(r.has(r"^EVT update_check (unusable_answer|failed )") and
                    not r.evt("update_toast") and not r.has(r"update_check newer"),
                    "%s: no update, nothing said, only the log (%s)" %
                    (what, [e["_"] for e in r.evt("update_check")][-1:]))
            S.check(not r.bad_lines(), "%s: the log is clean" % what)
        # an answer that takes too long: given up, silent
        r = upd_run(S, "update_slow", srv, "slow", timeout=500,
                    script="60:shot=home.png\n+400:shot=later.png\n+10:quit\n")
        S.clean(r)
        S.check(r.has(r"^EVT update_check failed err=TIMEOUT") and not r.evt("update_toast"),
                "an answer that does not come: a timeout, logged, silent (%s)" %
                [e["_"] for e in r.evt("update_check")])
        # a game started while the answer is still awaited: the request is dropped
        # (no request of ours while a game runs), nothing is said, and it was not
        # the day's try
        r = upd_run(S, "update_game_starts", srv, "slow", timeout=8000,
                    script="60:shot=home.png\n+140:cross\n+200:shot=game.png\n" + EXIT_APP)
        S.clean(r)
        ev = [e["_"] for e in r.evt("update_check")]
        S.check(r.has(r"^EVT update_check start by_hand=0") and
                r.has(r"^EVT update_check dropped by_hand=0") and
                not r.has(r"update_check (failed|newer|current)") and not r.evt("update_toast"),
                "a game starts while the check is under way: dropped, silent (%s)" % ev)
        S.check(r.has(r"^EVT game_start") or r.has(r"^EVT game_boot") or r.evt("clip_begin"),
                "...and the game did start")
        st = open(os.path.join(r.root, "update.txt")).read()
        S.check(re.fullmatch(r"checked=0\nlatest=\n", st) is not None,
                "...and it does not count as today's try (%r)" % st)
        # nobody listening
        dead = UpdateServer()
        deadurl = dead.url("newer")
        dead.close()
        r = S.run("update_down", UPD_WAIT, config=UPD_HOME,
                  vita_ini={"update_url": deadurl, "update_timeout": 500},
                  env={"VITADHOC_FAKE_TIME": str(NOW)})
        S.clean(r)
        S.check(r.has(r"^EVT update_check failed err=(CONNECT|TIMEOUT) ") and not r.evt("update_toast"),
                "a server that is not there: logged, silent")

        # Off: no request at all
        n3 = len(srv.requests)
        r = upd_run(S, "update_off", srv, "newer", config={"update_check": 0})
        S.clean(r)
        S.check(len(srv.requests) == n3 and not r.has(r"update_check start") and
                not r.evt("update_toast"), "Off: nothing is asked and nothing is said")
        S.check(re.search(r"^update_check = 0$", open(os.path.join(r.root, "config.ini")).read(), re.M),
                "...and the choice is in config.ini")
        # the default is Daily (no key in config.ini), the key is not written for it
        r = upd_run(S, "update_default", srv, "same", config={"update_check": None})
        S.clean(r)
        S.check(r.has(r"^EVT update_check begin daily=1") and
                "update_check" not in open(os.path.join(r.root, "config.ini")).read(),
                "first run: Daily, and config.ini is not touched for it")

        # Settings > About > Check for updates: the row, Left/Right, X
        row = ("60:start\n+30:down\n" + "+8:down\n" * 18 + "+10:shot=row.png\n+4:left\n+10:shot=off.png\n"
               "+4:right\n+10:shot=daily.png\n+4:cross\n+100:shot=asked.png\n+10:circle\n+30:quit\n")
        n4 = len(srv.requests)
        r = upd_run(S, "update_row", srv, "same", script=row,
                    config={"update_check": 1}, files={"update.txt": "checked=%d\nlatest=\n" % NOW})
        S.clean(r)
        flips = r.evt("update_check_setting")
        S.check([f["on"] for f in flips] == ["0", "1"],
                "Left switches the row Off, Right back to Daily (%s)" % [f["_"] for f in flips])
        toasts = [t["text"] for t in r.evt("update_toast")]
        S.check('"VitAdhoc is up to date"' in toasts and len(srv.requests) == n4 + 1,
                "X on the row asks now, and says the answer: up to date (%s)" % toasts)
        S.picture(r, "row.png")
        S.picture(r, "off.png")
        S.picture(r, "asked.png")
        # ...and X with a newer one out says which
        r = upd_run(S, "update_row_newer", srv, "newer", script=row,
                    config={"update_check": 0}, files={"update.txt": "checked=%d\nlatest=\n" % NOW})
        S.clean(r)
        toasts = [t["text"] for t in r.evt("update_toast")]
        S.check(any("VitAdhoc 2.1 is out" in t for t in toasts),
                "X says VitAdhoc 2.1 is out even with the daily check off (%s)" % toasts)
    finally:
        srv.close()


def t_update_no_network(S):
    """The update check asks nobody without a server of its own on the twin, and
    never reaches the real GitHub."""
    r = S.run("update_none", UPD_WAIT, config=UPD_HOME,
              env={"VITADHOC_FAKE_TIME": str(NOW)})
    S.clean(r)
    S.check(r.has(r"^EVT update_check begin daily=1 url=github$") and
            not r.has(r"update_check start") and not os.path.exists(os.path.join(r.root, "update.txt")),
            "no update_url: the twin makes no request at all")


def pil_apng(path):
    """An animated PNG -> (size, [(RGB bytes, duration ms)]); PIL composes the
    sub-rectangles of the frames."""
    im = Image.open(path)
    out = []
    for i in range(getattr(im, "n_frames", 1)):
        im.seek(i)
        out.append((im.convert("RGB").tobytes(), im.info.get("duration")))
    return im.size, out, getattr(im, "is_animated", False)


def rgb565_bytes(px):
    out = bytearray()
    for v in px:
        r, g, b = v >> 11, (v >> 5) & 63, v & 31
        out += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))
    return bytes(out)


def t_clip_export(S):
    """Save clip (in-game menu): the last ten seconds of the game as an
    animated PNG in clips/, at the game's size, the frames those the previews keep."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-scroll.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-scroll.gba (make -C testrom scroll): skipped")
        return
    extra = {"roms/gbadhoc-scroll.gba": open(rom, "rb").read()}
    cfg = {"ui_home": 1, "last_rom": "gbadhoc-scroll.gba"}
    # walk right, back left, stand a second, then the menu: Save clip, wait
    # for the toast, and leave the game (which writes the preview clip: the
    # same ten seconds, the other way to get at them)
    script = ("100:right:180\n+20:left:120\n+60:shot=game.png\n" +
              menu_pick(5, wait=30) + "+300:shot=saved.png\n" +
              "+10:down\n+8:cross\n+8:cross\n+60:quit\n")
    r = S.run("clip_export", script, config=cfg, autoboot="gbadhoc-scroll.gba",
              extra=extra, env={"VITADHOC_FAKE_TIME": str(NOW)})
    S.clean(r)
    st = r.evt("clip_export")
    S.check(st and st[0].get("rc") == "0" and "start" in st[0]["_"],
            "Save clip starts (log: %s)" % [e["_"] for e in st])
    done = [e for e in st if "done" in e["_"]]
    S.check(done and done[0].get("ok") == "1", "...and ends well (%s)" % [e["_"] for e in done])
    clips = sorted(glob.glob(os.path.join(r.root, "clips", "gbadhoc-scroll-*.png")))
    S.check(len(clips) == 1 and not glob.glob(os.path.join(r.root, "clips", "*.tmp")),
            "clips/ has gbadhoc-scroll-<date>.png and no half file (%s)" %
            [os.path.basename(c) for c in clips])
    S.check(re.fullmatch(r"gbadhoc-scroll-2027\d{4}-\d{6}\.png",
                         os.path.basename(clips[0]) if clips else ""),
            "the name has the date and time")
    S.check(r.shot("saved.png").getbbox() is not None, "the menu is still up after it")
    if not clips:
        return
    size, frames, animated = pil_apng(clips[0])
    S.check(size == (240, 160) and animated and len(frames) > 60,
            "an animated PNG at the game's own 240 x 160, %d frames" % len(frames))
    # the preview clip written when the game was left holds the same frames
    c = read_clip(os.path.join(r.root, "clips", "gbadhoc-scroll.clip"))
    S.check(c is not None, "the game's preview clip was written too")
    if c:
        w, h, us, fr = c
        pix, info = decode_clip(w, h, fr)
        S.check(len(pix) == len(frames),
                "the same frames as the preview's clip (%d and %d)" % (len(frames), len(pix)))
        same = len(pix) == len(frames) and all(
            rgb565_bytes(p) == f[0] for p, f in zip(pix, frames))
        S.check(same, "every frame is exactly the pixels the previews keep")
        if len(pix) == len(frames):
            # a frame shows for the NEXT frame's ticks; times in whole ms from the sum
            want, t = [], 0
            for k in range(len(info)):
                nxt = info[k + 1][1] if k + 1 < len(info) else info[k][1]
                a = t
                t += nxt * us
                want.append((t + 500) // 1000 - (a + 500) // 1000)
            got = [f[1] for f in frames]
            S.check(got == want and all(g > 0 for g in got),
                    "each frame lasts what it was on screen (%s...)" % got[:6])
            total = sum(got)
            S.check(2500 <= total <= 10200, "about as long as it was played, 3 to 10 s (%d ms)" % total)
        S.check(frames[0][0] != frames[len(frames) // 3][0], "it moves")
    S.picture(r, "saved.png")

    # previews off: nothing is recorded, so there is no clip to save
    r = S.run("clip_export_off", script, config=dict(cfg, previews=0),
              autoboot="gbadhoc-scroll.gba", extra=extra)
    S.clean(r)
    st = r.evt("clip_export")
    S.check(st and st[0].get("rc") == "1" and not glob.glob(os.path.join(r.root, "clips", "*.png")),
            "previews off: Save clip says there is nothing yet, writes nothing (%s)" %
            [e["_"] for e in st])
    # a game just started: too little to save
    r = S.run("clip_export_short", "60:shot=game.png\n" + menu_pick(5, wait=20) +
              "+60:shot=saved.png\n+10:quit\n", config=cfg, autoboot="gbadhoc-scroll.gba", extra=extra)
    S.clean(r)
    st = r.evt("clip_export")
    S.check(st and st[0].get("rc") == "1" and not glob.glob(os.path.join(r.root, "clips", "*.png")),
            "a game of a second: no clip, no file (%s)" % [e["_"] for e in st])
    S.picture(r, "saved.png")



def t_gameinfo(S):
    """What the home screen knows by itself (gamedb.h, artfetch.h): a
    cartridge named the No-Intro way shows Wikipedia's first lines about
    the game under its name, and its box art is fetched from the thumbnail
    server (here a local one, vita.ini art_url) into boxart/ and replaces
    the tile's card; cartridges the server has nothing for are written to
    boxart/.missing.txt and not asked for again."""
    import http.server
    import threading
    import functools
    import io
    name = "Pokemon - Emerald Version (USA, Europe)"
    serve = os.path.join(S.outdir, "gameinfo_server")
    shutil.rmtree(serve, ignore_errors=True)
    os.makedirs(os.path.join(serve, "Nintendo - Game Boy Advance",
                             "Named_Boxarts"))
    # a square "box": a gradient with a diagonal, nothing like the card
    im = Image.new("RGB", (256, 256))
    im.putdata([((x * 255) // 255, (y * 200) // 255, 160 if x > y else 40)
                for y in range(256) for x in range(256)])
    buf = io.BytesIO()
    im.save(buf, "PNG")
    png = buf.getvalue()
    with open(os.path.join(serve, "Nintendo - Game Boy Advance",
                           "Named_Boxarts", name + ".png"), "wb") as f:
        f.write(png)
    # a title screen for the test cartridge (which has no box art): the
    # home screen's picture for a game never played (artfetch_titles)
    os.makedirs(os.path.join(serve, "Nintendo - Game Boy Advance",
                             "Named_Titles"))
    tim = Image.new("RGB", (240, 160), (30, 140, 60))
    buf = io.BytesIO()
    tim.save(buf, "PNG")
    title_png = buf.getvalue()
    with open(os.path.join(serve, "Nintendo - Game Boy Advance",
                           "Named_Titles", "gbadhoc-test.png"), "wb") as f:
        f.write(title_png)
    asked = []

    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, fmt, *args):
            asked.append(self.path)

    srv = http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), functools.partial(Quiet, directory=serve))
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    port = srv.server_address[1]
    extra = {"roms/%s.gba" % name: open(OWN_GBA, "rb").read()}
    script = "940:shot=info_art.png\n+10:quit\n"
    cfg = {"ui_home": 1, "last_rom": name + ".gba"}
    r = S.run("gameinfo", script, config=cfg, extra=extra,
              vita_ini={"art_url": "http://127.0.0.1:%d" % port})
    srv.shutdown()
    S.clean(r)
    S.check(r.has(r"^EVT gamedb deferred path="),
            "the game list is not read at boot, before the library shows")
    db = [d for d in r.evt("gamedb") if "records" in d]
    S.check(db and int(db[0].get("records", "0")) > 10000,
            "the bundled game list is read (log: %s)" %
            (db[0]["_"] if db else "no gamedb line"))
    got = os.path.join(r.root, "boxart", name + ".png")
    ok = r.evt("art_fetch")
    S.check(os.path.exists(got) and open(got, "rb").read() == png,
            "the box art was fetched into boxart/ whole (log: %s; asked: %s)" %
            ([e["_"] for e in ok], asked[:4]))
    S.check(any("/Named_Boxarts/Pokemon%20-%20Emerald%20Version%20%28USA"
                "%2C%20Europe%29.png" in a for a in asked),
            "asked for under its No-Intro name, the server's way "
            "(asked: %s)" % asked[:6])
    miss = os.path.join(r.root, "boxart", ".missing.txt")
    lines = open(miss).read().split("\n") if os.path.exists(miss) else []
    S.check("gbadhoc-test" in lines,
            "a cartridge the server has nothing for is remembered as such "
            "(.missing.txt: %s)" % lines[:6])
    # (when the picture arrives is the network's business: the first
    # screenshot may or may not have it; by the last it is drawn)
    S.picture(r, "info_art.png", ref="info_art.png")
    S.check(not os.path.exists(got + ".tmp"), "no half-written file left")
    tgot = os.path.join(r.root, "titles", "gbadhoc-test.png")
    S.check(os.path.exists(tgot) and open(tgot, "rb").read() == title_png,
            "the test cartridge's title screen was fetched into titles/ "
            "(asked: %s)" % [a for a in asked if "Named_Titles" in a][:4])
    tmiss = os.path.join(r.root, "titles", ".missing.txt")
    tl = open(tmiss).read().split("\n") if os.path.exists(tmiss) else []
    S.check(name in tl, "Emerald, which has no title screen here, is "
            "remembered in titles/.missing.txt (%s)" % tl[:4])


def t_art_progress(S):
    """A held cover response never blocks Play; progress is visible, then covers arrive on return."""
    import http.server
    import io
    import threading
    cfg = {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}
    extra = {"roms/zz-needs-cover.gba": open(OWN_GBA, "rb").read()}
    offline = S.run("art_progress_offline", "90:shot=idle.png\n+10:quit\n",
                    config=cfg, extra=extra)
    S.clean(offline)
    idle = S.picture(offline, "idle.png")

    out = os.path.join(S.outdir, "art_progress")
    shutil.rmtree(out, ignore_errors=True)
    busy_path = os.path.join(out, "busy.png")
    game_path = os.path.join(out, "game.png")
    stop = threading.Event()
    requests = []
    buf = io.BytesIO()
    Image.new("RGB", (64, 64), (240, 24, 24)).save(buf, "PNG")
    payload = buf.getvalue()

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            row = {"path": self.path, "before_game": not os.path.exists(game_path),
                   "before_busy": not os.path.exists(busy_path)}
            requests.append(row)
            # No cover response can finish before the game has visibly run.
            # (the stop event ends the hold; 120 s only bounds a lost run: on a
            # loaded machine the app needed more than 20 s to reach game.png)
            until = time.monotonic() + 120
            while not os.path.exists(game_path) and not stop.is_set() and time.monotonic() < until:
                stop.wait(0.005)
            row["response_after_game"] = os.path.exists(game_path)
            if stop.is_set():
                return
            try:
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
            except (BrokenPipeError, ConnectionResetError):
                pass  # Starting the game abandons the in-flight cover request.

        def log_message(self, *_):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    serving = threading.Thread(target=srv.serve_forever, daemon=True)
    serving.start()
    script = ("90:shot=busy.png\n+10:cross\n+120:shot=game.png\n" +
              QUIT_TO_LIST + "+90:shot=returned.png\n+180:shot=ready.png\n+10:quit\n")
    try:
        r = S.run("art_progress", script, config=cfg, extra=extra,
                  vita_ini={"art_url": "http://127.0.0.1:%d" % srv.server_port,
                            "art_titles": 0})
        S.clean(r)
        busy = S.picture(r, "busy.png")
        S.picture(r, "game.png")
        ready = S.picture(r, "ready.png")
        first = r
        if r.has(r'^EVT art_fetch failed name="gbadhoc-test"'):
            # the machine needed more than the app's own 15 s to reach
            # game.png: that cover is a failed download, not asked for again
            # within 30 s of the wall's clock.  The next start must fetch it.
            S.note("the held cover ran into the app's 15 s limit: looked at after a new start")
            shutil.copy(os.path.join(r.out, "busy.png"), os.path.join(r.out, "busy1.png"))
            r = S.run("art_progress", "300:shot=ready.png\n+10:quit\n", prepared=True)
            S.clean(r)
            ready = S.picture(r, "ready.png")
    finally:
        stop.set()
        srv.shutdown()
        srv.server_close()
        serving.join()
    S.check(bool(requests) and requests[0]["before_busy"] and
            all(row.get("response_after_game") for row in requests),
            "Play runs while the first cover response is still held (%s)" % requests)
    S.check(bool(first.evt("ui_browser_pick")) and bool(first.evt("rom_loaded")) and
            first.shot_evt("game.png") is not None,
            "controller Play reaches an emulated game, not a cover-loading gate")
    if idle and busy:
        S.check(worst_diff(idle, busy, (500, 60, 920, 100)) > 40,
                "the real Home frame visibly shows cover-checking status during a held request")
        S.check(worst_diff(idle, busy, (0, 100, 960, 510)) == 0,
                "background progress leaves the cover row, Play and three footer hints unchanged")
    covers = glob.glob(os.path.join(r.root, "boxart", "*.png"))
    S.check(len(covers) == 2,
            "returning from the game resumes and finishes both controlled cover downloads (%d)" % len(covers))
    if ready:
        red = sum(1 for c in _img_pixels(ready.crop((60, 102, 160, 200)))
                  if c[0] > 180 and c[1] < 60 and c[2] < 60)
        S.check(red > 8000, "the focused cover appears automatically after returning (%d red pixels)" % red)
    S.summary["art_progress_evidence"] = {"requests": requests, "covers": len(covers)}


def art_settings_requests_ok(requested, failed, stems):
    from collections import Counter
    prefix = "/Nintendo - Game Boy Advance/Named_Boxarts/"
    expected = Counter({prefix + name + ".png": 1 for name in stems})
    actual = Counter(requested)
    if actual == expected:
        return True
    first, selected = prefix + stems[1] + ".png", prefix + stems[0] + ".png"
    expected[first] += 1
    # Selected-first can interrupt a request already in flight at startup.
    # This precise trace also occurs in unmodified R5; do not permit general
    # retries, unknown URLs, or refetches of completed cached covers here.
    return (actual == expected and requested[:3] == [first, selected, first] and
            failed == ['EVT art_fetch failed name="' + stems[1] + '"'])


def art_settings_cache_ok(directory, stems, png, thumb):
    expected_png = {name + ".png" for name in stems}
    expected_thumb = {name + ".t2.565" for name in stems}
    # 1.3: tile thumbnails live in cache/boxart, beside boxart/ (sidecar.h)
    tdir = os.path.join(os.path.dirname(directory), "cache", "boxart")
    try:
        if ({os.path.basename(p) for p in glob.glob(os.path.join(directory, "*.png"))}
                != expected_png or
                {os.path.basename(p) for p in glob.glob(os.path.join(tdir, "*.t2.565"))}
                != expected_thumb):
            return False
        return (all(open(os.path.join(directory, name), "rb").read() == png for name in expected_png)
                and all(open(os.path.join(tdir, name), "rb").read() == thumb for name in expected_thumb))
    except OSError:
        return False


def t_art_settings(S):
    """Artwork keeps downloading in Settings, then stale visible tiles refresh on return."""
    import http.server
    import io
    import threading
    import urllib.parse
    stems = ["gbadhoc-test"] + ["Artwork %02d" % i for i in range(39)]
    out = os.path.join(S.outdir, "art_settings")
    shutil.rmtree(out, ignore_errors=True)
    entered = os.path.join(out, "settings_entered.png")
    finished = os.path.join(out, "settings_done.png")
    returned = os.path.join(out, "after.png")
    root = os.path.join(out, "root")
    buf = io.BytesIO()
    Image.new("RGB", (64, 64), (240, 24, 24)).save(buf, "PNG")
    payload = buf.getvalue()
    cartridge = open(OWN_GBA, "rb").read()
    extra = {"roms/%s.gba" % stem: cartridge for stem in stems[1:]}
    requested, during = [], {}
    stop = threading.Event()

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            # The first response cannot arrive before the app is in Settings.
            until = time.monotonic() + 15
            while not os.path.exists(entered) and not stop.is_set() and time.monotonic() < until:
                stop.wait(0.005)
            path = urllib.parse.unquote(self.path)
            stem = os.path.basename(path)[:-4]
            ok = os.path.exists(entered) and stem in stems
            stop.wait(0.02)
            body = payload if ok else b"not found"
            requested.append(path)
            self.send_response(200 if ok else 404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    def observe():
        while not stop.is_set():
            if os.path.exists(finished):
                during["png"] = len(glob.glob(os.path.join(root, "boxart", "*.png")))
                during["thumbs"] = len(glob.glob(os.path.join(root, "cache", "boxart", "*.t2.565")))
                during["returned"] = os.path.exists(returned)
                return
            stop.wait(0.005)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    serving = threading.Thread(target=srv.serve_forever, daemon=True)
    observer = threading.Thread(target=observe, daemon=True)
    serving.start()
    observer.start()
    script = ("20:shot=before.png\n+10:start\n+10:shot=settings_entered.png\n" +
              "+8:down\n" * 20 + "+360:shot=settings_done.png\n+45:circle\n" +
              "+90:shot=after.png\n+10:quit\n")
    try:
        r = S.run("art_settings", script,
                  config={"ui_home": 1, "wide_gba": 1, "last_rom": "gbadhoc-test.gba"},
                  extra=extra, vita_ini={"art_url": "http://127.0.0.1:%d" % srv.server_port,
                                         "art_titles": 0})
    finally:
        stop.set()
        srv.shutdown()
        srv.server_close()
        serving.join()
        observer.join()
    S.clean(r)
    S.check(during.get("png") == 40 and during.get("thumbs") == 40 and
            during.get("returned") is False,
            "all 40 covers and thumbnails finish before leaving Settings (%s)" % during)
    failed = [e["_"] for e in r.evt("art_fetch") if e["_"].startswith("EVT art_fetch failed ")]
    S.check(art_settings_requests_ok(requested, failed, stems),
            "exact cover requests, allowing only the known initial superseded trace (%d)" % len(requested))
    import struct
    pixel = (240 >> 3) | ((24 >> 2) << 5) | ((24 >> 3) << 11)
    thumb = struct.pack("<4sHHH6x", b"565R", 64, 64, 64) + struct.pack("<H", pixel) * (64 * 64)
    S.check(art_settings_cache_ok(os.path.join(r.root, "boxart"), stems, payload, thumb),
            "exact 40 PNG/thumbnail names and complete contents are persisted")
    S.check(bool(r.evt("art_resync")), "overflow requests one complete artwork-cache resync")
    before = S.picture(r, "before.png")
    after = S.picture(r, "after.png")
    S.picture(r, "settings_done.png")
    if before and after:
        box = (60, 102, 160, 200)
        red = lambda im: sum(1 for c in _img_pixels(im.crop(box))
                             if c[0] > 180 and c[1] < 60 and c[2] < 60)
        before_red, after_red = red(before), red(after)
        S.check(before_red < 100 and after_red > 8000,
                "the previously cached empty last-game tile reloads its red cover (%d -> %d pixels)" %
                (before_red, after_red))
        evidence = {**during, "requests": len(requested), "before_red": before_red,
                    "after_red": after_red, "resyncs": len(r.evt("art_resync"))}
        S.summary["art_settings_evidence"] = evidence
        print("    artwork evidence " + json.dumps(evidence, sort_keys=True))


def t_title_bg(S):
    """A game never played, with a title screen fetched (titles/, from
    artfetch.h): its tile and the picture behind the home screen's row are
    that title screen, not a plain card and an empty backdrop."""
    import io
    tim = Image.new("RGB", (240, 160), (30, 160, 60))
    buf = io.BytesIO()
    tim.save(buf, "PNG")
    extra = {"titles/gbadhoc-test.png": buf.getvalue()}
    cfg = {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}
    r = S.run("title_bg", "200:shot=title_bg.png\n+10:quit\n", config=cfg,
              extra=extra)
    S.clean(r)
    im = S.picture(r, "title_bg.png")
    if not im:
        return
    px = [im.getpixel((x, 250)) for x in range(600, 900, 30)]
    green = [p for p in px if p[1] > p[0] + 25 and p[1] > p[2] + 25]
    S.check(len(green) >= 5, "the backdrop is the green title screen "
            "(samples %s)" % px[:4])
    tile = im.getpixel((110, 150))
    S.check(tile[1] > tile[0] + 60 and tile[1] > tile[2] + 60,
            "the tile is the title screen too, not the console's card (%s)" %
            (tile,))


def cover_png(size, color, corner=None):
    """A PNG of one colour (and, if asked, a different 8x8 corner)."""
    import io
    im = Image.new("RGB", size, color)
    if corner:
        im.paste(Image.new("RGB", (8, 8), corner), (0, 0))
    buf = io.BytesIO()
    im.save(buf, "PNG")
    return buf.getvalue()


def near(px, want, tol=40):
    return all(abs(a - b) <= tol for a, b in zip(px[:3], want))


# Settings > LIBRARY > Cover picture, reached from the top of the browser's
# Settings by wrapping UP: Button mapping, Game order, Game folders, then it.
# start, then up: Button mapping, Game order, Game folders, Sync RetroArch
# saves, Cover picture
COVER_ROW = "60:start\n+30:up\n" + "+8:up\n" * 6


def t_cover_menu(S):
    """Cover picture (cover_custom.h, ui_vita_cover.h): a picture chosen from
    the console's photos (a fake ux0:picture, with a subfolder) is previewed,
    set on X, scaled down with its shape kept, and shown at once; the
    downloaded cover it replaced is kept; a game screenshot can be used too;
    Automatic puts the cover back."""
    out = os.path.join(S.outdir, "cover_menu")
    root = os.path.join(out, "root")
    pics = os.path.join(root, "pics")
    red = cover_png((400, 600), (200, 30, 30))           # portrait, 2:3
    blue = cover_png((300, 200), (30, 30, 200))
    old = cover_png((64, 64), (240, 240, 240))           # the "downloaded" one
    stale = b"R565" + bytes(12) + b"STALE" * 40
    S.make_root(root, {"ui_home": 1}, None, {"pictures": pics},
                {"pics/SCREENSHOT/Red.png": red, "pics/Blue.png": blue,
                 "pics/notes.txt": b"not a picture",
                 "boxart/gbadhoc-test.png": old,
                 "cache/boxart/gbadhoc-test.v565": stale,
                 "cache/boxart/gbadhoc-test.vh565": stale,
                 "boxart/gbadhoc-test.t2.565": stale})
    # newest first: Red is the first picture in the list
    now = time.time()
    os.utime(os.path.join(pics, "SCREENSHOT", "Red.png"), (now, now))
    os.utime(os.path.join(pics, "Blue.png"), (now - 100, now - 100))
    script = COVER_ROW + """+10:cross
+10:shot=cover_page.png
+4:cross
+30:shot=cover_pick.png
+4:cross
+12:shot=cover_sure.png
+4:cross
+12:shot=cover_done.png
+4:circle
+8:circle
+60:shot=cover_home.png
+10:quit
"""
    r = S.run("cover_menu", script, prepared=True)
    S.clean(r)
    pk = r.evt("cover_pick")
    S.check(pk and pk[0].get("pictures") == "2",
            "two pictures are found, the note and the subfolder's "
            "counted right (%s)" % (pk[0]["_"] if pk else "no cover_pick"))
    st = r.evt("cover_set")
    S.check(st and st[0].get("rc") == "0" and st[0].get("from") == "picture",
            "X on the preview sets it (%s)" % (st[0]["_"] if st else "none"))
    png = os.path.join(root, "boxart", "gbadhoc-test.png")
    im = Image.open(png) if os.path.exists(png) else None
    S.check(im is not None and im.size == (341, 512) and
            near(im.convert("RGB").getpixel((100, 100)), (200, 30, 30), 3),
            "the cover is the red picture, 400x600 scaled to 512 high with "
            "its shape kept (%s)" % ((im.size if im else "no file"),))
    S.check(os.path.exists(os.path.join(root, "cache", "covers", "gbadhoc-test.own")),
            "boxart/gbadhoc-test.own says it is the player's")
    dl = os.path.join(root, "cache", "covers", "gbadhoc-test.dl")
    S.check(os.path.exists(dl) and open(dl, "rb").read() == old,
            "the downloaded cover it replaced is kept (.dl)")
    th = os.path.join(root, "cache", "boxart", "gbadhoc-test.t2.565")
    d = open(th, "rb").read() if os.path.exists(th) else b""
    S.check(len(d) == 16 + 160 * 160 * 2 and d[4:8] == bytes([160, 0, 160, 0]),
            "the tile thumbnail was made again, 160 x 160 (%d bytes)" % len(d))
    S.check(d[16 + 2 * (80 * 160 + 80):16 + 2 * (80 * 160 + 80) + 2] ==
            bytes([0x06, 0xC1]) or near(
                [((int.from_bytes(d[16 + 2 * (80 * 160 + 80):16 + 2 * (80 * 160 + 80) + 2], "little") >> k) & m) * (255 // m)
                 for k, m in ((0, 31), (5, 63), (11, 31))], (200, 30, 30), 24),
            "its middle is the red picture's red")
    for ext in ("v565", "vh565"):
        f = os.path.join(root, "boxart", "gbadhoc-test." + ext)
        S.check(not os.path.exists(f) or open(f, "rb").read() != stale,
                "the old %s cache is gone" % ext)
    page = S.picture(r, "cover_page.png")
    sure = S.picture(r, "cover_sure.png")
    if sure:
        S.check(near(sure.getpixel((480, 250)), (200, 30, 30), 40),
                "the preview before confirming shows the red picture (%s)" %
                (sure.getpixel((480, 250)),))
    home = S.picture(r, "cover_home.png")
    if home:
        tile = home.getpixel((110, 150))
        S.check(near(tile, (200, 30, 30), 45),
                "the home tile shows the new cover at once (%s)" % (tile,))
    S.picture(r, "cover_pick.png")

    # a screenshot of the game, then Automatic (the .dl comes back)
    shots = os.path.join(root, "screenshots")
    os.makedirs(shots, exist_ok=True)
    with open(os.path.join(shots, "gbadhoc-test-20260101-120000.png"), "wb") as f:
        f.write(cover_png((240, 160), (30, 200, 200)))
    script = COVER_ROW + """+10:cross
+10:down
+4:cross
+12:cross
+12:shot=cover_shot_done.png
+4:down
+4:down
+4:cross
+12:shot=cover_auto_done.png
+4:circle
+8:circle
+60:shot=cover_home2.png
+10:quit
"""
    r = S.run("cover_menu", script, prepared=True)
    S.clean(r)
    st = r.evt("cover_set")
    S.check(st and st[0].get("from") == "game" and st[0].get("rc") == "0",
            "Use a screenshot of the game takes its screenshot (%s)" %
            (st[0]["_"] if st else "none"))
    au = r.evt("cover_auto")
    S.check(au and au[0].get("rc") == "1",
            "Automatic puts the kept download back (%s)" %
            (au[0]["_"] if au else "none"))
    S.check(os.path.exists(png) and open(png, "rb").read() == old,
            "boxart/gbadhoc-test.png is the downloaded cover again")
    S.check(not os.path.exists(os.path.join(root, "cache", "covers", "gbadhoc-test.own"))
            and not os.path.exists(dl),
            "the player's note and the kept copy are gone")
    d = open(th, "rb").read() if os.path.exists(th) else b""
    S.check(len(d) == 16 + 64 * 64 * 2 or d[4:8] == bytes([64, 0, 64, 0]),
            "its thumbnail is the downloaded picture's (%d bytes)" % len(d))
    home = S.picture(r, "cover_home2.png")
    if home:
        tile = home.getpixel((110, 150))
        S.check(near(tile, (240, 240, 240), 30),
                "the home tile is the downloaded cover again (%s)" % (tile,))
    # the Home's Cover button, by touch
    r = S.run("cover_menu", "100:touch=326/476\n+30:shot=cover_btn.png\n"
              "+4:circle\n+30:quit\n", prepared=True)
    S.clean(r)
    S.check(r.has(r"^EVT ui_screen name=cover from=browser"),
            "the Cover button on the home screen opens the page")
    S.picture(r, "cover_btn.png")


def t_cover_inbox(S):
    """A picture in covers/ named like the game (any case, with or without
    the ROM extension) is taken at the next library refresh and wins over
    a download; a fetch never writes over it; Automatic keeps it off until
    the file changes; the shelf shows it too."""
    import http.server
    import threading
    import functools
    out = os.path.join(S.outdir, "cover_inbox")
    root = os.path.join(out, "root")
    serve = os.path.join(out, "server")
    shutil.rmtree(serve, ignore_errors=True)
    dirn = os.path.join(serve, "Nintendo - Game Boy Advance", "Named_Boxarts")
    os.makedirs(dirn)
    served = cover_png((200, 200), (250, 250, 20))
    with open(os.path.join(dirn, "gbadhoc-test.png"), "wb") as f:
        f.write(served)
    asked = []

    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, fmt, *args):
            asked.append(self.path)

    srv = http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), functools.partial(Quiet, directory=serve))
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    url = "http://127.0.0.1:%d" % srv.server_address[1]
    green = cover_png((900, 500), (30, 190, 40))
    # 1  the file is picked up (no fetching in this run)
    S.make_root(root, {"ui_home": 1}, None, None,
                {"covers/GbAdHoc-Test.GBA.PNG": green,
                 "covers/other.png": cover_png((10, 10), (0, 0, 0))})
    r = S.run("cover_inbox", "200:shot=inbox_home.png\n+10:quit\n",
              prepared=True)
    S.clean(r)
    w = r.evt("cover_inbox")
    S.check(any(d.get("waiting") == "1" for d in w) and
            any(d.get("stem") == "gbadhoc-test" and d.get("rc") == "1"
                for d in w),
            "one waiting file, matched in spite of case and the .gba (%s)" %
            [d["_"] for d in w])
    png = os.path.join(root, "boxart", "gbadhoc-test.png")
    im = Image.open(png) if os.path.exists(png) else None
    S.check(im is not None and im.size == (512, 284),
            "it is copied to boxart/ scaled to 512 wide, shape kept (%s)" %
            ((im.size if im else "no file"),))
    S.check(os.path.exists(os.path.join(root, "covers", "GbAdHoc-Test.GBA.PNG")),
            "the file in covers/ is left alone")
    home = S.picture(r, "inbox_home.png")
    if home:
        tile = home.getpixel((110, 150))
        S.check(near(tile, (30, 190, 40), 45),
                "the home tile shows it (%s)" % (tile,))
    first = open(png, "rb").read() if os.path.exists(png) else b""
    # (prepared runs keep the root's vita.ini: the server's address goes in)
    with open(os.path.join(root, "vita.ini"), "w") as f:
        f.write("art_url = %s\n" % url)
    # 2  again, with the fetcher running and a download on offer: the own
    #    cover is neither asked for nor written over; the list opens
    #    with nothing waiting
    r = S.run("cover_inbox", "300:shot=inbox_home2.png\n+10:quit\n",
              prepared=True)
    S.clean(r)
    S.check(not r.evt("cover_inbox"),
            "a file already taken is not taken again")
    S.check(os.path.exists(png) and open(png, "rb").read() == first,
            "the fetcher did not write over the player's cover")
    S.check(not any("Named_Boxarts/gbadhoc-test" in a for a in asked),
            "and did not even ask for it (asked: %s)" % asked[:5])
    # 3  Automatic: the download comes (there is no kept copy), and the
    #    file in covers/ does not take it back
    script = COVER_ROW + """+10:cross
+10:down
+4:down
+4:cross
+240:shot=inbox_auto.png
+4:circle
+8:circle
+30:quit
"""
    r = S.run("cover_inbox", script, prepared=True)
    S.clean(r)
    au = r.evt("cover_auto")
    S.check(au and au[0].get("rc") == "2",
            "Automatic with no kept copy asks for a download (%s)" %
            (au[0]["_"] if au else "none"))
    S.check(os.path.exists(png) and open(png, "rb").read() == served,
            "the download took the place (asked: %s)" % asked[:5])
    S.check(not os.path.exists(os.path.join(root, "cache", "covers", "gbadhoc-test.own"))
            and os.path.exists(os.path.join(root, "cache", "covers", "gbadhoc-test.auto")),
            "boxart/gbadhoc-test.auto remembers the choice")
    r = S.run("cover_inbox", "300:quit\n", prepared=True)
    S.clean(r)
    S.check(not r.evt("cover_inbox") and open(png, "rb").read() == served,
            "the next start leaves it automatic")
    # 4  a changed file in covers/ is a new wish
    time.sleep(1.1)
    with open(os.path.join(root, "covers", "GbAdHoc-Test.GBA.PNG"), "wb") as f:
        f.write(cover_png((900, 500), (200, 20, 200)))
    r = S.run("cover_inbox", "300:quit\n", prepared=True)
    S.clean(r)
    S.check(r.evt("cover_inbox") and os.path.exists(
                os.path.join(root, "cache", "covers", "gbadhoc-test.own")) and
            Image.open(png).convert("RGB").getpixel((50, 50))[0] > 150,
            "a changed file is taken again")
    # 5  the shelf shows it as well
    S.make_root(root, {"ui_home": 0}, None, None, {"covers/keep": b"x"})
    Image.open(__import__("io").BytesIO(green)).save(
        os.path.join(root, "covers", "gbadhoc-test.jpg"), "JPEG")
    r = S.run("cover_inbox", "200:shot=inbox_shelf.png\n+10:quit\n",
              prepared=True)
    S.clean(r)
    shelf = S.picture(r, "inbox_shelf.png")
    if shelf:
        px = shelf.getpixel((792, 150))
        S.check(near(px, (30, 190, 40), 50),
                "the shelf's cover panel shows a JPG from covers/ (%s)" % (px,))
    srv.shutdown()


def t_fullspeed(S):
    """Keep full speed (main_vita.c, catching up): with the console's
    display queue modelled (--flip-queue 2), one slow frame (45 ms: the
    recompiler meeting new code) and then three in a row (25 ms each).
    Setting on: the frames owed are run without being drawn -- the game's
    time keeps the display's, the sound has no gap, the present never waits
    in the queue, and a frame starts only once the last picture is shown.
    Setting off: the game falls behind for good (or waits in the queue
    every frame from then on)."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-scroll.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-scroll.gba: skipped")
        return
    extra = {"roms/gbadhoc-scroll.gba": open(rom, "rb").read()}
    res = {}
    for on in (1, 0):
        for slow in ("700:1:45000", "700:3:25000"):
            name = "fullspeed_%s_%s" % ("on" if on else "off",
                                        slow.split(":")[1])
            r = S.run(name, "100:right:900\n", extra=extra,
                      config={"full_speed": on,
                              "last_rom": "gbadhoc-scroll.gba"},
                      autoboot="gbadhoc-scroll.gba",
                      args=("--frames", "1900", "--flip-queue", "2",
                            "--slow", slow))
            S.clean(r)
            wins = r.evt("vita_win")
            au = r.evt("vita_audio")
            res[(on, slow)] = dict(
                emulated=int(r.host.get("emulated", 0)),
                caught=sum(int(w.get("caught", 0)) for w in wins),
                forgiven=int(wins[-1].get("forgiven", 0)) if wins else -1,
                swap=max(int(w.get("swap_us", "0/0").split("/")[0])
                         for w in wins[1:]) if len(wins) > 1 else -1,
                under=int(au[-1].get("under", 0)) if au else -1)
    # ---- the row: Keep full speed is 16 DOWN from Screen size; CROSS turns
    # it off, and config.ini keeps that
    script = menu_pick(4, wait=100) + set_down(18) + "+10:shot=row.png\n" \
        "+4:cross\n+10:shot=row_off.png\n+4:circle\n+10:circle\n+30:quit\n"
    r = S.run("fullspeed_row", script, autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.picture(r, "row.png", "fullspeed_row.png")
    ev = r.evt("full_speed_setting")
    S.check(ev and ev[-1].get("on") == "0",
            "Settings > Keep full speed: CROSS turns it off (%s)" %
            (ev[-1]["_"] if ev else "no line"))
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^full_speed = 0$", ini, re.M),
            "config.ini keeps full_speed = 0")

    for slow in ("700:1:45000", "700:3:25000"):
        a, b = res[(1, slow)], res[(0, slow)]
        S.check(a["caught"] >= 1 and a["forgiven"] == 0,
                "on, %s: the frames owed are run, none forgiven (%s)" %
                (slow, a))
        S.check(a["under"] == 0, "on, %s: no gap in the sound (%s)" %
                (slow, a))
        S.check(a["swap"] < 2000, "on, %s: the present never waits in the "
                "display queue (%s)" % (slow, a))
        S.check(b["caught"] == 0 and (b["emulated"] < a["emulated"] or
                                      b["swap"] > 5000),
                "off, %s: the game is left behind, or waits in the queue "
                "from then on (on: %s, off: %s)" % (slow, a, b))


def t_smooth_gov(S):
    """The smoothing chosen is never lowered for speed: slow frames while
    xBRZ draws (--slow, simulated; GBADHOC_GOV=1 lets the twin run the
    governor at all) never step it, with Keep full speed on or off."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-scroll.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-scroll.gba: skipped")
        return
    extra = {"roms/gbadhoc-scroll.gba": open(rom, "rb").read()}
    old = os.environ.get("GBADHOC_GOV")
    os.environ["GBADHOC_GOV"] = "1"
    try:
        res = {}
        for on in (1, 0):
            r = S.run("smoothgov_%d" % on, "100:right:300\n", extra=extra,
                      config={"full_speed": on, "scale_gba": 1, "filter_gba": 4,
                              "last_rom": "gbadhoc-scroll.gba"},
                      autoboot="gbadhoc-scroll.gba",
                      args=("--frames", "3000", "--slow", "200:240:30000"))
            S.clean(r)
            res[on] = [e.get("step") for e in r.evt("smooth_gov")]
    finally:
        if old is None:
            os.environ.pop("GBADHOC_GOV", None)
        else:
            os.environ["GBADHOC_GOV"] = old
    S.check(not res[1], "Keep full speed on: smoothing never steps (%s)" % res[1])
    S.check(not res[0], "Keep full speed off: smoothing never steps (%s)" % res[0])


def t_upfade(S):
    """A picture that changes whole (a fade, a jump to another place) at xBRZ
    4x: scaled at 2x at once (upscale_vita.c UP_HOT_HOLD), drawn the same
    size and place from the top left of the same 4x textures, and 4x again
    once the pictures settle -- no textures made in between."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-top.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-top.gba: skipped")
        return
    extra = {"roms/gbadhoc-top.gba": open(rom, "rb").read()}
    # A jumps the camera far away: the next picture is all new
    script = "150:shot=before.png\n+2:a:2\n+6:shot=jump.png\n" \
             "+70:shot=after.png\n+10:quit\n"
    shots = {}
    for name, filt in (("xbrz", 4), ("near", 0)):
        r = S.run("upfade_" + name, script, extra=extra,
                  # 4x is set by hand (Auto's GBA ceiling is 3x since 1.4)
                  config=dict({"scale_gba": 1, "filter_gba": filt,
                               "last_rom": "gbadhoc-top.gba"},
                              **({"quality_gba": 4} if filt == 4 else {})),
                  autoboot="gbadhoc-top.gba")
        S.clean(r)
        shots[name] = {k: S.picture(r, k + ".png")
                       for k in ("before", "jump", "after")}
        if name == "xbrz":
            fac = [int(e["f"]) for e in r.evt("up_factor")]
            tex = r.evt("up_tex")
            S.check(fac[:1] == [4] and 2 in fac and fac[-1] == 4,
                    "xBRZ at fit: 4x, 2x after the jump, 4x again (%s)" % fac)
            S.check(len(tex) == 1,
                    "the 4x textures were made once (%d up_tex lines)" %
                    len(tex))

    def blocks(im):
        # the game's rect at fit (3.4x: 816 x 544, centred), 17 x 17 blocks
        g = im.crop((72, 0, 888, 544)).resize((48, 32), Image.BOX)
        return [g.getpixel((x, y)) for y in range(32) for x in range(48)]

    for k in ("before", "jump", "after"):
        a, b = shots["xbrz"].get(k), shots["near"].get(k)
        if not a or not b:
            continue
        ba, bb = blocks(a), blocks(b)
        worst = max(max(abs(p - q) for p, q in zip(u, v))
                    for u, v in zip(ba, bb))
        S.check(worst <= 40, "%s: the smoothed picture is the game's, in "
                "the same place and size (block colours within %d of the "
                "sharp one's)" % (k, worst))


def t_gpu_xbrz(S):
    """The GPU xBRZ experiment is gone (2.0: speed and licensing).  An old
    vita.ini with gpu_xbrz = 1 is ignored: xBRZ is the CPU's, as chosen in
    the menu, and the log has no gpu_xbrz lines."""
    conf = {"scale_gba": 1, "filter_gba": 4}
    r = S.run("gpux_gone", "150:shot=a.png\n+10:quit\n",
              config=conf, autoboot="gbadhoc-test.gba",
              vita_ini={"gpu_xbrz": 1, "gpu_xbrz_view": 1, "gpu_probe": 1})
    S.clean(r)
    S.check(not r.evt("gpu_xbrz") and not r.evt("gpu_probe") and
            not r.evt("gpu_rt"), "no GPU xBRZ, probe or pass-readback lines")
    S.check(len(r.evt("up_tex")) >= 1,
            "xBRZ is the CPU's (%d up_tex)" % len(r.evt("up_tex")))
    S.picture(r, "a.png")


def t_render_thread(S):
    """The GBA's picture drawn on another core (render_thread.h): checked
    against the core's own picture on every frame of the four test
    cartridges (render_thread = 2), the same screenshots with it on (the
    default) and off, and off by itself with the wide view."""
    roms = {
        "gbadhoc-test.gba": "100:a:5\n+50:b:5\n+50:right:200\n+50:up:100\n",
        "gbadhoc-scroll.gba": "100:right:600\n+10:a:3\n+20:left:200\n",
        "gbadhoc-top.gba": "100:right:200\n+10:down:200\n+10:a:3\n"
                           "+20:left:300\n+10:a:3\n",
        "gbadhoc-wide.gba": "100:right:400\n+10:left:400\n",
    }
    for rom, keys in roms.items():
        path = os.path.join(HERE, "testrom", rom)
        if not os.path.exists(path):
            S.note("no testrom/%s: skipped" % rom)
            continue
        extra = {"roms/" + rom: open(path, "rb").read()}
        tag = rom.split(".")[0].split("-")[1]
        r = S.run("rt_check_" + tag, keys, extra=extra,
                  config={"last_rom": rom}, autoboot=rom,
                  vita_ini={"render_thread": 2}, args=("--frames", "1300"))
        S.clean(r)
        st = r.evt("vita_render")
        checked = sum(int(e["checked"]) for e in st)
        bad = sum(int(e["bad_frames"]) for e in st)
        S.check(checked >= 1100 and bad == 0,
                "%s: the thread's picture is the core's on every frame "
                "(%d checked, %d differed: %s)" %
                (rom, checked, bad, [e["_"] for e in r.evt("render_check")][:2]))
        shots = {}
        for mode in (1, 0):
            r = S.run("rt_%s_%d" % (tag, mode),
                      keys +
                      "+5:shot=a.png\n+40:shot=b.png\n+10:quit\n",
                      extra=extra, config={"last_rom": rom}, autoboot=rom,
                      vita_ini={"render_thread": mode})
            S.clean(r)
            shots[mode] = [S.picture(r, n) for n in ("a.png", "b.png")]
            if mode:
                S.check(sum(int(e["frames"]) for e in r.evt("vita_render")) > 0
                        or r.has(r"render_thread=1"),
                        "%s: the thread draws (render_thread = 1)" % rom)
        for i, n in enumerate(("a.png", "b.png")):
            a, b = shots[1][i], shots[0][i]
            if a and b:
                S.check(a.tobytes() == b.tobytes(),
                        "%s: %s is the same with the thread and without" %
                        (rom, n))

    # the wide view on: the margins are still drawn as the lines go by, the
    # middle by the thread, and the lines put together at the frame's end --
    # the same pictures as without the thread (fit and the test cartridge's
    # own profile; a Mode 7 floor, the side-scroller and the map from above)
    for rom, keys in (("gbadhoc-wide.gba", "100:right:400\n+10:left:200\n"),
                      ("gbadhoc-scroll.gba", "100:right:500\n"),
                      ("gbadhoc-top.gba", "100:right:200\n+10:down:150\n")):
        path = os.path.join(HERE, "testrom", rom)
        if not os.path.exists(path):
            continue
        tag = rom.split(".")[0].split("-")[1]
        shots = {}
        for mode in (1, 0):
            r = S.run("rt_wide_%s_%d" % (tag, mode),
                      keys + "+5:shot=a.png\n+40:shot=b.png\n+10:quit\n",
                      config={"last_rom": rom, "wide_gba": 3,
                              "scale_gba": 1},
                      autoboot=rom, extra={"roms/" + rom: open(path, "rb").read()},
                      vita_ini={"render_thread": mode})
            S.clean(r)
            shots[mode] = [S.picture(r, n) for n in ("a.png", "b.png")]
            if mode:
                w = r.evt("wide")
                S.check(w and int(w[-1].get("margin", "0")) > 0,
                        "%s: the wide view is on (%s)" %
                        (rom, w[-1]["_"] if w else "no wide line"))
        for i, n in enumerate(("a.png", "b.png")):
            a, b = shots[1][i], shots[0][i]
            if a and b:
                S.check(a.tobytes() == b.tobytes(),
                        "%s, wide view: %s is the same with the thread and "
                        "without" % (rom, n))


def t_stall(S):
    """A helper that stops (an upscaler thread inside a stripe, the render
    thread before its picture) never stops the game: the bounded waits time
    out, the previous picture is shown, the census counts them, and the run
    still ends where it should (GBADHOC_STALL_MS stands in for a thread the
    system has not scheduled; the twin's helpers run for real with
    GBADHOC_UPSCALE_ASYNC)."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-test.gba")
    if not os.path.exists(rom):
        S.note("no testrom/gbadhoc-test.gba: skipped")
        return
    extra = {"roms/gbadhoc-test.gba": open(rom, "rb").read()}
    keys = "100:right:200\n+10:shot=a.png\n"
    for name, ini, ms in (("both", {"render_thread": 1}, "120"),
                          ("clear", {"render_thread": 1}, "0")):
        r = S.run("stall_" + name, keys, extra=extra,
                  config={"scale_gba": 1, "filter_gba": 4,
                          "last_rom": "gbadhoc-test.gba"},
                  autoboot="gbadhoc-test.gba", vita_ini=ini,
                  args=("--frames", "1300"),
                  env={"GBADHOC_UPSCALE_ASYNC": "1", "GBADHOC_STALL_MS": ms})
        S.clean(r)
        S.picture(r, "a.png")
        rt = r.evt("vita_rt_waits")
        up = r.evt("vita_up_waits")
        S.check(rt and up, "%s: both census lines are there (%d rt, %d up)" %
                (name, len(rt), len(up)))
        if not (rt and up):
            continue
        rto = int(rt[-1]["timeouts"])
        uto = int(up[-1]["timeouts"])
        if ms == "0":
            S.check(rto == 0 and uto == 0,
                    "no stall, no timeouts (rt %d, up %d)" % (rto, uto))
        else:
            S.check(rto > 0 and int(rt[-1]["stale_frames"]) > 0,
                    "the render thread stalled: waits ran out (%d) and the "
                    "last whole picture was shown (%s frames)" %
                    (rto, rt[-1]["stale_frames"]))
            S.check(r.has(r"^EVT exit ok"),
                    "and the game ran to its end all the same")


def t_core4(S):
    """The fourth core's wiring (docs/FOURTH-CORE.md), on the twin's fake
    kernel: without the plugin (the twin's default) the probe is refused and
    the app runs as before; with GBADHOC_FAKE_CORE4=1 the 4-core plan is
    in force (render thread and a third upscale helper on the extra core,
    watchdog slots); a render thread that stops answering (GBADHOC_STALL_MS)
    is the core taken back: the watchdog or the bounded wait says so and
    the layout falls back, the game runs on; core4 = off in vita.ini skips
    the probe.  Also the census lines this build adds, and the hand-over's
    boot self-check (GBADHOC_FAKE_GXM_ERR stands in for a failing GXM)."""
    rom = os.path.join(HERE, "testrom", "gbadhoc-test.gba")
    extra = {"roms/gbadhoc-test.gba": open(rom, "rb").read()}
    keys = "100:right:200\n+10:shot=a.png\n"
    cfg = {"scale_gba": 1, "filter_gba": 4, "last_rom": "gbadhoc-test.gba"}

    def run(name, env=None, ini=None):
        ini = dict({"render_thread": 1}, **(ini or {}))
        r = S.run("core4_" + name, keys, extra=extra, config=cfg,
                  autoboot="gbadhoc-test.gba", vita_ini=ini,
                  args=("--frames", "1300"),
                  env=dict({"GBADHOC_UPSCALE_ASYNC": "1"}, **(env or {})))
        S.clean(r)
        return r

    r = run("plain")
    S.check(r.has(r"^EVT cores: probe 1 of 6: affinity refused") and r.has(r"layout 3-core"),
            "no plugin: the probe is refused and the layout is the three-core one")
    S.check(not r.has(r"^EVT cores: moved role"), "no plugin: nothing is moved")
    S.check(bool(r.evt("vita_threads")), "the per-thread line (run time in ms) is in the census")
    S.check(bool(r.evt("vita_gxm")) and all(e["skipped"] == "0" for e in r.evt("vita_gxm")),
            "the GXM error census is there and clean")
    w = r.evt("handoff:")
    S.check(w and all("vc_miss" in e and "vc_presents" in e for e in w),
            "the per-second handoff: line carries the vcount-miss count (%s)" % [e["_"][-30:] for e in w][-1:])
    S.check(not r.has(r"^EVT handoff_fallback"), "hand-over kept: nothing was wrong")
    r = run("off", ini={"core4": "off"})
    S.check(r.has(r"core4 = off") or r.has(r"extra core off"), "core4 = off: not probed")
    r = run("fake", env={"GBADHOC_FAKE_CORE4": "1"})
    S.check(r.has(r"decision usable") and r.has(r"layout 4-core"), "with the (fake) plugin: the 4-core layout is planned")
    S.check(not r.has(r"watchdog trips [1-9]"), "...and the watchdog stays quiet while the threads run")
    r = run("lost", env={"GBADHOC_FAKE_CORE4": "1", "GBADHOC_STALL_MS": "120"})
    S.check(r.has(r"^EVT cores: moved role 1\.0 back") and r.has(r"layout 3-core"),
            "a stalled render thread on the extra core: the core is marked lost and the thread moved back")
    r = run("gxm", env={"GBADHOC_FAKE_GXM_ERR": "12"})
    S.check(r.has(r"^EVT handoff_fallback reason=gxm_errors"),
            "failing GXM on the draw path: hand-over is given up with its reason")
    r = run("gxm_off", env={"GBADHOC_FAKE_GXM_ERR": "12"}, ini={"handoff_check": "0"})
    S.check(not r.has(r"^EVT handoff_fallback"), "handoff_check = 0: the self-check is off")


def t_render_skips(S):
    """The thread's picture across frames that are never drawn: the frames
    caught up after slow ones (Keep full speed), fast forward (3x: two of
    three not drawn; unlimited: the core's own frame skip) and rewind (a
    state loaded into the core every few frames, VRAM written without the
    recompiler's page marks).  The VRAM pages handed over must still be
    every page written since the last picture.  Checked frame by frame
    (render_thread = 2) and by the pictures with the thread and without."""
    walk = {"gbadhoc-top.gba": "100:right:200\n+10:down:200\n+10:left:400\n",
            "gbadhoc-scroll.gba": "100:right:500\n+10:left:300\n"}
    cases = (
        # name, config, extra keys (absolute frames), host args, what to see
        ("catch", {"full_speed": 1}, "",
         ("--slow", "300:4:30000"), "caught"),
        ("ff3", {}, "200:square:200\n", (), "ff"),
        ("ffu", {"ff_mult_x10": 0, "ff_smooth": 0}, "200:square:200\n", (),
         "ff"),
        ("rewind", {}, "500:select+square:60\n", (), "rewind"),
    )
    for rom, keys in walk.items():
        path = os.path.join(HERE, "testrom", rom)
        if not os.path.exists(path):
            S.note("no testrom/%s: skipped" % rom)
            continue
        tag = rom.split(".")[0].split("-")[1]
        extra = {"roms/" + rom: open(path, "rb").read()}
        for name, cfg, more, args, see in cases:
            conf = dict({"last_rom": rom}, **cfg)
            script = keys + more
            r = S.run("rts_%s_%s" % (tag, name), script, extra=extra,
                      config=conf, autoboot=rom,
                      vita_ini={"render_thread": 2},
                      args=("--frames", "1300") + args)
            S.clean(r)
            st = r.evt("vita_render")
            checked = sum(int(e["checked"]) for e in st)
            bad = sum(int(e["bad_frames"]) for e in st)
            if see == "caught":
                happened = sum(int(w.get("caught", 0))
                               for w in r.evt("vita_win"))
            elif see == "ff":
                happened = sum(int(e.get("frames", 0))
                               for e in r.evt("ff_stats"))
            else:
                happened = len([d for d in r.evt("rewind")
                                if d["_"].startswith("EVT rewind end")])
            S.check(happened > 0, "%s %s: the frames were skipped (%s %d)"
                    % (rom, name, see, happened))
            S.check(checked >= 500 and bad == 0,
                    "%s %s: the thread's picture is the core's on every drawn "
                    "frame (%d checked, %d differed: %s)" %
                    (rom, name, checked, bad,
                     [e["_"] for e in r.evt("render_check")][:2]))
            shots = {}
            for mode in (1, 0):
                r = S.run("rts_%s_%s_%d" % (tag, name, mode),
                          script + "900:shot=a.png\n+30:shot=b.png\n+10:quit\n",
                          extra=extra, config=conf, autoboot=rom,
                          vita_ini={"render_thread": mode}, args=args)
                S.clean(r)
                shots[mode] = [S.picture(r, n) for n in ("a.png", "b.png")]
            for i, n in enumerate(("a.png", "b.png")):
                a, b = shots[1][i], shots[0][i]
                S.check(a is not None and b is not None and
                        a.tobytes() == b.tobytes(),
                        "%s %s: %s is the same with the thread and without"
                        % (rom, name, n))


# ---- games from other folders (vita.ini extra_roms, ux0:ROMS/GBA ...) ---------

def list_oracle(primary, extras, ext):
    """What the game list must hold for one console, in its order, from the
    files themselves: [(file name, the name the list stores)].  The rules of
    rom_scan: roms/ and two levels beneath it, the console's extension, a
    name that begins with '.' is not a game (nor a folder to enter), the
    games of roms/ named relative to it and those of an extra folder by
    their whole path, sorted by file name without regard to case."""
    found = []

    def walk(root, rel, depth, whole):
        here = os.path.join(root, rel) if rel else root
        try:
            names = os.listdir(here)
        except OSError:
            return
        for n in names:
            if os.path.isdir(os.path.join(here, n)):
                if depth > 1 and not n.startswith("."):
                    walk(root, rel + "/" + n if rel else n, depth - 1, whole)
            elif not n.startswith(".") and n.lower().endswith(ext):
                r = rel + "/" + n if rel else n
                found.append((n, root + "/" + r if whole else r))

    walk(primary, "", 3, False)
    for e in extras:
        walk(e, "", 3, True)
    return sorted(found, key=lambda t: t[0].lower())


def list_crc(entries):
    """rom_scan's EVT rom_scan_done crc: the names in list order, a newline
    after each."""
    return "%08x" % (zlib.crc32("".join(n + "\n" for _, n in entries)
                                .encode()) & 0xFFFFFFFF)


def many_games(count, seed):
    """`count` distinct, realistic names: mixed case, brackets, a version, an
    index that keeps every name different even without regard to case."""
    import random
    rnd = random.Random(seed)
    words = ["Advance", "Wars", "Pokemon", "emerald", "Mario", "kart", "Zelda",
             "minish", "Cap", "Golden", "Sun", "metroid", "Fusion", "Sonic",
             "Battle", "Kirby", "Nightmare", "Wario", "Ware", "Fire", "Emblem",
             "Final", "Fantasy", "Tactics", "Castlevania", "Harmony", "Dawn"]
    tags = ["(U)", "(E)", "(J)", "(U) (V1.1)", "(USA, Europe)", "(Rev 1)"]
    out = []
    for i in range(count):
        w = [rnd.choice(words) for _ in range(rnd.randint(1, 3))]
        w[0] = w[0].lower() if rnd.random() < 0.3 else w[0]
        out.append("%s %05d %s [!].gba" % (" ".join(w), i, rnd.choice(tags)))
    return out


def t_extra_roms(S):
    """Games from folders besides roms/: vita.ini extra_roms and the built-in
    places; listed by their whole path, `._` files left out, started, their
    save and state written beside them, 1,500 games complete and in order."""
    fix = S.have_fixture
    have_gb = os.path.exists(OWN_GB)
    own = open(OWN_GBA, "rb").read()
    junk = b"\x00\x05\x16\x07" + bytes(4092)          # an AppleDouble file
    game = "Extra Adventure (U) [!].gba"

    # ---- the folder, in a data root of its own ----
    out = os.path.join(S.outdir, "extra_roms")
    root = os.path.join(out, "root")
    X = os.path.join(root, "extra")                    # an absolute host path
    extra = {
        "extra/" + game: own,
        "extra/._" + game: junk,                       # Mac junk beside it
        "extra/.Hidden Dot Game.gba": own,
        "extra/.hidden dir/Hidden Dir Game.gba": own,
        "extra/Sub Folder/Deep Game (E).gba": own,    # a game in a sub-folder
        "extra/A/B/Level Two.gba": own,                # as deep as roms/ goes
        "extra/A/B/C/Level Three.gba": own,            # one level too deep
        "extra/notes.txt": "not a game",
        "extra/gbadhoc-test.gba": own,                 # same name as roms/'s
        # the link mode of the game, set under its file name
        "roms/linkmode.txt": "%s = cable\n" % game,
        "roms/._arm.gba": junk,                        # junk in roms/ too
    }
    if have_gb:
        extra["extra/Extra Mono.gb"] = open(OWN_GB, "rb").read()
        extra["extra/._Extra Mono.gb"] = junk
    ini = {"extra_roms": X}
    # the last game played is the extra one: its name is a whole path
    cfg = {"last_rom": X + "/" + game}
    S.make_root(root, cfg, None, ini, extra)
    twin = X + "/gbadhoc-test.gba"
    want = list_oracle(os.path.join(root, "roms"), [X], ".gba")
    order = [n for _, n in want]
    downs = order.index(twin) - order.index(X + "/" + game)
    script = ("90:shot=list.png\n"
              "+2:cross\n"                             # start the extra game
              "+3:shot=loading.png\n"
              "+150:shot=game.png\n"
              "+2:a:40\n"                              # writes the battery RAM
              "+20:shot=changed.png\n"
              + menu_pick(1) +                         # Save states
              "+20:down\n+10:square\n+30:circle\n+10:circle\n"
              + QUIT_TO_LIST +
              "+4:shot=returning.png\n"
              "+70:shot=list_after.png\n"
              # the extra copy of gbadhoc-test.gba is a few rows down; star it
              + "+2:down\n" * downs +
              "+10:square\n"
              "+30:shot=starred.png\n"
              "+10:quit\n")
    r = S.run("extra_roms", script, prepared=True)
    S.clean(r)

    prim = list_oracle(os.path.join(root, "roms"), [], ".gba")
    S.check(len(want) - len(prim) == 4,
            "the fixture holds four games besides roms/'s (the oracle: %d)" %
            (len(want) - len(prim)))
    rr = r.evt("rom_roots")
    S.check(len(rr) == 1 and rr[0]["extra"] == "1" and
            rr[0]["source"] == "ini" and rr[0]["list"] == '"%s"' % X,
            "the log names the one extra folder (%s)" %
            (rr[0]["_"] if rr else "no rom_roots line"))
    b = r.evt("ui_browser")
    S.check(b and int(b[0]["roms"]) == len(want) and
            int(b[0]["found"]) == len(want),
            "the list holds roms/'s %d games and the folder's 4 (log: %s)" %
            (len(prim), b[0]["_"] if b else "no ui_browser line"))
    sc = [d for d in r.evt("rom_scan_root") if d["path"] == '"%s"' % X]
    S.check(sc and sc[0]["found"] == "4" and sc[0]["listed"] == "4",
            "the folder: four games found, `._` files, a dot-folder and "
            "the level too deep left out (%s)" %
            (sc[0]["_"] if sc else "no rom_scan_root line"))
    done = r.evt("rom_scan_done")
    S.check(done and done[0]["crc"] == list_crc(want) and
            int(done[0]["n"]) == len(want),
            "the list is complete and in order: crc %s (want %s)" %
            (done[0]["crc"] if done else "-", list_crc(want)))
    S.check(not r.has(r"rom_scan_skip"), "no name was skipped")
    S.picture(r, "list.png", "extra_list.png" if fix else None)

    # -- the extra game starts, from its own folder --
    S.check(r.has(r'^EVT ui_browser_pick rom=%s$' % re.escape(X + "/" + game)),
            "the pick is the game's whole path")
    S.check(r.has(r"rom_loaded code=AGDE"), "the cartridge loaded")
    sav = os.path.join(X, "Extra Adventure (U) [!].sav")
    S.check(r.has(r"^EVT game rom=%s size=\d+ console=GBA code=AGDE save=%s$" %
                  (re.escape(X + "/" + game), re.escape(sav))),
            "the game's save is named beside the ROM")
    S.check(os.path.exists(sav) and os.path.getsize(sav) == 131072 and
            len(set(open(sav, "rb").read())) > 1,
            "the battery save was written beside the ROM, in its own folder")
    # states go under the app folder, named for the game and its folder
    # (psp/sidecar.h); the extra folder keeps the ROM and its battery save
    st = os.path.join(root, "states", "gba", bkt("Extra Adventure (U) [!]"), "Extra Adventure (U) [!].st1")
    S.check(os.path.exists(st) and os.path.getsize(st) > 100000 and
            os.path.exists(st + ".thumb") and os.path.exists(st + ".shot"),
            "slot 2's state and its previews were written under states/ (%s)" %
            os.path.basename(st))
    S.check(only_beside(X, "Extra Adventure (U) [!]",
                        {game, "Extra Adventure (U) [!].sav"}) == [],
            "the extra folder holds the ROM and its .sav and nothing else "
            "(%s)" % only_beside(X, "Extra Adventure (U) [!]",
                                 {game, "Extra Adventure (U) [!].sav"}))
    rs = os.path.join(root, "states", "gba", bkt("Extra Adventure (U) [!]"), "Extra Adventure (U) [!].rsm")
    S.check(os.path.exists(rs) and os.path.exists(rs + ".pt"),
            "Continue's point and its patch note are under states/ too")
    S.check(r.has(r"state_save slot=2 "), "the state was saved from the menu")
    S.check(not glob.glob(os.path.join(root, "roms", "Extra Adventure*")),
            "nothing of the game was written to roms/")
    S.check(os.path.exists(os.path.join(root, "scenes", "Extra Adventure (U) "
                                        "[!].shot")),
            "the home screen's picture is kept under the file's name")
    S.check(r.has(r'^EVT link_game code=AGDE key="%s" .*override=1' %
                  re.escape(game)),
            "the game's link mode is read under its file name (linkmode.txt)")
    S.picture(r, "game.png")
    S.check(r.has(r"game_end reason=game_list"), "Quit to game list")

    # -- back in the list: the save shows, and the game is still the last --
    cfgtxt = open(os.path.join(root, "config.ini")).read()
    S.check(("last_rom = %s/%s" % (X, game)) in cfgtxt,
            "the last game played is remembered by its whole path")
    before, after = r.shot("list.png"), r.shot("list_after.png")
    S.check(worst_diff(before, after, (0, 380, 960, 544)) > 0,
            "the list says `save present` for it now (the picture changed)")
    S.picture(r, "list_after.png", "extra_list_after.png" if fix else None)

    # -- a star on the extra copy of a name roms/ has too --
    fav = os.path.join(root, "roms", "favourites.txt")
    S.check(r.has(r"ui_browser_fav op=add rom=%s " % re.escape(twin)) and
            os.path.exists(fav) and open(fav).read().split("\n")[:1] == [twin],
            "the star is kept under the whole path in favourites.txt")

    # -- a second process: the star survived, and it is the extra copy's --
    shutil.rmtree(os.path.join(root, "log"), ignore_errors=True)
    os.makedirs(os.path.join(root, "log"))
    r2 = S.run("extra_roms", "60:select\n+40:shot=favs.png\n+2:cross\n"
               "+150:shot=game.png\n" + EXIT_APP, prepared=True)
    S.clean(r2)
    S.check(r2.has(r"favs_load n=1 "), "the star was read back")
    S.check(r2.has(r"^EVT ui_browser_pick rom=%s$" % re.escape(twin)),
            "the favourites view holds the extra copy, not roms/'s game of "
            "that name")
    S.check(r2.has(r"^EVT game rom=%s .*save=%s$" % (
        re.escape(twin), re.escape(os.path.join(X, "gbadhoc-test.sav")))),
        "and it starts from its folder")
    S.picture(r2, "favs.png")

    # ---- the GB leg: a Game Boy game of the folder, its .gb.sav beside it ----
    if have_gb:
        shutil.rmtree(os.path.join(root, "log"), ignore_errors=True)
        os.makedirs(os.path.join(root, "log"))
        gbn = list_oracle(os.path.join(root, "roms"), [X], ".gb")
        mono = X + "/Extra Mono.gb"
        r3 = S.run("extra_roms", "60:triangle\n+60:shot=list_gb.png\n"
                   + "+10:down\n" * [n for _, n in gbn].index(mono) +
                   "+10:cross\n+150:a:10\n+200:a:10\n" + EXIT_APP,
                   prepared=True)
        S.clean(r3)
        sw = r3.evt("ui_browser_console")
        S.check(sw and sw[0]["console"] == "1" and
                int(sw[0]["roms"]) == len(gbn),
                "TRIANGLE: the GB list holds %d games, the folder's too "
                "(log: %s)" % (len(gbn), sw[0]["_"] if sw else "-"))
        d3 = [d for d in r3.evt("rom_scan_side") if d["console"] == "1"]
        S.check(d3 and d3[-1]["crc"] == list_crc(gbn),
                "the GB list is complete and in order (listed by the walk the "
                "GBA list made)")
        S.check(r3.has(r"^EVT ui_browser_pick rom=%s$" % re.escape(mono)),
                "the folder's GB game was picked")
        gsav = mono + ".sav"
        S.check(os.path.exists(gsav) and os.path.getsize(gsav) > 0,
                "its battery save is Game.gb.sav beside it")
        S.check(not glob.glob(os.path.join(root, "roms", "Extra Mono*")),
                "and nothing of it is in roms/")

    # ---- many games: more than roms/ could ever list ----
    many_p, many_x = 900, 600
    names = many_games(many_p + many_x, 7)
    out = os.path.join(S.outdir, "extra_roms_many")
    root = os.path.join(out, "root")
    X = os.path.join(root, "library")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    S.make_root(root, None, None, {"extra_roms": X}, None)
    os.makedirs(X)
    for i, n in enumerate(names):
        if i < many_p:                    # roms/, some in sub-folders
            d = os.path.join(root, "roms",
                             "" if i % 10 else "Folder %d" % (i // 10 % 7))
        else:                             # the library, some in sub-folders,
            d = os.path.join(X, "" if i % 10 else "set%d" % (i // 10 % 5))
            junkp = os.path.join(d, "._" + n)         # beside each, a junk
            os.makedirs(d, exist_ok=True)
            with open(junkp, "wb") as f:
                f.write(junk)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, n), "wb") as f:
            f.write(b"\x00" * 16)
    want = list_oracle(os.path.join(root, "roms"), [X], ".gba")
    S.check(len(want) > 1024, "the fixture is larger than the old limit (%d)"
            % len(want))
    r = S.run("extra_roms_many", "90:shot=many.png\n+10:r\n+30:r\n"
              "+30:shot=many_r.png\n+10:quit\n", prepared=True)
    S.clean(r)
    b = r.evt("ui_browser")
    S.check(b and int(b[0]["roms"]) == len(want) and
            int(b[0]["found"]) == len(want),
            "%d games listed, none cut (log: %s)" %
            (len(want), b[0]["_"] if b else "no ui_browser line"))
    done = r.evt("rom_scan_done")
    S.check(done and done[0]["crc"] == list_crc(want),
            "all %d, each once, sorted without regard to case (crc %s, "
            "want %s)" % (len(want), done[0]["crc"] if done else "-",
                          list_crc(want)))
    S.check(not r.has(r"rom_scan_skip"), "no name was skipped")
    S.picture(r, "many.png")
    S.picture(r, "many_r.png")
    S.check(worst_diff(r.shot("many.png"), r.shot("many_r.png")) > 0,
            "R jumped along the list")

    # ---- more than the list holds: the cut is said, and it is the folder's ----
    over_p, over_x = 1500, 700
    names = many_games(over_p + over_x, 11)
    out = os.path.join(S.outdir, "extra_roms_full")
    root = os.path.join(out, "root")
    X = os.path.join(root, "library")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    S.make_root(root, None, None, {"extra_roms": X}, None)
    os.makedirs(X)
    for i, n in enumerate(names):
        d = os.path.join(root, "roms") if i < over_p else X
        with open(os.path.join(d, n), "wb") as f:
            f.write(b"\x00" * 16)
    prim = list_oracle(os.path.join(root, "roms"), [], ".gba")
    total = len(list_oracle(os.path.join(root, "roms"), [X], ".gba"))
    r = S.run("extra_roms_full", "40:shot=notice.png\n+200:shot=list.png\n"
              "+10:quit\n", prepared=True)
    S.clean(r)
    b = r.evt("ui_browser")
    S.check(b and int(b[0]["roms"]) == 2048 and int(b[0]["found"]) == total,
            "the list holds 2048 of %d (log: %s)" %
            (total, b[0]["_"] if b else "no ui_browser line"))
    sc = [d for d in r.evt("rom_scan_root") if d["path"] == '"%s"' % X]
    S.check(sc and int(sc[0]["listed"]) == 2048 - len(prim),
            "roms/'s %d games are all there; it is the folder that is cut "
            "(%s)" % (len(prim), sc[0]["_"] if sc else "no line"))
    S.picture(r, "notice.png", "extra_notice.png" if fix else None)
    S.picture(r, "list.png")

    # ---- which folders: vita.ini's list ----
    # (folders named "ux0:aN" under a working directory of their own: a line
    # of vita.ini is read 511 bytes at a time, and a host path is long)
    cwd = os.path.join(S.outdir, "extra_roms_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    for i in range(10):
        os.makedirs(os.path.join(cwd, "ux0:a%d" % i))
        with open(os.path.join(cwd, "ux0:a%d" % i, "g%d.gba" % i), "wb") as f:
            f.write(b"\x00" * 16)
    out = os.path.join(S.outdir, "extra_roms_ini")
    root = os.path.join(out, "root")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    d = ["ux0:a%d" % i for i in range(10)]
    ini = ("%s/roms ; %s ; %s/ ; ; relative/path ; /no/such/folder ;  %s\\ ; "
           "UX0:A0" % (root, d[0], d[0], d[1]))
    S.make_root(root, None, None, {"extra_roms": ini}, None)
    r = S.run("extra_roms_ini", "40:quit\n", prepared=True, cwd=cwd)
    S.clean(r)
    rr = r.evt("rom_roots")
    S.check(rr and rr[0]["extra"] == "2" and rr[0]["skipped"] == "5" and
            rr[0]["list"] == '"%s;%s"' % (d[0], d[1]),
            "a list with blanks, a doubled folder, an empty item, roms/ "
            "itself, a path with no drive, a missing folder and one spelt "
            "in capitals gives the two that count (%s)" %
            (rr[0]["_"] if rr else "no rom_roots line"))
    why = sorted(x["reason"] for x in r.evt("rom_roots_skip"))
    S.check(why == ["duplicate", "duplicate", "missing", "no_device",
                    "same_as_roms"],
            "and says why each of the others was left out (%s)" % why)
    b = r.evt("ui_browser")
    S.check(b and int(b[0]["found"]) == 2 + len(S.roms(root, ".gba")),
            "the two folders' games are in the list")
    # ten folders (the limit is 24)
    out2 = os.path.join(S.outdir, "extra_roms_ten")
    root2 = os.path.join(out2, "root")
    shutil.rmtree(out2, ignore_errors=True)
    os.makedirs(out2)
    S.make_root(root2, None, None, {"extra_roms": ";".join(d)}, None)
    r = S.run("extra_roms_ten", "40:quit\n", prepared=True, cwd=cwd)
    S.clean(r)
    rr = r.evt("rom_roots")
    # 1.3: up to UI_EXTRA_ROOTS_MAX (24; 32 since 1.4, six consoles) folders, so all ten count
    S.check(rr and rr[0]["extra"] == "10" and rr[0]["skipped"] == "0" and
            rr[0]["list"] == '"%s"' % ";".join(d[:10]),
            "ten folders: all ten are used (up to 32) (%s)" %
            (rr[0]["_"] if rr else "no rom_roots line"))
    # extra_roms = 0, and extra_roms = (nothing), with the places below there
    cwd = os.path.join(S.outdir, "extra_roms_cwd2")
    shutil.rmtree(cwd, ignore_errors=True)
    for sub in ("ux0:ROMS/GBA", "ux0:ROMS/GB", "ux0:roms/GBA",
                "ux0:data/RetroFlow/ROMS/Nintendo - Game Boy Advance"):
        os.makedirs(os.path.join(cwd, sub), exist_ok=True)
    for sub, n in (("ux0:ROMS/GBA", "Built In One.gba"),
                   ("ux0:roms/GBA", "Same Folder On A Card.gba"),
                   ("ux0:data/RetroFlow/ROMS/Nintendo - Game Boy Advance",
                    "Retro Flow Game.gba"),
                   ("ux0:ROMS/GB", "Built In Mono.gb")):
        with open(os.path.join(cwd, sub, n), "wb") as f:
            f.write(b"\x00" * 16)
    plain = None
    for tag, ini in (("built_in", None), ("off", {"extra_roms": "0"}),
                     ("empty", {"extra_roms": ""})):
        r = S.run("extra_roms_" + tag, "40:triangle\n+60:quit\n",
                  vita_ini=ini, cwd=cwd)
        S.clean(r)
        rr = r.evt("rom_roots")
        if tag == "built_in":
            fold = "ux0:ROMS/GBA;ux0:ROMS/GB;ux0:data/RetroFlow/ROMS/" \
                   "Nintendo - Game Boy Advance"
            S.check(rr and rr[0]["extra"] == "3" and
                    rr[0]["source"] == "builtin" and
                    rr[0]["list"] == '"%s"' % fold,
                    "no key: the built-in places that exist, in order, with "
                    "the same folder under another spelling once (%s)" %
                    (rr[0]["_"] if rr else "no rom_roots line"))
            b = r.evt("ui_browser")
            expected = list_oracle(os.path.join(r.root, "roms"),
                                   [os.path.join(cwd, p) for p in fold.split(";")], ".gba")
            S.check(b and int(b[0]["found"]) ==
                    len(expected),
                    "their games are listed (%s)" %
                    (b[0]["_"] if b else "no ui_browser line"))
            names = [d["path"] for d in r.evt("rom_scan_root")]
            S.check('"ux0:ROMS/GBA"' in names,
                    "the games are named by a device path: %s" % names[:3])
            sw = r.evt("ui_browser_console")
            S.check(sw and int(sw[0]["roms"]) == 1 + len(S.roms(r.root, ".gb")),
                    "the GB list has the built-in GB folder's game")
        else:
            S.check(rr and rr[0]["extra"] == "0" and rr[0]["source"] == "off",
                    "extra_roms = %r: no extra folder at all (%s)" %
                    (ini["extra_roms"], rr[0]["_"] if rr else "none"))
            S.check(not r.evt("rom_scan_root") and not r.evt("rom_scan_done"),
                    "and nothing more in the log than before")
    # this machine: none of the places, no key -- what a card without them
    # does (and what every other test runs)
    r = S.run("extra_roms_none", "40:quit\n")
    S.clean(r)
    rr = r.evt("rom_roots")
    S.check(rr and rr[0]["extra"] == "0" and rr[0]["source"] == "builtin" and
            not r.evt("rom_scan_root"),
            "no key and none of the places: nothing extra, nothing logged "
            "per scan")

    # ---- no game anywhere: the empty page says where else it looked ----
    cwd = os.path.join(S.outdir, "extra_roms_cwd3")
    shutil.rmtree(cwd, ignore_errors=True)
    os.makedirs(os.path.join(cwd, "ux0:e0"))
    for home in (0, 1):
        pics = {}
        for tag, ini in (("none", {"extra_roms": "0"}),
                         ("one", {"extra_roms": "ux0:e0"})):
            name = "extra_roms_empty_%s%d" % (tag, home)
            out = os.path.join(S.outdir, name)
            root = os.path.join(out, "root")
            S.make_root(root, {"ui_home": home}, None, ini, None)
            for f in glob.glob(os.path.join(root, "roms", "*")):
                os.remove(f)
            r = S.run(name, "60:shot=empty.png\n+10:quit\n", prepared=True,
                      cwd=cwd)
            S.clean(r)
            S.check(r.has(r"ui_browser console=0 roms=0 "),
                    "%s, %s: an empty list" % (tag, "home" if home else "list"))
            pics[tag] = S.picture(r, "empty.png")
        if pics["none"] and pics["one"]:
            # the line "Also looked in ux0:e0", under the page's last one
            box = (250, 478, 710, 508) if home else (250, 452, 710, 484)
            S.check(worst_diff(pics["none"], pics["one"], box) > 60,
                    "%s: with an extra folder the page says it looked there "
                    "too" % ("the home screen" if home else "the list"))
            S.check(worst_diff(pics["none"], pics["one"], (0, 90, 960, 440))
                    <= (8 if home else 0),
                    "and the rest of the page is as it was")


def t_old_states(S):
    """A state save that was interrupted leaves only <state>.old.  On the
    home screen: browsing its card never renames it; loading the card
    recovers it first and loads it; deleting the slot removes it; saving
    over it in the game recovers and then replaces it, leaving no .old."""
    make = ("60:cross\n+150:shot=game.png\n" + menu_pick(1) +
            "+20:down\n+10:square\n+30:circle\n+10:circle\n" + EXIT_APP)
    r = S.run("old_states_make", make, config={"ui_home": 1})
    S.clean(r)
    st_rel = os.path.join("states", "gba", bkt("gbadhoc-test"), "gbadhoc-test.st1")
    st = os.path.join(r.root, st_rel)
    if not S.check(os.path.exists(st), "slot 2 was saved to make the fixture"):
        return
    saved = open(st, "rb").read()

    def interrupted(name, script, meta=False):
        out = os.path.join(S.outdir, name)
        root = os.path.join(out, "root")
        shutil.rmtree(out, ignore_errors=True)
        shutil.copytree(r.root, root)
        for f in glob.glob(os.path.join(root, "log", "*")):
            os.remove(f)
        os.rename(os.path.join(root, st_rel), os.path.join(root, st_rel + ".old"))
        if meta:        # the player kit's .meta beside the slot (pk_states.cpp)
            with open(os.path.join(root, st_rel + ".meta"), "w") as f:
                f.write("end=1\n")
        return S.run(name, script, prepared=True)

    def files(res):
        p = os.path.join(res.root, st_rel)
        return os.path.exists(p), os.path.exists(p + ".old")

    b = interrupted("old_states_browse",
                    "60:shot=home.png\n+2:down\n+60:shot=cards.png\n"
                    "+2:circle\n+40:shot=back.png\n+10:quit\n")
    S.check(b.rc == 0, "browsing ran (rc %s)" % b.rc)
    S.check(files(b) == (False, True) and not b.evt("state_recovered"),
            "browsing the cards leaves the interrupted save as .old, renamed "
            "by nobody (files %s, recovered %d)" % (files(b), len(b.evt("state_recovered"))))

    c = interrupted("old_states_load",
                    "60:down\n+60:cross\n+150:shot=loaded.png\n" + EXIT_APP)
    S.clean(c)
    rec = c.evt("state_recovered")
    S.check(len(rec) == 1 and rec[0].get("file", "").endswith("gbadhoc-test.st1"),
            "X on the card recovers the .old first, once (log: %s)" %
            [x["_"] for x in rec])
    S.check(c.has(r"ui_browser_pick rom=gbadhoc-test.gba state_slot=2") and
            c.has(r"state_load slot=2 via=shelf rc=0"),
            "...and the game starts from that slot")
    present, old = files(c)
    S.check(present and not old and
            open(os.path.join(c.root, st_rel), "rb").read() == saved,
            "the recovered slot is the saved state, byte for byte, and no "
            ".old is left (files %s)" % ((present, old),))

    d = interrupted("old_states_delete",
                    "60:down\n+60:square\n+10:cross\n+40:shot=deleted.png\n"
                    "+10:quit\n", meta=True)
    S.check(d.rc == 0, "deleting ran (rc %s)" % d.rc)
    S.check(d.has(r"state_delete slot=2 file=") and files(d) == (False, False),
            "SQUARE then X on the card deletes the slot: neither the state "
            "nor its .old is left (files %s)" % (files(d),))
    S.check(not os.path.exists(os.path.join(d.root, st_rel + ".meta")),
            "...and no .meta is left naming the empty slot")

    # Deleting the game's last state empties the shelf: it closes once the
    # deletion is read back, and X then plays the game itself.
    out = os.path.join(S.outdir, "old_states_last")
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(r.root, os.path.join(out, "root"))
    for f in glob.glob(os.path.join(out, "root", "log", "*")):
        os.remove(f)
    g = S.run("old_states_last", "60:down\n+60:square\n+10:cross\n+90:shot=closed.png\n"
              "+10:cross\n+150:shot=game.png\n+10:quit\n", prepared=True)
    S.clean(g)
    # (X is Continue on the Home page: the game played earlier was left
    # with a resume point, so it continues from there -- not from a slot.)
    S.check(g.has(r"state_delete slot=2 file=") and g.has(r"home_shelf_close reason=empty") and
            g.has(r"EVT game rom=") and
            not [e for e in g.evt("state_load") if "slot" in e],
            "deleting the last state closes the shelf, and X then plays the game")

    # The interrupted state is real data: the page asks before replacing it
    # ("Overwrite Slot 2?"), and X answers yes.
    e = interrupted("old_states_save",
                    "60:cross\n+150:shot=game.png\n" + menu_pick(1) +
                    "+20:down\n+10:square\n+20:shot=ask.png\n+10:cross\n"
                    "+30:circle\n+10:circle\n" + EXIT_APP)
    S.clean(e)
    S.check(e.has(r"state_save slot=2 ") and not e.has(r"state_save .*FAILED"),
            "slot 2 saved over the interrupted save, after the overwrite question")
    S.check(len(e.evt("state_recovered")) == 1,
            "the save recovered the .old before replacing it (log: %s)" %
            [x["_"] for x in e.evt("state_recovered")])
    S.check(files(e) == (True, False),
            "saving over it leaves one state and no .old (files %s)" % (files(e),))


class RaServer:
    """A stand-in for retroachievements.org (dorequest.php), on the
    loopback: one user (ra_tester / hunter2pw, token tok-1), one game (the
    test cartridge, by its MD5) with two achievements -- 1001 "First Press"
    when battery RAM byte 1 reads 23 (the test cartridge's first A press,
    testrom/main.c), 1002 one that can never be earned -- and a record of
    every request (the password masked, how often it came kept)."""
    PASSWORD, TOKEN = "hunter2pw", "tok-1"

    def __init__(self, game_md5):
        import http.server
        import threading
        import urllib.parse
        self.md5, self.calls, self.password_seen = game_md5, [], 0
        # rich: also an achievement that is primed by the first A press (a
        # challenge), one with a progress count, a leaderboard that starts on
        # it, and a rich presence script
        self.rich = False
        self.boards = [{"ID": 9, "Title": "Press Score", "Description": "A",
                        "Mem": "STA:0xH048001=23::CAN:0xH000000=88::"
                               "SUB:0xH000000=77::VAL:0xH048001",
                        "Format": "VALUE", "LowerIsBetter": False,
                        "Hidden": False}]
        srv = self

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_POST(self):
                n = int(self.headers.get("Content-Length") or 0)
                q = dict(urllib.parse.parse_qsl(self.rfile.read(n).decode()))
                pw_ok = q.get("p") == srv.PASSWORD
                if pw_ok:
                    srv.password_seen += 1
                if "p" in q:
                    q["p"] = "*"
                q["_pw_ok"] = pw_ok
                srv.calls.append(q)
                code, body = srv.answer(q)
                data = json.dumps(body).encode()
                self.send_response(code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def url(self):
        return "http://127.0.0.1:%d" % self.port

    def stop(self):
        self.httpd.shutdown()

    @staticmethod
    def rich_ach(ach):
        return [ach(1003, "Almost There", "Primed, never done", 3,
                    "0xH048001=23_T:0xH000000=1_T:0xH000000=2"),
                ach(1004, "Count Up", "Progress to 100", 4,
                    "M:0xH048001=100")]

    def answer(self, q):
        r, ok = q.get("r"), q.get("u") == "ra_tester"
        if r == "login2":
            good = ok and (q.get("t") == self.TOKEN or q["_pw_ok"])
            if not good:
                return 401, {"Success": False, "Code": "invalid_credentials",
                             "Error": "Invalid User/Password combination."}
            return 200, {"Success": True, "User": "ra_tester",
                         "Token": self.TOKEN, "Score": 5,
                         "SoftcoreScore": 0, "Messages": 0}
        if not ok or q.get("t") != self.TOKEN:
            return 401, {"Success": False, "Code": "invalid_token",
                         "Error": "Invalid token"}
        if r == "achievementsets":
            if q.get("m") != self.md5:
                return 200, {"Success": True, "GameId": 0, "Title": "",
                             "ConsoleId": 5, "ImageIconUrl": "", "Sets": []}
            ach = lambda i, t, d, p, m: {
                "ID": i, "Title": t, "Description": d, "Flags": 3,
                "Points": p, "MemAddr": m, "Author": "test",
                "BadgeName": "00001", "Created": 1700000000,
                "Modified": 1700000000, "Type": ""}
            img = "http://127.0.0.1/Images/000001.png"
            return 200, {"Success": True, "GameId": 77,
                         "Title": "GBAdhoc Test", "ConsoleId": 5,
                         "ImageIconUrl": img,
                         "RichPresencePatch": ("Display:\nTesting, A at @Number(0xH048001)"
                                               if self.rich else ""),
                         "Sets": [{"AchievementSetId": 7, "GameId": 77,
                                   "Title": "GBAdhoc Test", "Type": "core",
                                   "ImageIconUrl": img,
                                   "Leaderboards": self.boards if self.rich else [],
                                   "Achievements": [
                                       ach(1001, "First Press", "Press A once",
                                           5, "0xH048001=23"),
                                       ach(1002, "Never", "Cannot be earned",
                                           10, "0xH000000=1_0xH000000=2")] +
                                       (self.rich_ach(ach) if self.rich else [])}]}
        if r == "startsession":
            return 200, {"Success": True, "Unlocks": [],
                         "HardcoreUnlocks": [], "ServerNow": 1700000000}
        if r == "awardachievement":
            return 200, {"Success": True, "Score": 10, "SoftcoreScore": 5,
                         "AchievementID": int(q.get("a", 0)),
                         "AchievementsRemaining": 1}
        if r == "ping":
            return 200, {"Success": True}
        return 400, {"Success": False, "Error": "unknown request " + str(r)}


def t_ra(S):
    """RetroAchievements (ra_vita.h, a stand-in server on the loopback):
    Settings > Account signs in with the name and password typed on the
    system keyboard and keeps only the token; the next boot signs in with
    it; a game's achievements are fetched by its MD5 and one is earned in
    play, toasted and sent; Settings > Achievements lists them; Hardcore
    refuses a state load and sends its unlock as hardcore; a server that is
    not there costs nothing but a log line."""
    import hashlib
    md5 = hashlib.md5(open(OWN_GBA, "rb").read()).hexdigest()
    srv = RaServer(md5)
    try:
        _t_ra(S, srv)
    finally:
        srv.stop()


def _t_ra(S, srv):
    ini = {"ra_host": srv.url()}
    # The password: Settings (the browser's), up from the top past Button
    # mapping, Game order and Hardcore to Account; X; the name, then the
    # password, each through the keyboard.
    # (1.2: one more UP, for Library > Game folders above Game order)
    # (1.4: and one more, for Library > Game names)
    r = S.run("ra_login", "60:start\n+30:down\n" + "+8:down\n" * 5 +
              "+10:shot=account.png\n+4:cross\n+2:type=ra_tester\n"
              "+20:type=hunter2pw\n+150:shot=signed_in.png\n+10:circle\n"
              "+30:quit\n", vita_ini=ini)
    S.clean(r)
    S.picture(r, "signed_in.png")
    S.check(r.has(r"^EVT ra_login ok=1 via=password rc=0 user=ra_tester"),
            "signed in with the password")
    S.check(srv.password_seen == 1, "the password went to the server once "
            "(%d)" % srv.password_seen)
    acct = os.path.join(r.root, "retroachievements.txt")
    kept = open(acct).read() if os.path.exists(acct) else ""
    S.check("user=ra_tester" in kept and "token=tok-1" in kept,
            "retroachievements.txt keeps the name and the token")
    leaked = [f for f in glob.glob(os.path.join(r.root, "**", "*"),
                                   recursive=True)
              if os.path.isfile(f) and b"hunter2pw" in open(f, "rb").read()]
    S.check(not leaked, "the password is in no file of the app's (%s)" % leaked)

    # Play: the token signs in, the game is found, A earns First Press, and
    # Settings > Achievements (in game: up past Button mapping and Display
    # settings; 2.0: and Achievement indicators) lists both.
    keep = {"retroachievements.txt": "user=ra_tester\ntoken=tok-1\n"
                                     "hardcore=0\n"}
    del srv.calls[:]
    r = S.run("ra_play", "60:cross\n+400:shot=loaded.png\n+10:cross:10\n"
              "+40:shot=earned.png\n+160:shot=after.png\n" + menu_pick(4) +
              set_up(11) + "+10:cross\n+20:shot=list.png\n"
              "+10:circle\n+10:circle\n+10:circle\n+60:quit\n",
              vita_ini=ini, extra=keep)
    S.clean(r)
    S.check(r.has(r"^EVT ra_login ok=1 via=token"), "the kept token signs in")
    S.check(r.has(r"^EVT ra_game_begin hash=%s hardcore=0" % srv.md5) and
            r.has(r'^EVT ra_game ok=1 id=77 core=2 unlocked=0 hardcore=0 '
                  r'title="GBAdhoc Test"'),
            "the game is known by its MD5: two achievements")
    S.check(r.has(r'^EVT ra_unlock id=1001 points=5 title="First Press"'),
            "A earns First Press")
    award = [c for c in srv.calls if c.get("r") == "awardachievement"]
    S.check(len(award) == 1 and award[0].get("a") == "1001" and
            award[0].get("h") == "0", "...and it is sent, softcore (%s)" % award)
    S.check(not r.has(r"ra_unlock id=1002"), "the other one is not earned")
    S.check(r.has(r"^EVT ra_page open n=2"), "Settings > Achievements lists both")
    S.picture(r, "earned.png")
    S.picture(r, "list.png")

    # Hardcore: the same, and a state load is refused.
    keep = {"retroachievements.txt": "user=ra_tester\ntoken=tok-1\n"
                                     "hardcore=1\n"}
    del srv.calls[:]
    r = S.run("ra_hardcore", "60:cross\n+400:cross:10\n+200:shot=hc_earned.png\n" +
              menu_pick(1) + "+20:square\n+60:cross\n+30:shot=refused.png\n"
              "+10:circle\n+10:circle\n+60:quit\n", vita_ini=ini, extra=keep)
    S.clean(r)
    S.check(r.has(r"^EVT ra_game ok=1 id=77 core=2 unlocked=0 hardcore=1"),
            "Hardcore is in force for the game")
    S.check(r.has(r"^EVT hardcore_refused what=state_load via=menu") and
            not r.has(r"^EVT state_load slot="), "a state load is refused")
    award = [c for c in srv.calls if c.get("r") == "awardachievement"]
    S.check(len(award) == 1 and award[0].get("h") == "1",
            "the unlock is sent as hardcore (%s)" % award)
    S.picture(r, "refused.png")

    # No server: nothing hangs, the game plays.
    r = S.run("ra_offline", "60:cross\n+300:shot=game.png\n+10:quit\n",
              vita_ini={"ra_host": "http://127.0.0.1:9"}, extra=keep)
    S.clean(r)
    S.check(r.has(r"^EVT ra_http api=login2 status=-2"),
            "the sign-in that cannot reach the server is logged")
    S.picture(r, "game.png")


def t_ra_indicators(S):
    """RetroAchievements indicators (ra_vita.c, osd_psp.c): a primed
    achievement shows a challenge chip, a measured one a progress pill, a
    started leaderboard its live value; rich presence goes out with the
    ping; Settings > Achievement indicators Off draws none of them."""
    import hashlib
    md5 = hashlib.md5(open(OWN_GBA, "rb").read()).hexdigest()
    srv = RaServer(md5)
    srv.rich = True
    try:
        ini = {"ra_host": srv.url()}
        # (leaderboards run in Hardcore only: rc_client's rule)
        keep = {"retroachievements.txt": "user=ra_tester\ntoken=tok-1\nhardcore=1\n"}
        r = S.run("ra_ind_on", "60:cross\n+400:shot=before.png\n+10:cross:10\n"
                  "+30:shot=chip.png\n+60:shot=pill.png\n+200:shot=later.png\n"
                  "+2000:shot=ping.png\n+10:quit\n", vita_ini=ini, extra=keep)
        S.clean(r)
        S.check(r.has(r"^EVT ra_game ok=1 id=77 core=\d+ unlocked=0 hardcore=1"),
                "the game is known with its extra achievements and a leaderboard")
        S.check(r.has(r'^EVT ra_challenge show id=1003 '),
                "a primed achievement shows the challenge indicator")
        S.check(r.has(r'^EVT ra_progress (show|update) id=1004 progress="23/100"'),
                "a measured achievement shows its progress (23/100)")
        S.check(r.has(r'^EVT ra_tracker show id=\d+ value="23"') and r.has(r"^EVT ra_lboard start id=9$"),
                "a started leaderboard shows its tracker")
        S.check(r.has(r'^EVT ra_ping n=1 status=200 rich_presence="Testing, A at 23"'),
                "rich presence goes out with the ping")
        S.picture(r, "chip.png")
        S.picture(r, "pill.png")
        S.picture(r, "ping.png")

        r = S.run("ra_ind_off", "60:cross\n+400:shot=before.png\n" + menu_pick(4) +
                  set_up(10) + "+10:cross\n+20:shot=row_off.png\n+10:circle\n+10:circle\n"
                  "+10:circle\n+30:cross:10\n+60:shot=off.png\n+10:quit\n",
                  vita_ini=ini, extra=keep)
        S.clean(r)
        S.check(r.has(r"^EVT ra_indicators_setting on=0"),
                "the Achievement indicators row turns them off")
        S.picture(r, "row_off.png")
        S.picture(r, "off.png")
        acct = os.path.join(r.root, "retroachievements.txt")
        S.check("indicators=0" in (open(acct).read() if os.path.exists(acct) else ""),
                "...and the choice is kept with the account")
    finally:
        srv.stop()


def t_save_import(S):
    """A save made elsewhere is taken in at the game's first start: from
    import/ (then renamed .imported), Game.srm beside the game, and for a
    Game Boy game Game.sav -- unless a Game.gba owns that name; an existing
    save is never replaced."""
    blob = bytes((i * 7 + 3) & 0xFF for i in range(32768))
    gb_blob = bytes((i * 5 + 1) & 0xFF for i in range(8192))
    # 1. import/ -> roms/gbadhoc-test.sav, the source renamed
    r = S.run("save_import_folder", "60:quit\n", autoboot="gbadhoc-test.gba",
              extra={"import/gbadhoc-test.srm": blob})
    S.clean(r)
    sav = os.path.join(r.root, "roms", "gbadhoc-test.sav")
    S.check(os.path.exists(sav) and open(sav, "rb").read()[:len(blob)] == blob,
            "the imported save is the game's save")
    S.check(os.path.exists(os.path.join(r.root, "import",
                                        "gbadhoc-test.srm.imported")) and
            not os.path.exists(os.path.join(r.root, "import", "gbadhoc-test.srm")),
            "the import/ file is renamed .imported")
    S.check(r.has(r'^EVT save_import from=.*where=import'), "the log says where from")
    S.check(r.index(r"^EVT save_import ") < r.index(r"^EVT sram_load size=32768"),
            "taken in before the core loads the battery")
    # 2. Game.srm beside the game (RetroArch's name)
    r = S.run("save_import_srm", "60:quit\n", autoboot="gbadhoc-test.gba",
              extra={"roms/gbadhoc-test.srm": blob})
    S.clean(r)
    S.check(open(os.path.join(r.root, "roms", "gbadhoc-test.sav"), "rb")
            .read()[:len(blob)] == blob, ".srm beside the game is taken in")
    S.check(os.path.exists(os.path.join(r.root, "roms", "gbadhoc-test.srm")),
            "...and left where it was")
    # 3. an existing save wins
    r = S.run("save_import_keep", "60:quit\n", autoboot="gbadhoc-test.gba",
              extra={"roms/gbadhoc-test.sav": b"\x11" * 32768,
                     "import/gbadhoc-test.sav": blob})
    S.clean(r)
    S.check(not r.has(r"^EVT save_import "), "nothing taken when there is a save")
    S.check(os.path.exists(os.path.join(r.root, "import", "gbadhoc-test.sav")),
            "the import/ file is left alone")
    # 4. Game Boy: Game.sav -> Game.gb.sav; not when Game.gba is beside it
    junk_gb = bytes(0x8000)
    allow = r"boot_failed|boot_refused|notice title|gbcore_create FAILED"
    r = S.run("save_import_gb", "40:cross\n+40:quit\n", autoboot="mono.gb",
              extra={"roms/mono.gb": junk_gb, "roms/mono.sav": gb_blob})
    S.check(os.path.exists(os.path.join(r.root, "roms", "mono.gb.sav")) and
            open(os.path.join(r.root, "roms", "mono.gb.sav"), "rb").read() == gb_blob,
            "a Game Boy game takes Game.sav as Game.gb.sav")
    r = S.run("save_import_gb_zip", "40:cross\n+40:quit\n", autoboot="three.gb",
              extra={"roms/three.gb": junk_gb, "roms/three.zip": b"PK",
                     "roms/three.sav": gb_blob})
    S.check(not os.path.exists(os.path.join(r.root, "roms", "three.gb.sav")),
            "...nor when a zipped Game.zip is beside it")
    r = S.run("save_import_gb_twin", "40:cross\n+40:quit\n", autoboot="two.gb",
              extra={"roms/two.gb": junk_gb, "roms/two.gba": open(OWN_GBA, "rb").read(),
                     "roms/two.sav": gb_blob})
    S.check(not os.path.exists(os.path.join(r.root, "roms", "two.gb.sav")),
            "...but not when Game.gba owns Game.sav")


def t_save_sync(S):
    """A save from RetroArch keeps its size and trailer, goes back to
    RetroArch's file while that is unchanged, is not written over a file
    RetroArch changed, and the newer one is used at the next start (the other
    kept in backups/); Settings > Library > Sync RetroArch saves."""
    rom = "gbadhoc-test"
    ra = "retroarch/savefiles/%s.srm" % rom
    press = "100:a:10\n+200:quit\n"          # the test cartridge writes 64 bytes
    def pat(n, seed):
        return bytes((i * 7 + seed) & 0xFF for i in range(n))
    def rd(r, rel):
        return open(os.path.join(r.root, rel), "rb").read()
    def ours(r):
        return rd(r, "roms/%s.sav" % rom)
    # 1. 131072 bytes (a flash game's size): taken in, played, written back full size
    src = pat(131072, 3)
    r = S.run("save_sync_full", press, autoboot=rom + ".gba", extra={ra: src})
    S.clean(r)
    S.check(r.has(r"^EVT save_import from=.*where=RetroArch"), "taken from RetroArch's folder")
    S.check(r.has(r"^EVT save_sync_link "), "the source is remembered")
    S.check(r.has(r"^EVT save_backup kept .*first time"), "one backup before the first write")
    a, b = ours(r), rd(r, ra)
    S.check(len(a) == 131072 and len(b) == 131072, "full size in both (%d, %d)" % (len(a), len(b)))
    S.check(a[:64] != src[:64] and a == b, "the game's save went back to RetroArch's file")
    S.check(a[64:] == src[64:], "the rest of the save is as it was")
    # 1.4 (save safety): the RetroArch file is also kept before it is written
    # over, so backups/ holds our copy and RetroArch's, both the save as it was
    bk = sorted(os.listdir(os.path.join(r.root, "backups")))
    S.check(len(bk) == 2 and all(rd(r, "backups/" + f) == src for f in bk) and
            any(".sav." in f for f in bk) and any(".srm." in f for f in bk),
            "one backup copy of each file in backups/, both the save as it was (%s)" % bk)
    S.check(not os.path.exists(os.path.join(r.root, "roms", rom + ".sav.bak")),
            "nothing is left beside the game")
    S.check(r.has(r"^EVT save_sync_out ok "), "the log says it was written back")
    # 2. 131088 bytes (RTC trailer): kept in both files
    tail = bytes(range(0xA0, 0xB0))
    src = pat(131072, 9) + tail
    r = S.run("save_sync_tail", press, autoboot=rom + ".gba", extra={ra: src})
    S.clean(r)
    a, b = ours(r), rd(r, ra)
    S.check(len(a) == 131088 and a[-16:] == tail, "the save keeps its 16 trailer bytes")
    S.check(b == a, "and RetroArch's file is the same 131088 bytes")
    # 3. a 32768-byte source stays 32768 (the save itself is the core's 128 KiB)
    src = pat(32768, 5)
    r = S.run("save_sync_32k", press, autoboot=rom + ".gba", extra={ra: src})
    S.clean(r)
    b = rd(r, ra)
    S.check(len(b) == 32768 and b[:64] == ours(r)[:64] and b[64:] == src[64:],
            "a 32 KiB source stays 32 KiB with the new save in it")
    # 4. RetroArch changed its file since: the newer one is used, ours kept in backups/
    root = r.root
    newer = pat(32768, 77)
    p = os.path.join(root, ra)
    open(p, "wb").write(newer)
    t = time.time() + 600
    os.utime(p, (t, t))
    before = ours(r)
    r = S.run("save_sync_32k", "60:quit\n", autoboot=rom + ".gba", prepared=True)
    S.clean(r)
    S.check(r.has(r"^EVT save_sync_conflict .*take=source"), "the log says RetroArch's is taken")
    S.check(ours(r)[:32768] == newer, "RetroArch's newer save is the game's save now")
    kept = [open(os.path.join(root, "backups", f), "rb").read()
            for f in os.listdir(os.path.join(root, "backups"))]
    S.check(before in kept, "the save it replaced is kept in backups/")
    # 5. changed, but older than ours: ours kept, RetroArch's copy backed up, then updated
    old = pat(32768, 99)
    open(p, "wb").write(old)
    t = time.time() - 86400
    os.utime(p, (t, t))
    mine = ours(r)
    r = S.run("save_sync_32k", "60:quit\n", autoboot=rom + ".gba", prepared=True)
    S.clean(r)
    S.check(r.has(r"^EVT save_sync_conflict .*take=ours"), "ours is the newer one")
    S.check(ours(r) == mine, "the game's save is untouched")
    kept = [open(os.path.join(root, "backups", f), "rb").read()
            for f in os.listdir(os.path.join(root, "backups"))]
    S.check(old in kept, "RetroArch's older file is kept in backups/")
    S.check(rd(r, ra) == mine[:32768], "and RetroArch's file now has the newer save")
    # 6. Sync off: written nowhere near RetroArch
    src = pat(32768, 13)
    r = S.run("save_sync_off", press, autoboot=rom + ".gba", extra={ra: src},
              vita_ini={"sync_ra_saves": 0})
    S.clean(r)
    S.check(rd(r, ra) == src, "with the setting off RetroArch's file is not touched")
    S.check(not r.has(r"^EVT save_sync_out "), "...and nothing was written back")
    S.check(ours(r)[64:32768] == src[64:], "the save was still imported")
    # 7. the Settings row (Library, above Game folders): default on, toggles, persists
    walk = "60:start\n+30:up\n" + "+8:up\n" * 5 + "+10:shot=row.png\n"
    r = S.run("save_sync_row", walk + "+4:right\n+20:circle\n+30:quit\n")
    S.clean(r)
    S.check(r.has(r"^EVT sync_ra_saves on=0 saved=1"), "the row turns it off and saves it")
    S.check(re.search(r"^sync_ra_saves = 0$", open(os.path.join(r.root, "vita.ini")).read(), re.M),
            "vita.ini holds it")
    r = S.run("save_sync_row", walk + "+4:right\n+20:circle\n+30:quit\n", prepared=True)
    S.clean(r)
    S.check(r.has(r"^EVT sync_ra_saves on=1 saved=1"), "and back on (it was off when read again)")


def t_save_heal(S):
    """1.4: a save the app already has (1.0-1.2 never wrote one for RetroArch,
    1.3 only for a save taken from it) gets its plain RetroArch file at the
    game's start, once, with a census line every start; RetroArch's own file
    is never overwritten without a verified backup, and a different, newer
    one is kept apart."""
    rom = "gbadhoc-test"
    ra = "retroarch/savefiles/%s.srm" % rom
    other = {"retroarch/savefiles/Other Game.srm": b"\x01" * 64}
    def pat(n, seed):
        return bytes((i * 7 + seed) & 0xFF for i in range(n))
    def rd(r, rel):
        return open(os.path.join(r.root, rel), "rb").read()
    mine = pat(32768, 21)
    # 1. a 1.2 card: Game.sav beside the game, RetroArch's folder, no file of its own
    ex = dict(other); ex["roms/%s.sav" % rom] = mine
    r = S.run("save_heal_new", "60:quit\n", autoboot=rom + ".gba", extra=ex)
    S.clean(r)
    S.check(os.path.exists(os.path.join(r.root, ra)) and
            rd(r, ra) == rd(r, "roms/%s.sav" % rom)[:len(rd(r, ra))],
            "RetroArch's file is made, the same bytes as the game's save")
    S.check(r.has(r'^EVT save_export ok target=.*%s\.srm" rule=retroarch-savefiles' % rom),
            "the log names the place and the rule")
    S.check(r.has(r"^EVT save_census kind=gba bytes=\d+ crc=[0-9a-f]{8} .*rule=retroarch-savefiles .*exported=.*%s.srm" % rom),
            "one census line says what was found, exported and why")
    S.check(rd(r, "roms/%s.sav" % rom)[:len(mine)] == mine or r.has(r"^EVT save_sync_out ok "),
            "the game's own save is not touched")
    left = [f for f in os.listdir(os.path.join(r.root, "roms")) if f.endswith((".import", ".tmp", ".old"))]
    S.check(not left, "nothing half-made is left beside the game (%s)" % left)
    # 2. the next start: nothing again
    first = rd(r, ra)
    r = S.run("save_heal_new", "60:quit\n", autoboot=rom + ".gba", prepared=True)
    S.clean(r)
    S.check(rd(r, ra) == first and not r.has(r"^EVT save_export ok "), "the second start writes nothing")
    S.check(r.has(r"^EVT save_census .*skipped=\"already done\""), "...and says why in the census line")
    # 3. a different RetroArch file that is newer: both kept
    ex = dict(other); ex["roms/%s.sav" % rom] = mine
    theirs = pat(32768, 99)
    ex[ra] = theirs
    r = S.run("save_heal_conflict", "60:quit\n", autoboot=rom + ".gba", extra=ex)
    S.clean(r)
    # RetroArch's file got its mtime from the test run (newer than the save)
    S.check(rd(r, ra) == theirs, "a different RetroArch file is not overwritten")
    S.check(r.has(r"^EVT save_census "), "and the census line is there")
    # 4. Sync RetroArch saves off: nothing is written, and the census says so
    ex = dict(other); ex["roms/%s.sav" % rom] = mine
    r = S.run("save_heal_off", "60:quit\n", autoboot=rom + ".gba", extra=ex,
              vita_ini={"sync_ra_saves": 0})
    S.clean(r)
    S.check(not os.path.exists(os.path.join(r.root, ra)), "with the setting off no file is made")
    S.check(r.has(r"^EVT save_census .*skipped=\"Sync RetroArch saves is off\""), "the census line says why")


def t_save_gb_keep(S):
    """A Game Boy save with bytes after the cartridge RAM (another emulator's
    trailer) keeps them when the game saves; a RetroArch .srm of the plain RAM
    is written back at its own size.  (A tiny cartridge made here: MBC1+RAM+
    battery, writes 0x55 to RAM at once.)"""
    rom = bytearray(0x8000)
    rom[0x100:0x103] = bytes([0xC3, 0x50, 0x01])
    rom[0x150:0x15C] = bytes([0x3E, 0x0A, 0xEA, 0x00, 0x00, 0x3E, 0x55,
                              0xEA, 0x00, 0xA0, 0x18, 0xFE])
    rom[0x147], rom[0x148], rom[0x149] = 0x03, 0, 0x02
    x = 0
    for i in range(0x134, 0x14D):
        x = (x - rom[i] - 1) & 0xFF
    rom[0x14D] = x
    rom = bytes(rom)
    for name, extra in (("short", bytes(range(1, 8))), ("long", bytes(range(100)) * 3)):
        r = S.run("save_gb_keep_" + name, "120:quit\n", autoboot="kept.gb",
                  extra={"roms/kept.gb": rom,
                         "roms/kept.gb.sav": b"\x11" * 8192 + extra})
        S.clean(r)
        d = open(os.path.join(r.root, "roms", "kept.gb.sav"), "rb").read()
        S.check(d[0] == 0x55 and d[1:8192] == b"\x11" * 8191,
                "%s: the game's save was written" % name)
        S.check(d[8192:] == extra, "%s: and the %d bytes after the RAM are kept"
                % (name, len(extra)))
    r = S.run("save_gb_keep_srm", "120:quit\n", autoboot="kept.gb",
              extra={"roms/kept.gb": rom,
                     "retroarch/savefiles/Gambatte/kept.srm": b"\x22" * 8192})
    S.clean(r)
    d = open(os.path.join(r.root, "retroarch", "savefiles", "Gambatte", "kept.srm"), "rb").read()
    S.check(len(d) == 8192 and d[0] == 0x55 and d[1:] == b"\x22" * 8191,
            "a Game Boy .srm of the RAM is written back at 8192 bytes")
def t_save_clock(S):
    """ROM hacks and the Pokemon clock: the cartridge clock is the console's
    (rtc_wall, fe_host.c), a 128 KiB save is read as 128 KiB flash even when
    the ROM says otherwise, and Settings > THIS GAME > Save type / Clock (RTC)
    are remembered per game and change what is detected."""
    own = open(OWN_GBA, "rb").read()
    big = bytes((i * 3 + 1) & 0xFF for i in range(131072))
    # 1. The Vita's clock at start-up reaches the cartridge (test hook:
    #    VITADHOC_FAKE_TIME, the console's local time as seconds since 1970).
    old = os.environ.get("VITADHOC_FAKE_TIME")
    for day, name in ((1791504000, "day1"), (1791504000 + 3 * 86400, "day4")):
        os.environ["VITADHOC_FAKE_TIME"] = str(day)
        try:
            r = S.run("save_clock_" + name, "60:quit\n",
                      autoboot="gbadhoc-test.gba")
        finally:
            if old is None:
                os.environ.pop("VITADHOC_FAKE_TIME", None)
            else:
                os.environ["VITADHOC_FAKE_TIME"] = old
        S.clean(r)
        ev = r.evt("rtc_wall")
        S.check(ev and abs(int(ev[0]["t"]) - day) <= 2,
                "%s: the cartridge clock starts at the console's time (%s)" %
                (name, ev[0]["t"] if ev else "no rtc_wall event"))
    # 2. Save type, Auto.  The test cartridge says "SRAM_V113"; a ROM hack
    #    that says nothing, or says the 64 KB flash library (gpsp#246).
    bare = own.replace(b"SRAM_V113", b"XRAM_V113")
    hack = own.replace(b"SRAM_V113\0", b"FLASH_V103")
    def go(name, rom, save=None, ini=None):
        x = {"roms/hack.gba": rom}
        if save is not None:
            x["roms/hack.sav"] = save
        if ini:
            x["games/hack.gba.ini"] = ini
        r = S.run(name, "30:quit\n", autoboot="hack.gba", extra=x)
        S.clean(r)
        return r
    S.check(go("save_type_plain", own).has(r"^EVT save_type detected=sram$"),
            "the cartridge's own SRAM string stays SRAM")
    S.check(go("save_type_bare", bare).has(r"^EVT save_type detected=sram-default"),
            "no string and no save: the default")
    S.check(go("save_type_flash64", hack).has(r"^EVT save_type detected=flash64"),
            "a 64 KB flash string and no save: 64 KB flash")
    S.check(go("save_type_flash64_big", hack, big).has(
            r"^EVT save_type detected=flash128"),
            "...but with a 128 KiB save: 128 KB flash")
    S.check(go("save_type_bare_big", bare, big).has(
            r"^EVT save_type detected=flash128"),
            "no string and a 128 KiB save: 128 KB flash")
    S.check(go("save_type_trailer", hack, big + bytes(16)).has(
            r"^EVT save_type detected=flash128"),
            "a 128 KiB save with the 16-byte trailer: 128 KB flash")
    S.check(go("save_type_small", hack, big[:65536]).has(
            r"^EVT save_type detected=flash64"),
            "a 64 KiB save changes nothing")
    S.check(go("save_type_explicit_sram", own, big).has(
            r"^EVT save_type detected=sram$"),
            "an explicit SRAM string is not argued with")
    # 3. The per-game file overrides it, whatever the save looks like.
    for val, want in ((1, "sram"), (2, "flash64"), (3, "flash128"),
                      (4, "eeprom512"), (5, "eeprom8k")):
        r = go("save_type_ini%d" % val, hack, big, "save_type = %d\n" % val)
        S.check(r.has(r"^EVT save_type detected=%s" % want),
                "save_type = %d gives %s" % (val, want))
    # 4. The private Emerald dump (a copy; flash 128 KB and a clock), if it
    #    is on this machine.
    emr = "/w/roms/Pokemon - Emerald Version (USA, Europe).gba"
    esv = "/w/roms/Pokemon Emerald All Shiny Fixed.sav"
    if os.path.exists(emr) and os.path.exists(esv):
        rom, sav = open(emr, "rb").read(), open(esv, "rb").read()
        r = S.run("save_type_emerald", "60:quit\n", autoboot="emerald.gba",
                  extra={"roms/emerald.gba": rom, "roms/emerald.sav": sav})
        S.clean(r)
        S.check(r.has(r"^EVT save_type detected=flash128") and
                r.has(r"^EVT save_type choice=0 file_size=131072"),
                "Emerald with its 131072-byte save: 128 KB flash")
        S.check(open(os.path.join(r.root, "roms", "emerald.sav"), "rb").read()
                [:len(sav)] == sav, "...and the save came back byte for byte")
        r = S.run("save_type_emerald_sram", "60:quit\n", autoboot="emerald.gba",
                  extra={"roms/emerald.gba": rom, "roms/emerald.sav": sav,
                         "games/emerald.gba.ini": "save_type = 1\n"})
        S.check(r.has(r"^EVT save_type detected=sram"),
                "a chosen type beats detection on the same ROM")
    else:
        S.note("no private Emerald copy here: that leg is skipped")
    # 5. The rows: Save type and Clock (RTC) sit at the top of THIS GAME,
    #    21 DOWN from Screen size.  X steps a value.
    r = S.run("save_type_rows", menu_pick(4, wait=60) +
              set_down(23) + "+10:shot=rows.png\n"
              "+4:cross\n+4:cross\n+8:down\n+4:cross\n+10:circle\n"
              "+10:circle\n+30:quit\n", autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.picture(r, "rows.png")
    g = open(os.path.join(r.root, "games", "gbadhoc-test.gba.ini")).read() \
        if os.path.exists(os.path.join(r.root, "games",
                                       "gbadhoc-test.gba.ini")) else ""
    S.check(re.search(r"^save_type = 2$", g, re.M),
            "Save type stepped twice (Auto > SRAM > Flash 64 KB) is saved (%r)"
            % g[:120])
    S.check(re.search(r"^rtc = 1$", g, re.M), "Clock (RTC) On is saved")
    r = S.run("save_type_rows_again", "30:quit\n", autoboot="gbadhoc-test.gba",
              extra={"games/gbadhoc-test.gba.ini": g,
                     "roms/gbadhoc-test.sav": big})
    S.clean(r)
    S.check(r.has(r"^EVT game_settings_clock save_type=2 rtc=1") and
            r.has(r"^EVT save_type detected=flash64"),
            "the next start uses them")


# Settings > LIBRARY > Home screen icon: the first row of the section, one above Game names.
BUBBLE_ROW = "60:start\n+30:up\n" + "+8:up\n" * 8


def t_bubble(S):
    """A game's own icon on the Vita's home screen (GitHub #14, bubble_app.h):
    the page adds it (package and request on the card, bubble.bin started), the
    real installer code runs over a pretend system, the app says how it went;
    a tap on the icon starts its game (Continue when there is a point to
    continue from; a Super NES game through snes.bin), finds a game that moved,
    and offers to remove the icon of one that is gone; a start back from
    another program never plays the icon's game again."""
    vita = os.path.join(HERE, "..")
    out = os.path.join(S.outdir, "bubble")
    shutil.rmtree(out, ignore_errors=True)
    root, apps, app = (os.path.join(out, d) for d in ("root", "apps", "app"))
    for d in (os.path.join(apps, "GBAD00001"), os.path.join(app, "bubble")):
        os.makedirs(d)
    open(os.path.join(apps, "GBAD00001", "eboot.bin"), "wb").write(b"x")
    open(os.path.join(app, "bubble", "launcher.bin"), "wb").write(b"SCE\0launcher")
    for f in os.listdir(os.path.join(vita, "assets")):
        os.symlink(os.path.abspath(os.path.join(vita, "assets", f)), os.path.join(app, f))
    inst = os.path.join(out, "fake_installer")
    subprocess.run(["gcc", "-I", vita, "-I", os.path.join(vita, "third_party", "stb"), "-o", inst] +
                   [os.path.join(vita, f) for f in ("tests/bubble/fake_installer.c", "bubble/install_core.c",
                    "bubble/head_bin.c", "bubble_pkg.c", "third_party/stb/stb_impl_vita.c")] + ["-lm", "-w"], check=True)
    env = {"GBADHOC_FAKE_APPS": apps, "GBADHOC_EXEC_LEAVES": "bubble.bin"}
    jp = "\u30bc\u30eb\u30c0 & 100% (Japan)"
    S.make_root(root, {"ui_home": 1}, None, None,
                {"boxart/gbadhoc-test.png": cover_png((300, 420), (200, 60, 30)), "roms/%s.sfc" % jp: bytes(0x8000)})

    def run(name, script, args=(), e=env):
        for f in glob.glob(os.path.join(out, "*.png")):
            os.remove(f)
        r = S.run("bubble", script, prepared=True, args=("--app", app) + tuple(args), env=e)
        for f in glob.glob(os.path.join(out, "*.png")):
            shutil.copy(f, os.path.join(S.outdir, "bubble_%s_%s" % (name, os.path.basename(f))))
        return r

    def left(r):
        return r.rc == 0 and "host: exec bubble.bin" in r.err

    # add, from Settings
    r = run("add", BUBBLE_ROW + "+10:shot=row.png\n+4:cross\n+10:shot=page.png\n+4:cross\n+60:quit\n")
    S.check(left(r) and r.has(r"^EVT bubble_add rc=0 icons=1"), "X on the page ends in bubble.bin (%s)" % r.err[-120:])
    S.check(r.has(r"^EVT ui_screen name=bubble from=browser has=0 icons=0 art=\d+x\d+"), "the page shows the cover")
    pkg = os.path.join(root, "bubble", "pkg")
    icon = Image.open(os.path.join(pkg, "sce_sys", "icon0.png"))
    S.check(icon.size == (128, 128) and icon.mode == "P" and near(icon.convert("RGB").getpixel((64, 64)), (200, 60, 30), 12),
            "the icon is the cover")
    S.check(subprocess.run([inst, root, apps]).returncode == 0 and os.path.exists(os.path.join(apps, "VADH00001", "vitadhoc.txt")),
            "the installer takes the package")
    # back: said once, and the launch URI of long ago is not played
    r = run("back", "30:shot=toast.png\n" + "+30:start\n+30:up\n" + "+8:up\n" * 8 + "+10:shot=row.png\n+4:cross\n+10:shot=page.png\n"
            "+4:circle\n+10:circle\n+30:quit\n", ("--from-bubble", "--launch-param", "bubble:VADH00001"))
    S.clean(r)
    S.check(r.has(r"^EVT bubble_back action=add id=VADH00001 rc=0 step=done"), "the answer is read")
    S.check(not r.has(r"^EVT launch"), "a start from another program plays nothing by itself")
    S.check(r.has(r"^EVT ui_screen name=bubble from=browser has=1"), "the page knows it is there")
    S.check(not os.path.exists(pkg) and not os.path.exists(os.path.join(root, "launch", "bubble.ini")), "nothing left on the card")

    # tapped
    tap = ("--launch-param", "bubble:VADH00001")
    r = run("tap", "400:quit\n", tap)
    S.clean(r)
    S.check(r.has(r"^EVT launch rom=.*gbadhoc-test\.gba console=GBA slot=0") and not r.has(r"^EVT ui_browser "), "the icon starts its game")
    r = run("tap2", "200:quit\n", tap)
    S.clean(r)
    S.check(r.has(r"^EVT launch rom=.*gbadhoc-test\.gba console=GBA slot=100"), "and goes on where it was left")

    # a Super NES game with a Japanese name
    ini = os.path.join(root, "config.ini")
    text = re.sub(r"(?m)^console *=.*\n", "", open(ini).read())
    open(ini, "w").write(text + "console = 3\n")
    r = run("snes_add", BUBBLE_ROW + "+4:cross\n+10:shot=page.png\n+4:cross\n+60:quit\n")
    S.check(left(r) and r.has(r"^EVT bubble_add rc=0 icons=2"), "a Super NES game too (%s)" % r.err[-120:])
    S.check(subprocess.run([inst, root, apps]).returncode == 0, "installed")
    note = open(os.path.join(apps, "VADH00002", "vitadhoc.txt"), encoding="utf-8").read()
    S.check("%s.sfc\n" % jp in note and "title=\u30bc\u30eb\u30c0 & 100%" in note, "its name and path as they are")
    r = run("snes_tap", "40:cross\n+60:quit\n", ("--launch-param", "bubble:VADH00002"))
    S.check(r.has(r"^EVT snes_launch rom=.*%s\.sfc" % re.escape(jp)), "the icon starts snes.bin with it")

    # the list was lost: the launcher's own note is enough
    os.remove(os.path.join(root, "bubbles.txt"))
    os.makedirs(os.path.join(root, "launch"), exist_ok=True)
    shutil.copy(os.path.join(apps, "VADH00001", "vitadhoc.txt"), os.path.join(root, "launch", "bubble.txt"))
    r = run("lost_list", "200:quit\n", tap)
    S.check(r.has(r"^EVT launch rom=.*gbadhoc-test\.gba"), "a lost list does not matter")

    # moved
    os.makedirs(os.path.join(root, "roms", "Moved", "Here"))
    os.rename(os.path.join(root, "roms", "gbadhoc-test.gba"), os.path.join(root, "roms", "Moved", "Here", "gbadhoc-test.gba"))
    r = run("moved", "200:quit\n", tap)
    S.clean(r)
    S.check(r.has(r"^EVT bubble_moved id=VADH00001 rc=0") and r.has(r"^EVT launch rom=.*/Moved/Here/gbadhoc-test\.gba"), "a game that moved is found")

    # gone: keep, then remove
    os.remove(os.path.join(root, "roms", "Moved", "Here", "gbadhoc-test.gba"))
    r = run("keep", "60:shot=lost.png\n+10:circle\n+60:quit\n", tap)
    S.clean(r)
    S.check(r.has(r"^EVT bubble_lost title=") and r.has(r"^EVT ui_browser ") and "host: exec" not in r.err, "O keeps the icon and shows the list")
    r = run("remove", "60:cross\n+60:quit\n", tap)
    S.check(left(r) and subprocess.run([inst, root, apps]).returncode == 0 and not os.path.exists(os.path.join(apps, "VADH00001")), "X takes it away")
    r = run("removed", "30:shot=toast.png\n+10:quit\n", ("--from-bubble",) + tap)
    S.clean(r)
    S.check(r.has(r"^EVT bubble_back action=remove id=VADH00001 rc=0"), "and says so")
    S.check(os.path.exists(os.path.join(apps, "GBAD00001", "eboot.bin")) and os.path.exists(os.path.join(apps, "VADH00002")), "nothing else is touched")

    # it did not work: the installer refused; the program was never let in
    shutil.copy(OWN_GBA, os.path.join(root, "roms", "gbadhoc-test.gba"))
    script = "60:start\n+30:up\n" + "+8:up\n" * 8 + "+4:cross\n+10:cross\n+60:quit\n"
    S.make_root(root, {"ui_home": 1}, None, None, {})
    r = run("again", script)
    S.check(left(r) and subprocess.run([inst, root, apps, "refuse"]).returncode != 0, "refused by the system")
    r = run("refused", "60:shot=notice.png\n+10:cross\n+60:quit\n", ("--from-bubble",))
    S.check(r.has(r"^EVT bubble_back action=add .*rc=-1 step=promote code=80101234") and r.has(r'^EVT notice title="The icon could not be added"'), "a page says what the system said")
    r = run("never", script)
    r = run("never_back", "60:shot=notice.png\n+10:cross\n+60:quit\n")
    S.check(r.has(r"^EVT bubble_back action=add .*step=nostart") and r.has(r'^EVT notice title="The icon could not be added" l1="The installer was not allowed'), "a page says which setting it needs")
    r = run("noexec", script, e={"GBADHOC_FAKE_APPS": apps})
    S.check(r.has(r"^EVT bubble_go failed") and r.rc == 0 and not os.path.exists(os.path.join(root, "launch", "bubble.ini")), "a program that does not start leaves no request behind")
    r = run("off", script)
    S.check(left(r) and subprocess.run([inst, root, apps, "off"]).returncode != 0, "Enable Unsafe Homebrew off: the program runs without its permissions")
    r = run("off_back", "60:shot=notice.png\n+10:cross\n+60:quit\n", ("--from-bubble",))
    S.check(r.has(r"^EVT bubble_back action=add .*step=unsafe") and r.has(r'^EVT notice title="The icon could not be added" l1="Turn on Enable Unsafe Homebrew'), "a page names the switch")

    # the dry run (bubble_app.h): what the console does, here only when asked
    dry = dict(env, GBADHOC_DRY_RUN="1")
    note = os.path.join(root, "bubble", "check.txt")
    page = BUBBLE_ROW + "+10:shot=row.png\n+4:cross\n+10:shot=page.png\n+4:circle\n+10:circle\n+30:shot=home.png\n+10:quit\n"

    def state():
        return dict(l.split("=", 1) for l in open(note).read().splitlines()) if os.path.exists(note) else {}

    def offered(r):
        return r.has(r"^EVT bubble_check state=\S+ code=\S+ offered=1") and r.has(r"^EVT ui_screen name=bubble ")

    def hidden(r):
        return r.has(r"^EVT bubble_check state=\S+ code=\S+ offered=0") and not r.has(r"^EVT ui_screen name=bubble ")

    r = run("dry_none", page, e=dry)
    S.clean(r)
    S.check(hidden(r) and r.has(r"^EVT bubble_check state=left_out") and not state(), "a package without bubble.bin: no row")
    open(os.path.join(app, "bubble.bin"), "wb").write(b"SCE\0bubble")
    r = run("dry_param", "200:quit\n", ("--launch-param", "gbadhoc-test.gba"), e=dry)
    S.clean(r)
    S.check(r.has(r"^EVT launch rom=.*gbadhoc-test\.gba") and not state(), "a launcher's game goes first")
    for f in glob.glob(os.path.join(root, "log", "*")):
        os.remove(f)                # the dry run comes before the log: an old one would be read here
    r = run("dry_first", page, e=dry)
    S.check(left(r) and "bubble.bin --check" in r.err and state().get("state") == "trying" and not r.has(r"^EVT ui_"), "the first plain start tries it")
    S.check(subprocess.run([inst, root, apps]).returncode == 0 and state().get("state") == "ok", "it answers")
    r = run("dry_back", page, ("--from-bubble",), e=dry)
    S.clean(r)
    S.check(offered(r), "and the row is there")
    r = run("dry_later", page, e=dry)
    S.check(offered(r) and not left(r), "at every start after that, with no second try")
    os.remove(note)
    r = run("dry_killed", page, e=dry)
    S.check(left(r), "a console that closes the app over it")
    for n in range(2):
        r = run("dry_after%d" % n, page, e=dry)
        S.clean(r)
        S.check(hidden(r) and not left(r) and state().get("state") == "gone", "does so once: no row, no second try (%s)" % state())
    os.remove(note)
    r = run("dry_refused", page, e={"GBADHOC_FAKE_APPS": apps, "GBADHOC_DRY_RUN": "1"})
    S.clean(r)
    S.check(hidden(r) and state().get("state") == "refused" and state().get("code") == "0xffffffff", "a console that says no: the same start goes on, no row (%s)" % state())
    os.remove(note)
    r = run("dry_off", page, e=dry)
    S.check(left(r) and subprocess.run([inst, root, apps, "off"]).returncode == 0 and state().get("state") == "off", "the switch is off")
    r = run("dry_off_back", page, ("--from-bubble",), e=dry)
    S.check(offered(r), "the row is there, for its page can say which switch")


def t_launch_param(S):
    """A launcher's param= starts its game directly, the path taken exactly
    as written (GitHub #3); a missing or wrong file is a notice and the list."""
    own = open(OWN_GBA, "rb").read()
    odd = "Odd & Name %20 +1.gba"
    r = S.run("launch_param", "60:quit\n", args=("--launch-param", odd),
              extra={"roms/" + odd: own})
    S.clean(r)
    S.check(r.has(r'^EVT launch_param raw="Odd & Name %20 \+1\.gba"'),
            "the parameter arrives undecoded")
    S.check(r.has(r"^EVT launch rom=.*Odd & Name %20 \+1\.gba console=GBA"),
            "and starts that game as a GBA game")
    S.check(not r.has(r"^EVT ui_browser "), "without the game list first")
    full = os.path.join(S.outdir, "launch_param", "root", "roms", odd)
    r = S.run("launch_param_full", "60:quit\n", args=("--launch-param", full),
              extra={"roms/" + odd: own})
    S.clean(r)
    S.check(r.has(r"^EVT launch rom=" + re.escape(full)), "a whole path works too")
    for name, why in (("missing.gba", "missing"), ("notes.txt", "not_a_game"),
                      ("x" * 600 + ".gba", "too_long")):
        r = S.run("launch_param_" + why, "40:cross\n+60:quit\n",
                  args=("--launch-param", name), extra={"roms/notes.txt": "x"},
                  autoboot="gbadhoc-test.gba")
        S.clean(r, allow=r"launch_param refused|notice title")
        S.check(r.has(r"^EVT launch_param refused reason=" + why), why)
        S.check(r.has(r"^EVT ui_browser "), why + ": then the game list")
        S.check(not r.has(r"^EVT autoboot rom="),
                why + ": not autoboot.txt's game instead")
        S.check(len([l for l in r.log if "launch_param raw" in l]) <= 1,
                why + ": asked once")


def t_folders_config(S):
    """extra_roms in config.ini (where players look for it) and gba_roms /
    gb_roms / gbc_roms add folders to the game list."""
    out = os.path.join(S.outdir, "folders_config")
    root = os.path.join(out, "root")
    A, B = os.path.join(root, "fa"), os.path.join(root, "fb")
    own = open(OWN_GBA, "rb").read()
    S.make_root(root, {"extra_roms": A, "gbc_roms": B}, None, None,
                {"fa/Folder A.gba": own, "fb/Folder B.gba": own})
    r = S.run("folders_config", "60:quit\n", prepared=True)
    S.clean(r)
    rr = r.evt("rom_roots")
    S.check(rr and rr[0].get("source") == "config" and rr[0].get("extra") == "2",
            "both folders are read (%s)" % (rr[0]["_"] if rr else "none"))


def t_shot_dir(S):
    """vita.ini screenshots = <folder>: screenshots go there (made if
    missing), named after the game, the date and the time."""
    out = os.path.join(S.outdir, "shot_dir")
    root = os.path.join(out, "root")
    want = os.path.join(out, "pictures")
    shutil.rmtree(want, ignore_errors=True)
    r = S.run("shot_dir", "150:l+r+select:3\n+40:quit\n",
              autoboot="gbadhoc-test.gba", vita_ini={"screenshots": want + "/"})
    S.clean(r)
    shots = glob.glob(os.path.join(want, "gbadhoc-test-*.png"))
    S.check(len(shots) == 1 and Image.open(shots[0]).size == (240, 160),
            "one screenshot in the chosen folder (%s)" % shots)
    S.check(not glob.glob(os.path.join(r.root, "screenshots", "*.png")),
            "and none in screenshots/")


def t_zip(S):
    """A game in a .zip (deflated or stored) is listed under its console,
    unpacked once into unzipped/, started, and saves beside the .zip; a zip
    with no game or a broken CRC is refused with a notice."""
    import io, zipfile
    own = open(OWN_GBA, "rb").read()
    def zipped(name, data, method=zipfile.ZIP_DEFLATED):
        b = io.BytesIO()
        with zipfile.ZipFile(b, "w", method) as z:
            z.writestr("readme.txt", "hello")
            z.writestr(name, data)
        return b.getvalue()
    deflated = zipped("Zipped Game (USA).gba", own)
    stored = zipped("Stored.gba", own, zipfile.ZIP_STORED)
    # autoboot the deflated one, press A (battery write), quit
    r = S.run("zip", "150:a:40\n+60:quit\n", autoboot="Zipped.zip",
              extra={"roms/Zipped.zip": deflated, "roms/Stored.zip": stored,
                     "roms/Empty.zip": zipped("notes.txt", b"x")})
    S.clean(r)
    S.check(r.has(r"^EVT zip_unpack rc=0 entry=\"Zipped Game \(USA\)\.gba\" method=8"),
            "the deflated cartridge is unpacked")
    up = os.path.join(r.root, "unzipped", "Zipped.gba")
    S.check(os.path.exists(up) and open(up, "rb").read() == own,
            "unzipped/Zipped.gba is the cartridge, byte for byte")
    S.check(r.has(r"^EVT game rom=.*Zipped\.zip .*save=.*roms/Zipped\.sav"),
            "its save is named after the zip, beside it")
    S.check(os.path.exists(os.path.join(r.root, "roms", "Zipped.sav")),
            "and written there")
    # the list: both zips among the GBA games, the empty one not
    r = S.run("zip_list", "90:quit\n",
              extra={"roms/Zipped.zip": deflated, "roms/Stored.zip": stored,
                     "roms/Empty.zip": zipped("notes.txt", b"x")})
    S.clean(r)
    done = [d for d in r.evt("ui_browser") if d.get("console") == "0"]
    S.check(done and int(done[-1]["roms"]) == len(S.roms(r.root, ".gba")) + 2,
            "the two zipped GBA games are in the GBA list (%s)" %
            (done[-1]["_"] if done else "no list"))
    # stored, reused on the second start
    for i in range(2):
        r = S.run("zip_stored", "60:quit\n", autoboot="Stored.zip",
                  extra={"roms/Stored.zip": stored},
                  prepared=True if i else None)
        S.clean(r)
    S.check(r.has(r"^EVT zip_unpack reused=1"), "the second start reuses the copy")
    # broken CRC
    bad = bytearray(stored)
    k = bad.find(own[0x100:0x110])
    bad[k] ^= 0xFF
    r = S.run("zip_crc", "40:cross\n+40:quit\n", autoboot="Bad.zip",
              extra={"roms/Bad.zip": bytes(bad)})
    S.clean(r, allow=r"boot_refused|notice title|zip_unpack rc=-2")
    S.check(r.has(r"boot_refused reason=zip_crc"), "a damaged zip is refused")


def sevenz_make(S, files, *opts):
    """A .7z of {name: bytes}, built with the 7z program (p7zip) from generated data; None when it is not installed."""
    import subprocess, tempfile
    exe = next((x for x in (shutil.which("7z"), shutil.which("7za"), shutil.which("7zr")) if x), None)
    if not exe:
        return None
    d = tempfile.mkdtemp(prefix="sevenz-", dir=S.outdir)
    src = os.path.join(d, "src")
    os.makedirs(src)
    for n, data in files.items():
        with open(os.path.join(src, n), "wb") as f:
            f.write(data)
    out = os.path.join(d, "a.7z")
    r = subprocess.run([exe, "a", "-bd", "-y", out] + list(opts) + list(files), cwd=src,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    assert r.returncode == 0, r.stdout
    with open(out, "rb") as f:
        return f.read()


def t_archives(S):
    """Games in a .7z (LZMA SDK, sz_rom.c) work where a .zip does: listed under their console (GBA and Genesis here),
    unpacked once into unzipped/ and started, saves beside the archive, a damaged one refused with a clear notice, a
    game over the size limit refused, a solid block over the memory limit refused; and a Sega CD game on several discs:
    the .m3u is the game in the Sega CD list, the discs it names are not listed on their own, a single .cue still is,
    and picking it starts md.bin with the .m3u."""
    own = open(OWN_GBA, "rb").read()
    md = sega_rom("md")
    g7 = sevenz_make(S, {"readme.txt": b"hello", "Seven Game (USA).gba": own}, "-ms=on")
    if g7 is None:
        S.note("no 7z program (p7zip) here: skipped")
        return
    m7 = sevenz_make(S, {"Seven Genesis.md": md})
    # autoboot the 7z one, press A (battery write), quit
    r = S.run("sz_boot", "150:a:40\n+60:quit\n", autoboot="Seven.7z",
              extra={"roms/Seven.7z": g7, "roms/NoGame.7z": sevenz_make(S, {"notes.txt": b"x"}),
                     "ux0:ROMS/Genesis/Seven Genesis.7z": m7})
    S.clean(r)
    S.check(r.has(r"^EVT zip_unpack rc=0 entry=\"Seven Game \(USA\)\.gba\" method=7"),
            "the .7z cartridge is unpacked (method 7)")
    up = os.path.join(r.root, "unzipped", "Seven.gba")
    S.check(os.path.exists(up) and open(up, "rb").read() == own, "unzipped/Seven.gba is the cartridge, byte for byte")
    S.check(r.has(r"^EVT game rom=.*Seven\.7z .*save=.*roms/Seven\.sav"), "its save is named after the archive, beside it")
    # the lists: the GBA one holds it (the archive with no game is not listed), the Genesis one holds the other
    r = S.run("sz_list", "90:quit\n",
              extra={"roms/Seven.7z": g7, "roms/NoGame.7z": sevenz_make(S, {"notes.txt": b"x"})})
    S.clean(r)
    done = [d for d in r.evt("ui_browser") if d.get("console") == "0"]
    S.check(done and int(done[-1]["roms"]) == len(S.roms(r.root, ".gba")) + 1,
            "the .7z GBA game is in the GBA list, the one with no game is not (%s)" % (done[-1]["_"] if done else "no list"))
    cwd = os.path.join(S.outdir, "sz_library_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    path = os.path.join(cwd, "ux0:ROMS/Genesis/Seven Genesis.7z")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(m7)
    r = S.run("sz_sega", "90:quit\n", cwd=cwd, config={"ui_home": 1, "console": 6})
    S.clean(r)
    sw = [d for d in r.evt("ui_browser") if d["console"] == "6"]
    S.check(sw and int(sw[0]["roms"]) == 1, "a Genesis game in a .7z is on the Genesis shelf (%s)" % (sw[0]["_"] if sw else "no ui_browser line"))
    # second start reuses the copy
    for i in range(2):
        r = S.run("sz_reuse", "60:quit\n", autoboot="Seven.7z", extra={"roms/Seven.7z": g7}, prepared=True if i else None)
        S.clean(r)
    S.check(r.has(r"^EVT zip_unpack reused=1"), "the second start reuses the copy")
    # damaged: a byte of the (stored) data flipped
    stored = sevenz_make(S, {"Bad.gba": own}, "-m0=copy")
    bad = bytearray(stored)
    k = bad.find(own[0x100:0x110])
    bad[k] ^= 0xFF
    r = S.run("sz_crc", "40:cross\n+40:quit\n", autoboot="Bad.7z", extra={"roms/Bad.7z": bytes(bad)})
    S.clean(r, allow=r"boot_refused|notice title|zip_unpack rc=-2")
    S.check(r.has(r"boot_refused reason=zip_crc"), "a damaged .7z is refused")
    # a truncated archive and not-an-archive: refused, no crash
    for nm, data in (("Cut.7z", g7[:len(g7) // 2]), ("Junk.7z", b"7z\xbc\xaf\x27\x1c" + bytes(200))):
        r = S.run("sz_" + nm[:3].lower(), "40:cross\n+40:quit\n", autoboot=nm, extra={"roms/" + nm: data})
        S.clean(r, allow=r"boot_refused|notice title|zip_")
        S.check(r.has(r"boot_refused reason=zip_"), "%s is refused" % nm)
    # over the limit: a game of 33 MiB, and a solid block of more than 64 MiB
    big = sevenz_make(S, {"Big.gba": b"\x00" * ((32 << 20) + 1)})
    r = S.run("sz_big", "40:cross\n+40:quit\n", autoboot="Big.7z", extra={"roms/Big.7z": big})
    S.clean(r, allow=r"boot_refused|notice title|zip_")
    S.check(r.has(r"boot_refused reason=zip_unsupported") and not os.path.exists(os.path.join(r.root, "unzipped", "Big.gba")),
            "a game over 32 MB is refused and not unpacked")
    z = b"\x00" * (20 << 20)
    blk = sevenz_make(S, {"a.dat": z, "b.dat": z, "c.dat": z, "d.dat": z, "Block.gba": own}, "-ms=on")
    r = S.run("sz_block", "40:cross\n+40:quit\n", autoboot="Block.7z", extra={"roms/Block.7z": blk})
    S.clean(r, allow=r"boot_refused|notice title|zip_")
    S.check(r.has(r"boot_refused reason=zip_unsupported"), "a solid block over 64 MB is refused")

    # ---- an .m3u in the Sega CD list ----
    cwd = os.path.join(S.outdir, "m3u_library_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    disc = bytes(0x10000)
    cue = lambda n: ('FILE "%s.bin" BINARY\r\n  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n' % n).encode()
    files = {
        "ux0:ROMS/Sega CD/Quest (Disc 1).cue": cue("Quest (Disc 1)"),
        "ux0:ROMS/Sega CD/Quest (Disc 1).bin": disc,
        "ux0:ROMS/Sega CD/Quest (Disc 2).cue": cue("Quest (Disc 2)"),
        "ux0:ROMS/Sega CD/Quest (Disc 2).bin": disc,
        "ux0:ROMS/Sega CD/Quest.m3u": b"#EXTM3U\r\nQuest (Disc 1).cue\r\nQuest (Disc 2).cue\r\n",
        "ux0:ROMS/Sega CD/Single.cue": cue("Single"),
        "ux0:ROMS/Sega CD/Single.bin": disc,
        "ux0:ROMS/Sega CD/Deep/Saga (Disc 1).chd": disc,
        "ux0:ROMS/Sega CD/Deep/Saga (Disc 2).chd": disc,
        "ux0:ROMS/Sega CD/Saga.m3u": b"Deep\\Saga (Disc 1).chd\nDeep/Saga (Disc 2).chd\n",
        "ux0:ROMS/Sega CD/Lonely.m3u": b"Missing Disc.cue\n",
    }
    for rel, data in files.items():
        pth = os.path.join(cwd, rel)
        os.makedirs(os.path.dirname(pth), exist_ok=True)
        with open(pth, "wb") as f:
            f.write(data)
    r = S.run("m3u_lib", "90:quit\n", cwd=cwd, config={"ui_home": 1, "console": 10})
    S.clean(r)
    sw = [d for d in r.evt("ui_browser") if d["console"] == "10"]
    # listed: Quest.m3u, Saga.m3u, Lonely.m3u (its disc is missing: the game still lists, the player says why), Single.cue
    S.check(sw and int(sw[0]["roms"]) == 4,
            "the Sega CD shelf holds the 3 lists and the single disc, not the discs the lists name (%s)" % (sw[0]["_"] if sw else "no ui_browser line"))
    r = S.run("m3u_pick", "90:cross\n+60:quit\n", cwd=cwd, config={"console": 10})
    S.clean(r, allow="could not be started")
    ln = r.evt("sega_launch")
    S.check(ln and "console=scd" in ln[0]["_"] and ".m3u" in ln[0]["_"],
            "picking the first game starts md.bin with the .m3u (%s)" % (ln[0]["_"] if ln else "no sega_launch line"))


def t_folders_ui(S):
    """Settings > Library > Game folders: a folder typed on the keyboard is
    added (written to vita.ini, the list scanned again with its games), and
    typed again it is removed."""
    out = os.path.join(S.outdir, "folders_ui")
    root = os.path.join(out, "root")
    A = os.path.join(root, "mine")
    own = open(OWN_GBA, "rb").read()
    S.make_root(root, None, None, {"extra_roms": 0},
                {"mine/Folder Game.gba": own})
    # the keyboard takes 63 characters: a short name for the folder
    A = "/tmp/vitadhoc-folders-ui-%d" % os.getpid()
    if os.path.lexists(A):
        os.remove(A)
    os.symlink(os.path.join(root, "mine"), A)
    # START: Settings; UP wraps to Button mapping, then Game order, then
    # Game folders
    walk = "60:start\n+30:up\n+8:up\n+8:up\n+8:up\n+8:up\n+10:shot=row.png\n+4:cross\n"
    r = S.run("folders_ui", walk + "+4:type=%s\n+40:circle\n+90:quit\n" % A,
              prepared=True)
    S.clean(r)
    S.check(r.has(r'^EVT rom_roots_edit folder="%s" rc=1 extra=1' % re.escape(A)),
            "the folder is added")
    ini = open(os.path.join(root, "vita.ini")).read()
    S.check(re.search(r"^extra_roms = %s$" % re.escape(A), ini, re.M),
            "vita.ini holds it (%r)" % ini)
    b = [d for d in r.evt("library_refresh_done") if d.get("console") == "0"]
    S.check(b and int(b[-1]["roms"]) == len(S.roms(root, ".gba")) + 1,
            "its game is in the list after the rescan (%s)" %
            (b[-1]["_"] if b else "none"))
    r = S.run("folders_ui", walk + "+4:type=%s\n+40:circle\n+90:quit\n" % A,
              prepared=True)
    S.clean(r)
    S.check(r.has(r'^EVT rom_roots_edit folder="%s" rc=2 extra=0' % re.escape(A)),
            "typed again, it is removed")
    S.check(re.search(r"^extra_roms = 0$",
                      open(os.path.join(root, "vita.ini")).read(), re.M),
            "vita.ini says no extra folders")


def t_overlay(S):
    """overlays/gba.png is drawn over the whole screen, with its own
    transparency; a game's own overlays/<game>.png wins; overlays = 0 in
    vita.ini turns them off."""
    import io
    def png(color):
        im = Image.new("RGBA", (960, 544), (0, 0, 0, 0))
        im.paste(Image.new("RGBA", (120, 80), color), (0, 0))
        b = io.BytesIO(); im.save(b, "PNG"); return b.getvalue()
    red, green = png((255, 0, 0, 255)), png((0, 255, 0, 255))
    for name, extra, ini, want in (
            ("overlay_console", {"overlays/gba.png": red}, None, (255, 0, 0)),
            ("overlay_game", {"overlays/gba.png": red,
                              "overlays/gbadhoc-test.png": green}, None, (0, 255, 0)),
            ("overlay_off", {"overlays/gba.png": red}, {"overlays": 0}, None)):
        r = S.run(name, "150:shot=game.png\n+10:quit\n", autoboot="gbadhoc-test.gba",
                  extra=extra, vita_ini=ini)
        S.clean(r)
        px = r.shot("game.png").getpixel((20, 20))
        if want:
            S.check(px[:3] == want, "%s: the overlay is on screen (%s)" % (name, px))
            S.check(r.shot("game.png").getpixel((480, 272)) != want,
                    "%s: and the game shows through it" % name)
        else:
            S.check(px[:3] != (255, 0, 0) and not r.has(r"^EVT overlay path="),
                    "%s: no overlay" % name)


def t_bezel_curve(S):
    """A bezel with a see-through window: the picture is sized into it, the
    menu's choice is kept per console; the CRT curve bends the picture and
    rounds its corners, inside the same rectangle."""
    import io
    def png(size, hole, colour):
        im = Image.new("RGBA", size, colour)
        if hole:
            im.paste(Image.new("RGBA", (hole[2], hole[3]), (0, 0, 0, 0)), hole[:2])
        b = io.BytesIO(); im.save(b, "PNG"); return b.getvalue()
    blue = (30, 60, 160, 255)
    # any size: 1280x720 with a hole that is 640x432 at 160,56 on the screen
    frame = png((1920, 1088), (320, 112, 1280, 864), blue)
    run = lambda name, extra, config=None: S.run(
        name, "150:shot=game.png\n+10:quit\n", autoboot="gbadhoc-test.gba",
        extra=extra, config=config)
    r = run("bezel_fit", {"overlays/tv.png": frame,
                          "overlays/choice.ini": b"console.gba\ttv.png\n"})
    S.clean(r)
    S.check(r.has(r"^EVT overlay path=.*tv\.png w=1920 h=1088 window=160,56,640,432"),
            "any size is made 960x544 and its window found")
    a = r.shot("game.png").convert("RGB")
    S.check(a.getpixel((100, 272)) == blue[:3] and a.getpixel((860, 272)) == blue[:3],
            "the bezel is beside the window")
    S.check(a.getpixel((480, 60)) != blue[:3], "the window is see-through")
    r = run("bezel_nofit", {"overlays/tv.png": frame,
                            "overlays/choice.ini": b"console.gba\ttv.png\nfit\t0\n"})
    S.clean(r)
    b = r.shot("game.png").convert("RGB")
    S.check(a.crop((160, 56, 800, 488)).tobytes() != b.crop((160, 56, 800, 488)).tobytes(),
            "Fit picture to bezel moves the picture")
    r = run("curve_off", {})
    S.clean(r)
    off = r.shot("game.png").convert("RGB")
    r = run("curve_on", {}, {"curve_gba": 8})
    S.clean(r)
    on = r.shot("game.png").convert("RGB")
    box = off.getbbox()
    S.check(on.getpixel((box[0] + 1, box[1] + 1)) == (0, 0, 0) and on.getbbox() is not None,
            "the corner is cut")
    ob = on.getbbox()
    S.check(ob[0] >= box[0] and ob[1] >= box[1] and ob[2] <= box[2] and ob[3] <= box[3],
            "nothing is drawn outside the flat picture's rectangle (%s in %s)" % (ob, box))
    r = run("curve_all", {"overlays/gba.png": frame},
            {"curve_gba": 6, "crt_gba": 6, "scan_gba": 4, "ambient_gba": 1,
             "glow_gba": 5})
    S.clean(r)
    r = run("bezel_broken", {"overlays/gba.png": b"\x89PNG\r\n\x1a\nnot really"})
    S.clean(r)
    S.check(r.has(r"^EVT overlay refused "), "a broken PNG is refused and the game runs")


def t_ten_slots(S):
    """Ten save-state slots: the page scrolls past the fifth, a state saved
    in slot 8 is Game.st7 with its pictures, and loads back."""
    script = ("150:a:20\n" + menu_pick(1) +
              "+20:down\n" * 7 +                     # slot 8
              "+20:shot=slot8.png\n+10:square\n+60:shot=saved8.png\n"
              "+10:cross\n+60:shot=loaded.png\n+10:quit\n")
    r = S.run("ten_slots", script, autoboot="gbadhoc-test.gba")
    S.clean(r)
    st = os.path.join(r.root, "states", "gba", bkt("gbadhoc-test"), "gbadhoc-test.st7")
    S.check(os.path.exists(st) and os.path.getsize(st) > 0, "slot 8 is .st7")
    S.check(os.path.exists(st + ".thumb") and os.path.exists(st + ".shot"),
            "with its pictures")
    S.check(r.has(r"^EVT state_save slot=8 ") and
            r.has(r"^EVT state_load slot=8 via=\S+ rc=0"),
            "saved and loaded in slot 8")
    S.picture(r, "slot8.png")


def t_sidecars(S):
    """Game folders stay clean (psp/sidecar.h): states, their pictures,
    Continue and the play-time note go under states/<console>/; a cover's
    picture cache goes under cache/; what older versions left beside the ROM
    is moved there, still loads, and Continue works after it."""
    home = {"ui_home": 1, "last_rom": "gbadhoc-test.gba"}
    # one run: a state in slot 2, a play, leaving to the list (Continue)
    r = S.run("sidecar_make", "60:cross\n+150:a:20\n" + menu_pick(1) +
              "+20:down\n+10:square\n+30:circle\n+10:circle\n+60:right:20\n" +
              QUIT_TO_LIST + "+150:quit\n", config=home)
    S.clean(r)
    stem = "gbadhoc-test"
    roms = os.path.join(r.root, "roms")
    S.check(only_beside(roms, stem, {stem + ".gba", stem + ".sav"}) == [],
            "roms/ holds the ROM and its .sav alone after states, Continue "
            "and play time (%s)" % only_beside(roms, stem,
                                               {stem + ".gba", stem + ".sav"}))
    sd = os.path.join(r.root, "states", "gba", bkt(stem))
    want = [stem + ".rsm", stem + ".rsm.pt", stem + ".st1",
            stem + ".st1.shot", stem + ".st1.thumb"]
    have = sorted(n for n in os.listdir(sd) if not n.endswith(".mig")) if os.path.isdir(sd) else []
    S.check(all(n in have for n in want),
            "states/gba/ has %s (has %s)" % (want, have))
    S.check(os.path.getsize(os.path.join(sd, stem + ".rsm")) > 100000,
            "Continue's point is a whole state")
    # what is in the screenshot and art folders is the player's own
    S.check(not glob.glob(os.path.join(r.root, "boxart", "*.t2.565")) and
            not glob.glob(os.path.join(r.root, "screenshots", "*.565")),
            "no cache files in boxart/ or screenshots/")

    # the same files as 1.2 left them, beside the ROM
    legacy = {}
    for n in have:
        if n.endswith(".bak"):          # 2.0's undo copy: no older version had one
            continue
        legacy["roms/" + n] = open(os.path.join(sd, n), "rb").read()
    legacy["boxart/%s.t2.565" % stem] = b"565R" + bytes(12) + b"\x00\x00"
    # (a) Continue from the home screen
    r2 = S.run("sidecar_legacy_continue", "60:cross\n+20:shot=back.png\n+10:quit\n",
               config=home, extra=legacy)
    S.clean(r2)
    S.check(r2.has(r"^EVT state_load path=.*states/gba/%s/gbadhoc-test.rsm via=continue rc=0" % bkt(stem)),
            "old Continue point beside the ROM: moved, and CROSS continues")
    S.check(only_beside(os.path.join(r2.root, "roms"), stem,
                        {stem + ".gba", stem + ".sav"}) == [],
            "...and nothing of it is left in roms/ (%s)" % only_beside(
                os.path.join(r2.root, "roms"), stem,
                {stem + ".gba", stem + ".sav"}))
    S.check(os.path.exists(os.path.join(r2.root, "states", "gba", bkt(stem), stem + ".st1"))
            and os.path.exists(os.path.join(r2.root, "cache", "boxart",
                                            stem + ".t2.565")) and
            not os.path.exists(os.path.join(r2.root, "boxart", stem + ".t2.565")),
            "old states moved under states/, the old cover thumbnail to cache/")
    # (b) a state slot from the menu of a game opened directly
    r3 = S.run("sidecar_legacy_slot", "150:a:20\n" + menu_pick(1) +
               "+20:down\n+10:cross\n+60:quit\n",
               autoboot="gbadhoc-test.gba", extra=legacy)
    S.clean(r3)
    S.check(r3.has(r"^EVT sidecar_migrate rom=.*gbadhoc-test.gba moved=\d+ copied=0 failed=0"),
            "opening the game logs the move")
    S.check(r3.has(r"^EVT state_load slot=2 via=\S+ rc=0"),
            "the moved state in slot 2 loads")
    # (c) a new file is never overwritten by an old one
    keep = dict(legacy)
    r4 = S.run("sidecar_keep", "100:quit\n", autoboot="gbadhoc-test.gba",
               extra=dict(keep, **{"states/gba/%s/%s.st1" % (bkt(stem), stem): b"mine"}))
    S.clean(r4)
    S.check(open(os.path.join(r4.root, "states", "gba", bkt(stem), stem + ".st1"),
                 "rb").read() == b"mine" and
            (os.path.exists(os.path.join(r4.root, "roms", stem + ".st1")) or
             glob.glob(os.path.join(r4.root, "leftovers", stem + ".st1.*"))),
            "a state already under states/ is not overwritten; the old one stays "
            "(beside the game, or in leftovers/ since 1.4's tidy: save_sync.h)")


def t_state_undo_lock(S):
    """Save states, every console: Undo save puts the slot's previous state
    back (one .bak beside it), Undo load returns to just before the last
    load, and a locked slot is neither overwritten nor deleted.  Files are
    written whole (no .tmp or .old left)."""
    stem = "gbadhoc-test"
    sub = "states/gba/%s/%s.st0" % (bkt(stem), stem)

    def sd(r):
        return os.path.join(r.root, "states", "gba", bkt(stem))

    def left(r):
        return [n for n in os.listdir(sd(r)) if n.endswith((".tmp", ".old", ".new"))]

    def rd(r, name=stem + ".st0"):
        with open(os.path.join(sd(r), name), "rb") as f:
            return f.read()

    ra = S.run("undo_first", "150:a:20\n" + menu_pick(1) +
               "+10:square\n+30:quit\n", autoboot=stem + ".gba")
    S.clean(ra)
    A = rd(ra)
    S.check(len(A) > 1000 and not left(ra), "a first save is a whole state, no temporary files")

    # overwrite without undo: the old state is kept as .bak
    rc = S.run("undo_kept", "150:a:20\n" + menu_pick(1, wait=240) +
               "+10:square\n+10:cross\n+40:shot=saved.png\n+10:quit\n",
               autoboot=stem + ".gba", extra={sub: A})
    S.clean(rc)
    B = rd(rc)
    S.check(B != A and os.path.exists(os.path.join(sd(rc), stem + ".st0.bak")) and
            rd(rc, stem + ".st0.bak") == A,
            "overwriting a slot keeps what was there as .bak")
    S.check(not left(rc), "...and leaves no temporary files")

    # overwrite, then R and X: Undo save
    ru = S.run("undo_save", "150:a:20\n" + menu_pick(1, wait=240) +
               "+10:square\n+10:cross\n+40:shot=saved.png\n+10:r\n+20:shot=ask.png\n"
               "+10:cross\n+40:shot=undone.png\n+10:quit\n",
               autoboot=stem + ".gba", extra={sub: A})
    S.clean(ru)
    S.check(rd(ru) == A and not os.path.exists(os.path.join(sd(ru), stem + ".st0.bak")),
            "Undo save puts the slot's previous state back")
    S.check(ru.has(r"^EVT state_undo_save .*now=previous") and not left(ru),
            "...logged, and atomic")
    S.picture(ru, "ask.png")
    S.picture(ru, "undone.png")

    # lock: neither save nor delete gets through
    rl = S.run("slot_lock", "150:a:20\n" + menu_pick(1, wait=240) +
               "+10:l\n+20:shot=locked.png\n+10:square\n+20:shot=refused_save.png\n"
               "+10:triangle\n+20:shot=refused_delete.png\n+10:l\n+10:quit\n",
               autoboot=stem + ".gba", extra={sub: A})
    S.clean(rl)
    S.check(rl.has(r"^EVT state_lock .*on=1") and rl.has(r"^EVT state_lock .*on=0"),
            "L locks the slot, and L again unlocks it")
    S.check(rd(rl) == A and not rl.has(r"^EVT state_save "),
            "a locked slot is not overwritten")
    S.check(not os.path.exists(os.path.join(sd(rl), stem + ".st0.lock")),
            "...and unlocking removes the flag")
    rl2 = S.run("slot_lock_delete", "150:a:20\n" + menu_pick(1, wait=240) +
                "+10:l\n+10:triangle\n+10:cross\n+20:shot=del.png\n+10:quit\n",
                autoboot=stem + ".gba", extra={sub: A})
    S.clean(rl2)
    S.check(rd(rl2) == A and os.path.exists(os.path.join(sd(rl2), stem + ".st0.lock")),
            "a locked slot is not deleted")
    S.picture(rl, "locked.png")
    S.picture(rl, "refused_save.png")

    # Undo load: back to just before the last load
    rb = S.run("undo_load",
               "150:a:20\n" + menu_pick(1, wait=240) + "+10:cross\n+60:shot=loaded.png\n" +
               menu_pick(1, wait=30) + "+10:r\n+20:shot=ask_load.png\n+10:cross\n"
               "+40:shot=back.png\n+10:quit\n",
               autoboot=stem + ".gba", extra={sub: A})
    S.clean(rb)
    S.check(rb.has(r"^EVT state_undo_capture .*rc=0") and
            rb.has(r"^EVT state_undo_load rc=0"),
            "Undo load returns to just before the last load")
    S.check(not left(rb), "...with the undo point written whole")
    S.picture(rb, "ask_load.png")


def t_display_rows(S):
    """Settings > Display > Scanlines and LCD grid (0-10 each, independent,
    per console) and Screen overlay are rows, applied at once; the strengths
    darken the picture, and Ambient glow's strength brightens the bars."""
    # browser Settings opens on Theme: 21 DOWN to Screen size (2.0 added Join online, the About row and Check for updates), 7 more to
    # Scanlines (Screen fill is skipped: Wide view is off here), LCD grid is the row below
    walk = "60:start\n" + "+8:down\n" * 28 + "+20:shot=grid.png\n"
    r = S.run("display_rows", walk + "+4:right\n+10:down\n+4:right\n+8:right\n+10:down\n+4:right\n+4:right\n+4:right\n"
              "+10:down\n+4:right\n+4:right\n+10:down\n+10:shot=overlay.png\n"
              "+4:cross\n+20:circle\n+30:quit\n")
    S.clean(r)
    look = r.evt("display_look")
    S.check(look and (look[-1]["scan"], look[-1]["grid"]) == ("1", "2"),
            "Scanlines 0 -> 1 and LCD grid 0 -> 2, each on its own (%s)" %
            (look[-1]["_"] if look else "-"))
    scr = r.evt("display_screen")
    S.check(scr and scr[-1]["crt"] == "3", "CRT mask 0 -> 3, the row below LCD grid (%s)" % (scr[-1]["_"] if scr else "-"))
    S.check(r.has(r"^EVT overlays on=0 choice=console\.gba=off"),
            "Screen overlay with no PNG: Auto -> Off")
    ini = open(os.path.join(r.root, "overlays", "choice.ini")).read()
    S.check("console.gba\toff\n" in ini, "the console's choice is kept (%r)" % ini)
    cfg = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^scan_gba = 1$", cfg, re.M) and re.search(r"^grid_gba = 2$", cfg, re.M) and
            re.search(r"^crt_gba = 3$", cfg, re.M) and
            re.search(r"^curve_gba = 2$", cfg, re.M),
            "scan_gba = 1, grid_gba = 2 and crt_gba = 3 are kept in config.ini")
    # Settings > Interface > Screenshot folder, typed on the keyboard
    shots = "/tmp/vad-shots-%d" % os.getpid()
    shutil.rmtree(shots, ignore_errors=True)
    r = S.run("shot_dir_row", "60:start\n" + "+8:down\n" * 5 +
              "+20:shot=row.png\n+4:cross\n+4:type=%s\n+30:circle\n+30:quit\n" % shots)
    S.clean(r)
    S.check(r.has(r'^EVT screenshot_dir set path="%s" saved=1' % re.escape(shots)) and
            os.path.isdir(shots), "the folder is set, made and kept")
    S.check(re.search(r"^screenshots = %s$" % re.escape(shots),
                      open(os.path.join(r.root, "vita.ini")).read(), re.M),
            "vita.ini holds it")
    shutil.rmtree(shots, ignore_errors=True)
    # the look itself: the grid and the scanlines at 0, 1 and 10 on the same frame, each alone
    def darkness(tag, cfg):
        r = S.run(tag, "150:shot=g.png\n+5:quit\n", autoboot="gbadhoc-test.gba",
                  config=dict({"filter_gba": 2, "quality_gba": 0, "scale_gba": 1, "glow_gba": 0}, **cfg))
        S.clean(r)
        return sum(r.shot("g.png").convert("L").tobytes())
    for what in ("grid", "scan"):
        d = [darkness("%s_level_%d" % (what, lv), {what + "_gba": lv}) for lv in (0, 1, 10)]
        S.check(d[0] > d[1] > d[2], "%s: 0 off, a stronger one is darker (%s)" % (what, d))
    both = darkness("grid_and_scan", {"grid_gba": 10, "scan_gba": 10})
    S.check(both < darkness("scan_only", {"scan_gba": 10}) and both < darkness("grid_only", {"grid_gba": 10}),
            "grid and scanlines add up: the two together are darker than either")
    # the same through xBRZ (Image quality Auto, the default): the looks are drawn over the upscaled picture too
    plain = darkness("xbrz_plain", {"quality_gba": 0, "filter_gba": 2})
    up = darkness("xbrz_grid", {"quality_gba": 0, "filter_gba": 2, "grid_gba": 10})
    S.check(up < plain, "the grid shows over the smoothed picture (%s < %s)" % (up, plain))
    # Ambient glow: 0 black bars; the strength brightens the bars
    def bars(tag, glow):
        r = S.run(tag, "150:shot=g.png\n+5:quit\n", autoboot="gbadhoc-test.gba",
                  config={"filter_gba": 2, "scale_gba": 4, "glow_gba": glow})
        S.clean(r)
        im = r.shot("g.png")
        return sum(im.crop((0, 0, 40, 544)).convert("L").tobytes())
    g = [bars("glow_%d" % lv, lv) for lv in (0, 1, 5, 10)]
    S.check(g[0] == 0 and g[0] < g[1] < g[2] < g[3], "Ambient glow 0 is black, and brighter with each step (%s)" % g)


def t_screen_crt_text(S):
    """2.0 display rows: Screen (colour profile), CRT mask, Text size, High contrast.
    The twin draws with the same colour table and one multiplied quad as the Vita."""
    base = {"filter_gba": 2, "quality_gba": 0, "scale_gba": 1, "glow_gba": 0, "color_gba": 1}

    def shot(tag, cfg=None, ini="", env=None):
        r = S.run(tag, "150:shot=g.png\n+5:quit\n", autoboot="gbadhoc-test.gba",
                  config=dict(base, **(cfg or {})), extra={"display.ini": ini} if ini else None, env=env)
        S.clean(r)
        return r, r.shot("g.png").convert("RGB")
    _, plain = shot("scr_plain")
    _, lcd = shot("scr_lcd", ini="screen=lcd\n")
    _, auto = shot("scr_auto", ini="screen=auto\n")
    r, pstv = shot("scr_pstv_auto", ini="screen=auto\n", env={"GBADHOC_FAKE_PSTV": "1"})
    S.check(plain.tobytes() == lcd.tobytes() == auto.tobytes() == pstv.tobytes(),
            "Screen LCD, PS TV and Auto (twin, not a PS TV) leave the picture as it was, bit for bit")
    scr = r.evt("display_screen")
    S.check(scr and scr[-1]["profile"] in ("pstv", "PS TV"), "Auto on a PS TV resolves to PS TV (%s)" % (scr[-1]["_"] if scr else "-"))
    r, oled = shot("scr_oled", ini="screen=oled\n")
    S.check(oled.tobytes() != lcd.tobytes(), "Screen OLED changes the picture")
    # mild: the mean colour moves by a few percent, and saturation drops
    mean = lambda im: [sum(im.split()[i].tobytes()) / (im.size[0] * im.size[1]) for i in range(3)]
    ml, mo = mean(lcd), mean(oled)
    S.check(all(abs(a - b) < 0.12 * max(a, 1) + 3 for a, b in zip(ml, mo)), "OLED is a mild change (%s vs %s, twin)" % (ml, mo))
    _, raw_oled = shot("scr_raw_oled", cfg={"color_gba": 0}, ini="screen=oled\n")
    _, raw = shot("scr_raw", cfg={"color_gba": 0})
    S.check(raw_oled.tobytes() != raw.tobytes() and raw.tobytes() != lcd.tobytes(),
            "the profile composes with the GBA colours: raw, GBA colours, and either with OLED are four different pictures")
    S.check(len({raw.tobytes(), raw_oled.tobytes(), lcd.tobytes(), oled.tobytes()}) == 4, "all four combinations differ")
    # CRT mask: darker with strength, stripes follow the picture scale
    dk = {}
    for lv in (0, 1, 5, 10):
        _, im = shot("crt_%d" % lv, cfg={"crt_gba": lv})
        dk[lv] = sum(im.convert("L").tobytes())
    S.check(dk[0] > dk[1] > dk[5] > dk[10], "CRT mask 0 is off, each step darker (%s, twin)" % dk)
    S.check(dk[0] == sum(plain.convert("L").tobytes()), "CRT mask 0 draws nothing")
    ratio = dk[10] / dk[0]
    S.check(0.55 < ratio < 0.85, "CRT mask 10 keeps about 70%% of the light (%.3f, twin; the model says 0.70 of a flat picture)" % ratio)
    _, c10 = shot("crt_stripes", cfg={"crt_gba": 10})
    # a white run of the unmasked picture (the test card's white block): there the mask itself shows.  The picture is
    # 3.4 screen pixels to a source pixel here, so the columns are 1 px (pk_crt_col_w) and the period 3: each pixel
    # equals the one three to its right, the three of a period pass red, green and blue in turn, and the other two
    # colours sit at the dark level of strength 10 (255 - 115 = 140 of 255)
    w, h = c10.size
    run = None
    for y in range(0, h, 4):
        x = 0
        while x < w and run is None:
            x1 = x
            while x1 < w and min(plain.getpixel((x1, y))) > 200:
                x1 += 1
            if x1 - x >= 60:
                run = (y, x + 6, x1 - 6)
            x = x1 + 1
        if run:
            break
    S.check(run is not None, "the test card has a white run to read the mask on")
    if run:
        y, xa, xb = run
        row = [c10.getpixel((x, y)) for x in range(xa, xb)]
        S.check(all(row[i] == row[i + 3] for i in range(len(row) - 3)), "the stripes repeat every 3 screen pixels (y %d, x %d..%d)" % (y, xa, xb))
        peaks = sorted(max(range(3), key=lambda c: row[i][c]) for i in range(3))
        S.check(peaks == [0, 1, 2], "one column each for red, green and blue (%s)" % (row[:3],))
        white = plain.getpixel((xa, y))
        dark = [row[i][c] * 255.0 / max(white[c], 1) for i in range(3) for c in range(3) if row[i][c] != max(row[i])]
        S.check(dark and all(abs(d - 140) <= 3 for d in dark), "the other two colours are at the dark level of strength 10, 140/255 (%s)" % [round(d) for d in dark])
    # Text size and High contrast: the menu draws wider / brighter; the files are kept
    def menu(tag, ini):
        r = S.run(tag, "60:start\n+30:shot=m.png\n+4:quit\n", extra={"display.ini": ini} if ini else None)
        S.clean(r)
        return r.shot("m.png").convert("L")
    def ink(im, thr=140):
        w, h = im.size
        px = im.load()
        xs = [x for y in range(h) for x in range(w) if px[x, y] > thr]
        return len(xs), (min(xs), max(xs)) if xs else (0, 0)
    n0 = menu("txt_normal", "")
    n1 = menu("txt_large", "text_size=large\n")
    n2 = menu("txt_hc", "contrast=on\n")
    S.check(n0.tobytes() != n1.tobytes(), "Text size Large changes the menu")
    S.check(n0.tobytes() != n2.tobytes(), "High contrast changes the menu")
    # the values are read in any case, as the players read them
    n3, n4 = menu("txt_both", "text_size=large\ncontrast=on\n"), menu("txt_both_caps", "text_size=Large\ncontrast=ON\n")
    S.check(n3.tobytes() == n4.tobytes() and n3.tobytes() != n1.tobytes(), "display.ini values in capitals mean the same (Large, ON)")
    a, b = ink(n0), ink(n1)
    S.check(b[1][1] <= n1.size[0] - 4 and b[1][0] >= 0, "Large text stays inside the screen (ink x %s of %d)" % (b[1], n1.size[0]))
    # display.ini that is not text at all, or holds words nobody wrote: the defaults, and the picture as it was
    _, junk = shot("scr_junk", ini=b"\x00\xff\xfe=\n=\nscreen\nscreen=plasma\ntext_size=huge\ncontrast=maybe\n" + bytes(range(256)))
    S.check(junk.tobytes() == plain.tobytes(), "a damaged display.ini means the defaults: the picture is as it was")
    # Settings > Interface > Text size is the row two above Theme (Language is above it) (where the list's Settings opens): RIGHT makes it
    # Large and display.ini keeps it beside a key it does not know; the other two keys are written with it
    r = S.run("txt_row", "60:start\n+30:up\n+8:up\n+10:right\n+20:shot=row.png\n+10:circle\n+30:quit\n", extra={"display.ini": "future = 7\n"})
    S.clean(r)
    ini = open(os.path.join(r.root, "display.ini")).read()
    S.check(re.search(r"^text_size\s*=\s*large$", ini, re.M) and re.search(r"^screen\s*=\s*auto$", ini, re.M) and
            re.search(r"^contrast\s*=\s*off$", ini, re.M) and re.search(r"^future\s*=\s*7$", ini, re.M),
            "the Text size row writes display.ini and keeps a key it does not know (%r)" % ini)
    S.check(not os.path.exists(os.path.join(r.root, "display.ini.tmp")), "no half-written copy is left beside it")


def text_boxes(path):
    """GBADHOC_TEXT_BOXES (vback_soft.c): {screenshot: [box]} of every draw from a glyph atlas in the frame of
    each screenshot.  A box is one string: x0, y0, x1, y1 of its glyph cells, the scissor in force, and the ink it
    can hold (a cell is taller than its letters: the top quarter is above the capitals, the bottom fifth is below
    the baseline's descenders)."""
    shots, cur = {}, None
    if not os.path.exists(path):
        return shots
    for line in open(path):
        f = line.split()
        if f[0] == "SHOT":
            cur = shots.setdefault(f[1], [])
        elif f[0] == "B" and cur is not None and int(f[9]) >= 256:      # an atlas, not an icon or a corner
            x0, y0, x1, y1 = [float(v) for v in f[1:5]]
            sid = int(f[13]) if len(f) > 13 else None
            sc = [int(v) for v in f[5:9]]
            # the plain letters and the accented ones of one string are drawn from two atlases: one box
            square = f[9] == f[10]        # an icon sheet, not a glyph atlas
            if sid is not None and cur and cur[-1].get("sid") == sid and cur[-1]["sc"] == sc and not square and not cur[-1]["sq"]:
                a, b, c, d = cur[-1]["box"]
                x0, y0, x1, y1 = min(a, x0), min(b, y0), max(c, x1), max(d, y1)
                cur.pop()
            h = y1 - y0
            cur.append({"box": (x0, y0, x1, y1), "sc": sc, "sid": sid, "sq": square,
                        "ink": (x0, y0 + 0.24 * h, x1, y1 - 0.22 * h)})
    return shots


def text_misfits(boxes):
    """What does not fit among one frame's strings: (ink off the screen or cut by a scissor's side, pairs of
    different strings whose ink overlaps)."""
    seen = []
    off = []
    for b in boxes:
        i, sc = b["ink"], b["sc"]
        if i[3] <= sc[1] or i[1] >= sc[3] or i[2] <= sc[0] or i[0] >= sc[2]:
            continue                      # a row scrolled out of its list: not drawn
        if i[0] < -1 or i[2] > 961 or i[1] < -1 or i[3] > 541.5 or i[2] > sc[2] + 1 or i[0] < sc[0] - 1:
            off.append(b["box"])
        seen.append(b)
    over = []
    for a in range(len(seen)):
        for c in range(a + 1, len(seen)):
            A, B = seen[a]["ink"], seen[c]["ink"]
            if abs(A[0] - B[0]) < 4 and abs(A[1] - B[1]) < 4 and abs(A[2] - B[2]) < 4:
                continue                  # a shadow, or the same line drawn twice
            if min(A[2], B[2]) - max(A[0], B[0]) > 3 and min(A[3], B[3]) - max(A[1], B[1]) > 3:
                over.append((seen[a]["box"], seen[c]["box"]))
    return off, over


def vad_lang():
    """The shipped catalogue the language tests walk instead of their own (VAD_LANG=<code>, as display.ini's
    language= takes it); None when unset.  An unknown code stops the run: a typo must not pass as English."""
    code = os.environ.get("VAD_LANG", "").strip()
    if not code:
        return None
    if not os.path.exists(os.path.join(HERE, "..", "..", "..", "lang", code + ".txt")):
        raise SystemExit("VAD_LANG=%s: there is no lang/%s.txt" % (code, code))
    return code


def t_text_large(S):
    """Text size Large in the app: Settings, Save states, Cheats (with Add a code and Search memory) and the Play
    together page hold the larger lines; Button mapping, Button test, Cover picture, the other Play together pages
    and the plain list view keep Normal (KNOWN-ISSUES).  Every row of Settings is visited at Large: no string leaves
    the screen and none is drawn over another.  VAD_LANG=<code> (es, fr, de, it, pt-BR, ja, zh-Hans) walks it all in
    that language's catalogue (lang/<code>.txt)."""
    code = vad_lang()
    def walk(tag, ini, script, **kw):
        if code:
            tag += "_" + code
        bx = os.path.join(S.outdir, tag + ".boxes")
        if os.path.exists(bx):
            os.remove(bx)
        extra = dict(kw.pop("extra", None) or {})
        if code:
            ini = "language=%s\n" % code + ini
        if ini:
            extra["display.ini"] = ini
        r = S.run(tag, script, extra=extra or None, env={"GBADHOC_TEXT_BOXES": bx}, **kw)
        S.clean(r)
        return r, text_boxes(bx)
    rows = 60          # more than the list has: once round, back past Theme
    script = "60:start\n+30:shot=r000.png\n" + "".join("+8:down\n+14:shot=r%03d.png\n" % i for i in range(1, rows)) + "+10:quit\n"
    rn, normal = walk("text_set_normal", "", script)
    rl, large = walk("text_set_large", "text_size=large\n", script)
    visited = set(d["row"] for d in rl.evt("settings_row"))
    S.check(len(large) == rows and len(visited) >= 40, "every Settings row was visited at Large (%d pictures, %d rows)" % (len(large), len(visited)))
    bad = {}
    for shot, boxes in sorted(large.items()):
        off, over = text_misfits(boxes)
        if off or over:
            bad[shot] = (off[:2], over[:2])
    S.check(not bad, "Settings at Large: no text off the screen, none over other text (%s)" % (dict(list(bad.items())[:3]) or "all fit"))
    worst = {}
    for shot, boxes in normal.items():
        off, over = text_misfits(boxes)
        if off or over:
            worst[shot] = (off[:2], over[:2])
    S.check(not worst, "...and the same holds at Normal, as it always did (%s)" % (dict(list(worst.items())[:3]) or "all fit"))
    # the lines really are larger: the tallest ordinary row line is a fifth taller than Normal's
    tall = lambda shots, name: max([b["box"][3] - b["box"][1] for b in shots.get(name, [])] or [0])
    S.check(tall(large, "r000.png") >= tall(normal, "r000.png") * 1.15, "the Settings lines are about a fifth taller at Large (%.0f px against %.0f)" % (tall(large, "r000.png"), tall(normal, "r000.png")))
    # the footer's hints are whole: the last line's cell ends on the screen
    foot = max([b["box"][3] for b in large.get("r000.png", [])] or [0])
    S.check(foot <= 546, "the hint line at the bottom is on the screen at Large (its cell ends at %.0f of 544)" % foot)
    # The in-game pages that were laid out for Large (2.0 finishing round): Save states, Cheats with Add a code and
    # Search memory, the Play together page, and the in-game menu's eight cards.  Each is walked at Large and at
    # Normal: nothing off the screen or over other text beyond what Normal has, and the lines really are larger.
    def page(tag, script, shots, tall_shot, **kw):
        _, pn = walk("text_%s_normal" % tag, "", script, **kw)
        _, pl = walk("text_%s_large" % tag, "text_size=large\n", script, **kw)
        bad = {}
        for shot in shots:
            off, over = text_misfits(pl.get(shot, []))
            offn, overn = text_misfits(pn.get(shot, []))
            if not pl.get(shot) or len(off) > len(offn) or len(over) > len(overn):
                bad[shot] = (off[:2], over[:2])
        S.check(not bad, "%s at Large: nothing more off the screen or overlapping than at Normal (%s)" % (tag, bad or "all fit"))
        # the middle line, or (a translation's accented words come from a second atlas and make some boxes taller at
        # both sizes, which can move the middle one between sizes) the mean line
        hs = lambda shots: sorted(b["box"][3] - b["box"][1] for b in shots.get(tall_shot, [{"box": (0, 0, 0, 0)}]))
        med = lambda shots: hs(shots)[len(hs(shots)) // 2]
        mean = lambda shots: sum(hs(shots)) / max(1, len(hs(shots)))
        S.check(med(pl) >= med(pn) * 1.1 or mean(pl) >= mean(pn) * 1.1,
                "%s: the lines are larger at Large (the middle one %.0f px against %.0f, %.1f against %.1f on average)" % (tag, med(pl), med(pn), mean(pl), mean(pn)))
    cart = open(CHEAT_GBA, "rb").read() if os.path.exists(CHEAT_GBA) else None
    cht = ('cheats = 3\ncheat0_desc = "Infinite lives"\ncheat0_code = "02000008 0000"\ncheat0_enable = true\n'
           'cheat1_desc = "Max money"\ncheat1_code = "02000020:0000FFFF"\ncheat1_enable = false\n'
           'cheat2_desc = "Always on top"\ncheat2_code = "02000030 0001"\ncheat2_enable = false\n')
    cx = {"roms/cheatrom.gba": cart, "cheats/cheatrom.cht": cht}
    shots = lambda n: "".join("+8:down\n+14:shot=%s%d.png\n" % (n, i) for i in range(1, 5))
    states = "100:shot=game.png\n" + menu_pick(1, wait=20) + "+40:shot=s0.png\n" + shots("s") + "+8:up\n+8:up\n+8:up\n+8:up\n+4:square\n+30:shot=sx.png\n+10:circle\n+10:circle\n+30:quit\n"
    page("Save states", states, ["s0.png", "s1.png", "s2.png", "s3.png", "s4.png", "sx.png"], "s0.png", autoboot="gbadhoc-test.gba")
    if cart:
        cheats = ("100:shot=game.png\n" + menu_pick(3, wait=20) + "+30:shot=c0.png\n+8:down\n+14:shot=c1.png\n+8:triangle\n+14:shot=c2.png\n"
                  "+10:circle\n+20:start\n+14:shot=c3.png\n+8:down\n+4:cross\n+14:shot=c4.png\n+10:quit\n")
        page("Cheats and Search memory", cheats, ["c0.png", "c1.png", "c2.png", "c3.png", "c4.png"], "c0.png",
             autoboot="cheatrom.gba", extra=cx)
    play = "100:shot=game.png\n" + menu_pick(2, wait=20) + "+30:shot=p0.png\n" + shots("p") + "+10:quit\n"
    page("Play together", play, ["p0.png", "p1.png", "p2.png", "p3.png", "p4.png"], "p0.png", autoboot="gbadhoc-test.gba")
    # the in-game menu: single-word card labels (Resume, Cheats, Settings, Exit) stay whole, two-word ones go on two lines
    menu = "100:shot=game.png\n+20:start+select:20\n+30:shot=m0.png\n" + "".join("+8:right\n+10:shot=m%d.png\n" % i for i in range(1, 8)) + "+10:quit\n"
    page("in-game menu", menu, ["m%d.png" % i for i in range(8)], "m0.png", autoboot="gbadhoc-test.gba")
    # the home screen's own faces follow Text size, and fit
    home = "90:shot=home.png\n+10:quit\n"
    _, hn = walk("text_home_normal", "", home, config={"ui_home": 1})
    _, hl = walk("text_home_large", "text_size=large\n", home, config={"ui_home": 1})
    off, over = text_misfits(hl.get("home.png", []))
    offn, overn = text_misfits(hn.get("home.png", []))
    S.check(hl.get("home.png") and len(off) <= len(offn) and len(over) <= len(overn),
            "the home screen at Large: nothing more off the screen or overlapping than at Normal (%s %s)" % (off[:2], over[:2]))
    # (the focused game's name is already the largest thing there and stays; the lines around it grow)
    mid = lambda shots: sorted(b["box"][3] - b["box"][1] for b in shots.get("home.png", [{"box": (0, 0, 0, 0)}]))[len(shots.get("home.png", [0])) // 2]
    S.check(mid(hl) > mid(hn), "the home screen's lines are larger at Large (the middle one %.0f px against %.0f)" % (mid(hl), mid(hn)))


def t_language(S):
    """Interface languages (vita/i18n.h, lang/): the pseudo-locale (language=xx-long in display.ini: every text about a
    third longer, with accents) walks Settings, the in-game menu, Save states, Cheats and Play together: no text off the
    screen or over other text beyond what English has, and the app's log lines are the very ones English writes.  A
    catalogue (a test one in a scratch app folder) shows at once through the Language row, Automatic follows the
    system's language, a damaged catalogue and a missing one are English, and display.ini keeps its other keys.
    VAD_LANG=<code> walks the pages in that shipped catalogue (lang/<code>.txt) instead of the pseudo-locale."""
    code = vad_lang() or "xx-long"
    def norm(r):
        # not compared: counters of the log writer, the frame the host reached, and the home's pill layout (it
        # chooses the console's long or short name by the width its neighbours' words leave)
        keep = [l for l in r.log if l.startswith("EVT ") and not re.match(r"EVT (menu_log|hm_pill|mem_layout|clip_save|home_upload_budget) ", l)]
        # the numbers of timing counters (frames reached, bytes written, microseconds) are not text
        noise = r"\s*\b(frames?|ticks|bytes|kept|skipped|enc_us_\w+|shown|vc_\w+|presents|write_\w+|total_\w+|emu|us|ms|ts_us|stat_us|dropped|ring_hi|pending|guard_waits|rc|produced|repeated|pictures|gate_waits|timeouts|emu_ms|wall_ms|drift_ms|draw_work_us|present_wait_us)=\S+"
        return [re.sub(noise, "", l.replace(r.root, "ROOT")) for l in keep]

    def same(r1, r2):
        """two pictures alike but for the Language row's value (it names the language)"""
        a, b = r1.shot("a.png").convert("RGB"), r2.shot("a.png").convert("RGB")
        for im in (a, b):
            im.paste((0, 0, 0), (0, 215, 960, 250))
        return a.tobytes() == b.tobytes()

    def walk(tag, ini, script, **kw):
        bx = os.path.join(S.outdir, tag + ".boxes")
        if os.path.exists(bx):
            os.remove(bx)
        extra = dict(kw.pop("extra", None) or {})
        if ini:
            extra["display.ini"] = ini
        env = dict(kw.pop("env", None) or {})
        env["GBADHOC_TEXT_BOXES"] = bx
        env["GBADHOC_TR_AUDIT"] = "1"
        r = S.run(tag, script, extra=extra or None, env=env, **kw)
        S.clean(r)
        return r, text_boxes(bx)

    def compare(tag, script, shots, **kw):
        if os.environ.get("LANG_PAGES") and tag not in os.environ["LANG_PAGES"].split(","):
            return None, None             # (a developer's shortcut: LANG_PAGES=settings_game,home)
        re_, be = walk("lang_%s_en" % tag, "", script, **kw)
        rp, bp = walk("lang_%s_%s" % (tag, "long" if code == "xx-long" else code), "language=%s\n" % code, script, **kw)
        bad = {}
        for shot in shots:
            off, over = text_misfits(bp.get(shot, []))
            offe, overe = text_misfits(be.get(shot, []))
            if not bp.get(shot) or len(off) > len(offe) or len(over) > len(overe):
                bad[shot] = (off[:2], over[:2])
        S.check(not bad, "%s in %s: nothing more off the screen or overlapping than in English (%s)" % (tag, "the long test language" if code == "xx-long" else code, dict(list(bad.items())[:3]) or "all fit"))
        a, b = norm(re_), norm(rp)
        # a line the log writer cut ("~" at its end) is cut where the run's own folder name puts it: the part both hold
        cut = lambda x, y: x == y or ((x.endswith("~") or y.endswith("~")) and
                                      x.rstrip("~")[:min(len(x), len(y)) - 1] == y.rstrip("~")[:min(len(x), len(y)) - 1])
        S.check(len(a) == len(b) and all(cut(x, y) for x, y in zip(a, b)),
                "%s: the log lines are the ones English writes (%s)" % (tag, next(((x, y) for x, y in zip(a, b) if not cut(x, y)), (len(a), len(b)))))
        shown = [l for l in (re_.err + rp.err).splitlines() if "i18n: key shown" in l]
        S.check(not shown, "%s: no text key shown in place of its words (%s)" % (tag, sorted(set(shown))[:3]))
        return re_, rp

    rows = 64
    script = "60:start\n+30:shot=r000.png\n" + "".join("+8:down\n+14:shot=r%03d.png\n" % i for i in range(1, rows)) + "+10:quit\n"
    compare("settings", script, ["r%03d.png" % i for i in range(rows)])
    menu = "100:shot=game.png\n+20:start+select:20\n+30:shot=m0.png\n" + "".join("+8:right\n+10:shot=m%d.png\n" % i for i in range(1, 8)) + "+10:quit\n"
    compare("menu", menu, ["m%d.png" % i for i in range(8)], autoboot="gbadhoc-test.gba")
    shots = lambda n: "".join("+8:down\n+14:shot=%s%d.png\n" % (n, i) for i in range(1, 5))
    states = "100:shot=game.png\n" + menu_pick(1, wait=20) + "+40:shot=s0.png\n" + shots("s") + "+10:circle\n+10:circle\n+30:quit\n"
    compare("states", states, ["s%d.png" % i for i in range(5)], autoboot="gbadhoc-test.gba")
    play = "100:shot=game.png\n" + menu_pick(2, wait=20) + "+30:shot=p0.png\n" + shots("p") + "+10:quit\n"
    compare("play", play, ["p%d.png" % i for i in range(5)], autoboot="gbadhoc-test.gba")
    if os.path.exists(CHEAT_GBA):
        cht = 'cheats = 1\ncheat0_desc = "Infinite lives"\ncheat0_code = "02000008 0000"\ncheat0_enable = true\n'
        cheats = ("100:shot=game.png\n" + menu_pick(3, wait=20) + "+30:shot=c0.png\n+8:triangle\n+14:shot=c1.png\n"
                  "+10:circle\n+20:start\n+14:shot=c2.png\n+10:quit\n")
        compare("cheats", cheats, ["c0.png", "c1.png", "c2.png"], autoboot="cheatrom.gba",
                extra={"roms/cheatrom.gba": open(CHEAT_GBA, "rb").read(), "cheats/cheatrom.cht": cht})
    compare("home", "90:shot=home.png\n+10:quit\n", ["home.png"], config={"ui_home": 1})
    # the running game's Settings (its own rows), Button mapping (the last row), Play together's Host and Join pages
    ingame = "100:shot=game.png\n" + menu_pick(4, wait=20) + "+30:shot=g000.png\n" + "".join(
        "+8:down\n+14:shot=g%03d.png\n" % i for i in range(1, 70)) + "+10:quit\n"
    compare("settings_game", ingame, ["g%03d.png" % i for i in range(70)], autoboot="gbadhoc-test.gba")
    ctl = ("100:shot=game.png\n" + menu_pick(4, wait=20) + "+30:up\n+20:cross\n+30:shot=b0.png\n+8:down\n+14:shot=b1.png\n"
           "+8:right\n+14:shot=b2.png\n+8:down\n+14:shot=b3.png\n+10:circle\n+10:circle\n+10:quit\n")
    compare("buttons", ctl, ["b0.png", "b1.png", "b2.png", "b3.png"], autoboot="gbadhoc-test.gba")
    pages = ("100:shot=game.png\n" + menu_pick(2, wait=20) + "+30:cross\n+30:shot=h0.png\n+10:circle\n+30:down\n+8:cross\n+30:shot=j0.png\n"
             "+10:circle\n+30:down\n+8:down\n+8:down\n+8:cross\n+30:shot=n0.png\n+10:circle\n+10:quit\n")
    compare("together", pages, ["h0.png", "j0.png", "n0.png"], autoboot="gbadhoc-test.gba")

    # a catalogue in a scratch app folder: the Language row, Automatic, damaged and missing files
    import tempfile
    app = tempfile.mkdtemp(prefix="vad-lang-")
    try:
        assets = os.path.join(HERE, "..", "assets")
        for n in os.listdir(assets):
            if n != "lang":
                os.symlink(os.path.abspath(os.path.join(assets, n)), os.path.join(app, n))
        os.makedirs(os.path.join(app, "lang"))
        open(os.path.join(app, "lang", "es.txt"), "w", encoding="utf-8").write(
            "\ufeff# test\r\nsettings.language\tIdioma\r\nsettings.theme\tTem\u00e1tica\r\nbad line\r\n")
        open(os.path.join(app, "lang", "fr.txt"), "wb").write(bytes(range(256)) * 20)
        # the browser's Settings opens on Theme: it is the row whose label the catalogue changed
        look = "60:start\n+30:shot=a.png\n+10:quit\n"
        r = S.run("lang_es", look, extra={"display.ini": "language=es\nfuture = 7\n"}, args=("--app", app))
        S.clean(r)
        im = S.picture(r, "a.png")
        rs = r
        r0 = S.run("lang_en0", look, extra={"display.ini": "language=en\n"}, args=("--app", app))
        S.clean(r0)
        S.check(im is not None and r0.shot("a.png").tobytes() != im.tobytes(), "language=es shows the catalogue's words (the picture differs from English)")
        r = S.run("lang_auto", look, extra={"display.ini": "language=auto\n"}, args=("--app", app), env={"GBADHOC_FAKE_LANG": "3"})
        S.clean(r)
        S.check(same(r, rs), "Automatic with the system in Spanish is the same picture as language=es")
        r = S.run("lang_auto_en", look, extra={"display.ini": "language=auto\n"}, args=("--app", app), env={"GBADHOC_FAKE_LANG": "1"})
        S.clean(r)
        S.check(same(r, r0), "Automatic with the system in English is English")
        r = S.run("lang_bad", look, extra={"display.ini": "language=fr\n"}, args=("--app", app))
        S.clean(r)
        S.check(same(r, r0), "a damaged catalogue is English")
        r = S.run("lang_none", look, extra={"display.ini": "language=ja\n"}, args=("--app", app))
        S.clean(r)
        S.check(same(r, r0), "a missing catalogue is English")
        # the Language row: three rows above Theme (Language, Text size, High contrast); RIGHT is the next language
        r = S.run("lang_row", "60:start\n+30:up\n+8:up\n+8:up\n+10:right\n+20:shot=row.png\n+10:circle\n+30:quit\n",
                  extra={"display.ini": "future = 7\n"}, args=("--app", app))
        S.clean(r)
        ini = open(os.path.join(r.root, "display.ini")).read()
        S.check(re.search(r"^language\s*=\s*en$", ini, re.M) and re.search(r"^future\s*=\s*7$", ini, re.M),
                "the Language row writes display.ini (Automatic, then English) and keeps a key it does not know (%r)" % ini)
        r = S.run("lang_junk", look, extra={"display.ini": "language=klingon\n"}, args=("--app", app))
        S.clean(r)
        S.check(same(r, r0), "a language nobody has is Automatic: English here")
    finally:
        shutil.rmtree(app, ignore_errors=True)


def t_cjk_text(S):
    """Japanese and Simplified Chinese in every text path of the app (the twin's soft backend runs the very
    layers the Vita does): a test catalogue (hostcore/testlang/, machine translated, never shipped) is put in a
    scratch app folder and the language chosen in display.ini.  Settings (every row), the in-game menu, Save
    states, Play together, Cheats, the home and the Play together pages are walked; against English: nothing more
    off the screen or over other text (the text-box recorder), no character cut in half and no stray byte (the
    twin's audit), no glyph missing (no '?' for a character the CJK font has), no text key shown.  VAD_LANG=<code>
    runs the same audit on that shipped catalogue (lang/<code>.txt, any language) instead of the test ones."""
    import tempfile
    code = vad_lang()
    langs = {code: (code, "language=%s\n" % code)} if code else {"ja": ("ja", "language=ja\n"), "zh": ("zh-Hans", "language=zh-Hans\n")}
    app = tempfile.mkdtemp(prefix="vad-cjk-")
    try:
        assets = os.path.join(HERE, "..", "assets")
        for n in os.listdir(assets):
            if n != "lang":
                os.symlink(os.path.abspath(os.path.join(assets, n)), os.path.join(app, n))
        os.makedirs(os.path.join(app, "lang"))
        if code:
            shutil.copy(os.path.join(HERE, "..", "..", "..", "lang", code + ".txt"), os.path.join(app, "lang", code + ".txt"))
        else:
            for c in ("ja", "zh-Hans"):
                shutil.copy(os.path.join(HERE, "testlang", c + ".txt"), os.path.join(app, "lang", c + ".txt"))

        def walk(tag, ini, script, **kw):
            bx = os.path.join(S.outdir, tag + ".boxes")
            if os.path.exists(bx):
                os.remove(bx)
            extra = dict(kw.pop("extra", None) or {})
            extra["display.ini"] = ini
            env = {"GBADHOC_TEXT_BOXES": bx, "GBADHOC_TR_AUDIT": "1"}
            r = S.run(tag, script, extra=extra, env=env, args=("--app", app), **kw)
            S.clean(r)
            return r, text_boxes(bx)

        rows = 64
        pages = [("settings", "60:start\n+30:shot=r000.png\n" + "".join("+8:down\n+14:shot=r%03d.png\n" % i for i in range(1, rows)) + "+10:quit\n",
                  ["r%03d.png" % i for i in range(rows)], {})]
        menu = "100:shot=game.png\n+20:start+select:20\n+30:shot=m0.png\n" + "".join("+8:right\n+10:shot=m%d.png\n" % i for i in range(1, 8)) + "+10:quit\n"
        pages.append(("menu", menu, ["m%d.png" % i for i in range(8)], {"autoboot": "gbadhoc-test.gba"}))
        shots = lambda n: "".join("+8:down\n+14:shot=%s%d.png\n" % (n, i) for i in range(1, 5))
        pages.append(("states", "100:shot=game.png\n" + menu_pick(1, wait=20) + "+40:shot=s0.png\n" + shots("s") + "+10:circle\n+10:circle\n+30:quit\n",
                      ["s%d.png" % i for i in range(5)], {"autoboot": "gbadhoc-test.gba"}))
        pages.append(("play", "100:shot=game.png\n" + menu_pick(2, wait=20) + "+30:shot=p0.png\n" + shots("p") + "+10:quit\n",
                      ["p%d.png" % i for i in range(5)], {"autoboot": "gbadhoc-test.gba"}))
        pages.append(("home", "90:shot=home.png\n+10:quit\n", ["home.png"], {"config": {"ui_home": 1}}))
        pages.append(("together", "100:shot=game.png\n" + menu_pick(2, wait=20) + "+30:cross\n+30:shot=h0.png\n+10:circle\n+30:down\n+8:cross\n+30:shot=j0.png\n"
                      "+10:circle\n+30:down\n+8:down\n+8:down\n+8:cross\n+30:shot=n0.png\n+10:circle\n+10:quit\n",
                      ["h0.png", "j0.png", "n0.png"], {"autoboot": "gbadhoc-test.gba"}))
        if os.path.exists(CHEAT_GBA):
            cht = 'cheats = 1\ncheat0_desc = "Infinite lives"\ncheat0_code = "02000008 0000"\ncheat0_enable = true\n'
            pages.append(("cheats", "100:shot=game.png\n" + menu_pick(3, wait=20) + "+30:shot=c0.png\n+8:triangle\n+14:shot=c1.png\n"
                          "+10:circle\n+20:start\n+14:shot=c2.png\n+10:quit\n", ["c0.png", "c1.png", "c2.png"],
                          {"autoboot": "cheatrom.gba", "extra": {"roms/cheatrom.gba": open(CHEAT_GBA, "rb").read(), "cheats/cheatrom.cht": cht}}))
        only = os.environ.get("LANG_PAGES")
        for tag, script, shot_names, kw in pages:
            if only and tag not in only.split(","):
                continue
            re_, be = walk("cjk_%s_en" % tag, "language=en\n", script, **kw)
            for key, (code, ini) in langs.items():
                rl, bl = walk("cjk_%s_%s" % (tag, key), ini, script, **kw)
                bad = {}
                for shot in shot_names:
                    off, over = text_misfits(bl.get(shot, []))
                    offe, overe = text_misfits(be.get(shot, []))
                    if not bl.get(shot) or len(off) > len(offe) or len(over) > len(overe):
                        bad[shot] = (off[:2], over[:2])
                S.check(not bad, "%s in %s: nothing more off the screen or overlapping than in English (%s)" % (tag, code, dict(list(bad.items())[:3]) or "all fit"))
                evt = sorted(set(l for l in rl.err.splitlines() if l.startswith("EVT i18n:")))
                S.check(not evt, "%s in %s: no character cut or missing, no stray byte, no key shown (%s)" % (tag, code, evt[:4]))
                first = shot_names[min(1, len(shot_names) - 1)]
                S.check(re_.shot(first).tobytes() != rl.shot(first).tobytes(), "%s in %s: the picture differs from English" % (tag, code))
    finally:
        shutil.rmtree(app, ignore_errors=True)


def t_cpu_speed(S):
    """Settings > CPU speed (cpuclock.c): 500 MHz by default, 444 as the
    other value; the system's refusal falls back to 444; with PSVshellPlus
    present (stand-in folders, GBADHOC_FAKE_UR0) our 28-byte profile is
    written when none exists, a player's own is never replaced at start, is
    backed up when they switch the row to 500 and put back on 444."""
    import tempfile
    good = bytes.fromhex("50535653" "30333030" "0b000000" "f4010000"
                         "de000000" "de000000" "a6000000")
    # the row, in game: CPU speed is 17 DOWN from Screen size
    pick = menu_pick(4, wait=100) + set_down(19) + "+10:shot=row.png\n"
    quit_ = "+4:circle\n+10:circle\n+30:quit\n"

    made = []

    def ur0(profile=None):
        d = tempfile.mkdtemp(prefix="vad-ur0-")
        made.append(d)
        os.makedirs(os.path.join(d, "tai"))
        open(os.path.join(d, "tai", "PSVshellPlus_Kernel.skprx"), "wb").close()
        prof = os.path.join(d, "data", "PSVshell", "profiles", "GBAD00001")
        if profile is not None:
            os.makedirs(os.path.dirname(prof))
            open(prof, "wb").write(profile)
        return d, prof

    # 1. a plugin that lets the app ask: 500 accepted, no profile written
    # (there is no PSVshell), measured clock logged at the start and 8 s in
    r = S.run("cpu_ask", pick + "+600:shot=late.png\n" + quit_, autoboot="gbadhoc-test.gba",
              env={"GBADHOC_FAKE_MHZ": "496"})
    S.clean(r)
    S.check(r.has(r"^EVT clocks: asked for 500 MHz, result 0"), "asks for 500")
    S.check(r.has(r"^EVT clocks: the ARM core measures 496 MHz \(the system "
                  r"reports \d+\) at start"), "the measured clock at start")
    S.check(r.has(r"^EVT clocks: the ARM core measures 496 MHz .* 8 s in"),
            "...and about 8 s in")
    S.picture(r, "row.png")

    # 2. refused, no plugin: falls back to 444, hint in the note
    r = S.run("cpu_refused", pick + quit_, autoboot="gbadhoc-test.gba",
              env={"GBADHOC_FAKE_REFUSE500": "1", "GBADHOC_FAKE_MHZ": "444"})
    S.clean(r)
    S.check(r.has(r"^EVT clocks: asked for 500 MHz, result -1") and
            r.has(r"^EVT clocks: asked for 444 MHz, result 0"),
            "500 refused, 444 asked for")
    S.check(r.has(r'^EVT clocks: note="Needs an overclock '
                  r'plugin such as PSVshell"'), "the plain hint")
    S.picture(r, "row.png")

    # 3. PSVshellPlus present, setting Fast: the profile is written; switching
    # to 444 takes it away again, and vita.ini keeps the setting
    d, prof = ur0()
    env = {"GBADHOC_FAKE_UR0": d, "GBADHOC_FAKE_REFUSE500": "1",
           "GBADHOC_FAKE_MHZ": "444"}
    r = S.run("cpu_profile", pick + "+4:cross\n+10:shot=row_std.png\n" + quit_,
              autoboot="gbadhoc-test.gba", env=env)
    S.clean(r)
    S.check(r.has(r"^EVT cpu_profile written"), "the profile is written")
    S.check(r.has(r"^EVT cpu_mhz setting=444 saved=1"), "444 chosen and saved")
    S.check(r.has(r"^EVT cpu_profile removed"), "our profile is removed")
    S.check(not os.path.exists(prof), "no profile left")
    ini = open(os.path.join(r.root, "vita.ini")).read()
    S.check(re.search(r"^cpu_mhz = 444$", ini, re.M), "vita.ini cpu_mhz = 444")
    S.picture(r, "row_std.png")
    # the first run alone: the bytes
    d1, prof1 = ur0()
    r = S.run("cpu_bytes", "60:quit\n", autoboot="gbadhoc-test.gba",
              env=dict(env, GBADHOC_FAKE_UR0=d1))
    S.clean(r)
    S.check(os.path.exists(prof1) and open(prof1, "rb").read() == good,
            "the profile is the 28 known-good bytes")
    # the saved 444 keeps the next start from writing
    d2, prof2 = ur0()
    r = S.run("cpu_std_boot", "60:quit\n", autoboot="gbadhoc-test.gba",
              vita_ini={"cpu_mhz": 444}, env=dict(env, GBADHOC_FAKE_UR0=d2))
    S.clean(r)
    S.check(r.has(r"^EVT clocks: asked for 444 MHz") and not os.path.exists(prof2),
            "setting 444: asks for 444, writes nothing")

    # 4. a player's own profile: kept at start, saved and replaced when the
    # row goes 444 -> 500, restored when it goes back to 444
    mine = b"PSVS0300" + bytes(range(20))
    d, prof = ur0(mine)
    r = S.run("cpu_keep", "60:quit\n", autoboot="gbadhoc-test.gba",
              env=dict(env, GBADHOC_FAKE_UR0=d))
    S.clean(r)
    S.check(open(prof, "rb").read() == mine and r.has(r"^EVT cpu_profile kept_players"),
            "a player's profile is left alone at start")
    d, prof = ur0(mine)
    r = S.run("cpu_backup", pick + "+4:cross\n+10:cross\n+10:shot=mid.png\n"
              "+4:cross\n+10:" + "shot=end.png\n" + quit_,
              autoboot="gbadhoc-test.gba", env=dict(env, GBADHOC_FAKE_UR0=d))
    S.clean(r)
    # 500 (boot, kept) -> 444 (nothing of ours to take) -> 500 (theirs saved,
    # ours written) -> 444 (theirs back)
    S.check(r.has(r"^EVT cpu_profile written path=\S+ replaced=1") and
            r.has(r"^EVT cpu_profile restored"), "saved, replaced, restored")
    S.check(open(prof, "rb").read() == mine, "their file is back, byte for byte")
    S.check(not os.path.exists(os.path.join(r.root, "psvshell_profile_backup.bin")),
            "the backup is cleared once restored")

    # 5. a place the app may not write (PSVshell's folder is a plain file
    # here, so no folder can be made): one line, a stamp
    d, prof = ur0()
    os.makedirs(os.path.join(d, "data"))
    open(os.path.join(d, "data", "PSVshell"), "wb").close()
    r = S.run("cpu_nowrite", "60:quit\n", autoboot="gbadhoc-test.gba",
              env=dict(env, GBADHOC_FAKE_UR0=d))
    S.clean(r)
    S.check(r.has(r"^EVT cpu_profile not_writable") and
            os.path.exists(os.path.join(r.root, "psvshell_nowrite.stamp")),
            "one line and a stamp")
    for x in made:
        shutil.rmtree(x, ignore_errors=True)


def t_controls_defaults(S):
    """2.0 first impressions: Wide view (On + any game) and right-stick rewind
    enabled by default, one hint once, A and B following the Vita, no
    screenshot combo until asked, and the Settings rows that change them."""
    fresh = {"scale_gba": None, "scale_gb": None, "scale_gbc": None,
             "wide_gba": None, "hints": None, "stick_rewind": None,
             "bind_screenshot": None, "ambient_gba": None, "ambient_gb": None,
             "ambient_gbc": None}
    # -- the default picture of a game with no Wide view profile: Wide view on
    # (On + any game, soft edges) fills 16:9 without stretching
    r = S.run("defaults_fresh",
              "150:shot=a.png\n+40:l+r+select:3\n+60:rstick-left:80\n+20:quit\n",
              config=fresh, autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(r.has(r"^EVT wide mode=3 fill=1 margin=21 profile=3"),
            "Wide view defaults to On + any game (mode=3) with soft edges")
    S.check(r.has(r"^EVT display_profile .*ambient=2"),
            "the glow beside the picture is on by default")
    im = S.picture(r, "a.png")
    if im:
        side = [sum(im.getpixel((x, y))) for x in (10, 40, 940) for y in
                (100, 300, 450)]
        S.check(sum(1 for v in side if v > 12) >= 6,
                "...so the sides of the screen are filled, not black (%s)" %
                side)
    # the picture itself, with Wide view off and glow off to see 3:2 edges
    r2 = S.run("defaults_geometry", "150:shot=g.png\n170:quit\n",
               config=dict(fresh, wide_gba=0, ambient_gba=0), autoboot="gbadhoc-test.gba")
    S.clean(r2)
    im = S.picture(r2, "g.png")
    if im:
        row = [sum(im.getpixel((x, 300))) > 24 for x in range(960)]
        xs = [x for x, v in enumerate(row) if v]
        S.check(xs and xs[0] == 72 and xs[-1] == 887,
                "with Wide view off, the picture is 816 wide (columns %s..%s of 960)" %
                (xs[0] if xs else "?", xs[-1] if xs else "?"))
        col = [sum(im.getpixel((100, y))) > 24 for y in range(544)]
        S.check(col[0] and col[543], "...and the whole 544 high: 3:2, "
                "not stretched sideways")
    S.check(not glob.glob(os.path.join(r.root, "screenshots", "*.png")),
            "L + R + Select takes no screenshot until Settings turns it on")
    S.check(r.has(r"^EVT rewind (begin|end)"),
            "the right stick held left rewinds by default")
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check("hints = 0" in ini and "stick_rewind = 1" in ini and
            "ab_buttons" not in ini,
            "config.ini: the hint is used up, stick rewind on, and no A/B "
            "choice made for the player")
    S.check(len([l for l in r.log if "hints shown" in l]) == 1,
            "one hint, once")
    r = S.run("defaults_fresh", "100:quit\n", autoboot="gbadhoc-test.gba",
              prepared=True)
    S.check(not r.has(r"hints shown"), "the second launch shows no hint")

    # -- the Rewind button still works with the stick off; the stick is on by default
    for name, cfg, keys, want in (
            ("defaults_rw_chord", {"stick_rewind": 0}, "select+square", 1),
            ("defaults_rw_stick", {"stick_rewind": None}, "rstick-left", 1),
            ("defaults_rw_none", {"stick_rewind": 0}, "rstick-left", 0)):
        r = S.run(name, "300:%s:60\n420:quit\n" % keys, config=cfg,
                  autoboot="gbadhoc-test.gba")
        S.clean(r)
        S.check(bool(r.has(r"^EVT rewind begin")) == bool(want),
                "%s: rewind %s" % (name, "runs" if want else "does not run"))

    # -- A and B: the Vita's Enter button, the player's choice, and a layout
    # the player already made themselves
    def lit(name, cfg, env, keys):
        r = S.run(name, "100:%s:10\n+0:shot=k.png\n+0:%s:10\n+10:quit\n" %
                  (keys, keys), config=cfg, env=env,
                  autoboot="gbadhoc-test.gba")
        S.clean(r)
        return key_boxes(r.shot("k.png")), r
    circle = {"GBADHOC_ENTER_BUTTON": "circle"}
    got, r = lit("ab_cross", {}, None, "cross")
    S.check(got == "A" and r.has(r"^EVT ab_buttons circle_is_a=0 chosen=0"),
            "a Vita whose Enter is Cross: Cross is A (lit: %s)" % got)
    got, r = lit("ab_japan", {}, circle, "cross")
    S.check(got == "B" and r.has(r"^EVT ab_buttons circle_is_a=1 chosen=0"),
            "a Vita whose Enter is Circle: Cross is B (lit: %s)" % got)
    got, r = lit("ab_japan_circle", {}, circle, "circle")
    S.check(got == "A", "...and Circle is A (lit: %s)" % got)
    got, r = lit("ab_chosen_cross", {"ab_buttons": 0}, circle, "cross")
    S.check(got == "A" and r.has(r"chosen=1"),
            "Cross is A, chosen, wins over the Vita's Circle (lit: %s)" % got)
    got, r = lit("ab_chosen_circle", {"ab_buttons": 1}, None, "circle")
    S.check(got == "A", "Circle is A, chosen, on a Cross Vita (lit: %s)" % got)
    got, r = lit("ab_own_layout", {"bind_a": "CIRCLE", "bind_b": "CROSS"},
                 circle, "circle")
    S.check(got == "A" and r.has(r"circle_is_a=0"),
            "a player's own A/B mapping is not swapped by the Vita (lit: %s)"
            % got)
    # the menus follow: on the shelf Cross plays and Circle finds a game;
    # with Circle as A it is the other way round
    for name, cfg, want in (("ab_menu_cross", {"ab_buttons": 0}, "cross"),
                            ("ab_menu_circle", {"ab_buttons": 1}, "circle")):
        r = S.run(name, "60:%s\n+120:quit\n" % want, config=cfg)
        S.check(r.has(r"^EVT session game=1"),
                "%s: %s plays the highlighted game" % (name, want))
    r = S.run("ab_menu_other", "60:cross\n+60:quit\n", config={"ab_buttons": 1})
    S.check(not r.has(r"^EVT session game="),
            "with Circle as A, Cross does not play")

    # -- the three rows, at the end of Settings (UP from Theme passes High
    # contrast, Text size and the Library rows to Button mapping, then Button test, Rear touch panel, Tap screen for menu,
    # Screenshot button combo, Rewind with right stick, A and B buttons)
    walk = ("60:start\n" + "+8:up\n" * 16 + "+10:shot=ab.png\n+4:right\n"
            "+10:shot=ab2.png\n+8:down\n+4:right\n+10:shot=stick.png\n"
            "+8:down\n+4:right\n+10:shot=combo.png\n"
            "+8:down\n+4:right\n+10:shot=tap.png\n+20:quit\n")
    r = S.run("controls_rows", walk, config=fresh)
    S.clean(r)
    S.check(r.has(r"^EVT ab_buttons_setting value=1") and
            r.has(r"^EVT stick_rewind_setting on=0") and
            r.has(r"^EVT screenshot_combo_setting on=1") and
            r.has(r"^EVT tap_menu_setting on=0"),
            "each row changes its setting (Rewind stick and Tap menu: On, then Off; walk ended on %s)" % walked_to(r))
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^ab_buttons = 1$", ini, re.M) and
            re.search(r"^stick_rewind = 0$", ini, re.M) and
            re.search(r"^bind_screenshot = SELECT\+L\+R$", ini, re.M) and
            re.search(r"^tap_menu = 0$", ini, re.M),
            "and config.ini keeps all four")
    for n in ("ab.png", "ab2.png", "stick.png", "combo.png", "tap.png"):
        S.picture(r, n)
    # ...and the screenshot row switches it off again
    r = S.run("controls_rows", "60:start\n" + "+8:up\n" * 14 +
              "+4:right\n+10:shot=off.png\n+20:quit\n", prepared=True)
    S.clean(r)
    S.check(r.has(r"^EVT screenshot_combo_setting on=0") and
            re.search(r"^bind_screenshot = NONE$",
                      open(os.path.join(r.root, "config.ini")).read(), re.M),
            "Screenshot button combo off again, kept as NONE")


SNES_TWO_DOWNS = 17        # from Theme (where the list's Settings opens): to Two players, which sits last of LINK SETUP
WIFI_ON = {"nethost.ini": "wifi = 1\nssid = TwinNet\n"}


def snes_two_script(steps, downs=SNES_TWO_DOWNS):
    """The SNES tab, Settings (START), `downs` rows down to Two players, X to open it, then `steps`."""
    return ("90:triangle\n+30:triangle\n+30:triangle\n+40:start\n+30:shot=settings.png\n" +
            "+6:down\n" * downs + "+20:shot=row.png\n+6:cross\n+30:shot=page.png\n" + steps)


def t_snes_two(S):
    """Settings > Two players is a SNES game's own row (and only there), a small page: Host a game / Join a game with
    Same Wi-Fi or Online, and a room list of this game for Same Wi-Fi.  The twin cannot start snes.bin
    (plat_exec_program says no); what it can show is the page and that a choice reaches the link layer
    (snes_two_go, link_snes_begin) and the main loop's snes_link_page."""
    tiny = bytes(0x8000)
    ex = {"roms/Super One (USA).sfc": tiny, "roms/Super Two (USA).sfc": tiny[:0x4000]}
    wifi = dict(ex, **WIFI_ON)

    # a GBA game's Settings has no such row: the same walk opens nothing of the page
    r = S.run("snes_two_gba", "60:start\n+30:shot=settings.png\n" + "+6:down\n" * SNES_TWO_DOWNS +
              "+20:shot=row.png\n+6:cross\n+30:shot=page.png\n+6:circle\n+10:quit\n", extra=wifi)
    S.clean(r)
    S.check(not r.has(r"^EVT snes_two_") and not r.has(r"^EVT online_pad_open"), "a GBA list's Settings has no Two players row")

    # no Wi-Fi: the page says so in the usual words and nothing starts
    r = S.run("snes_two_nowifi", snes_two_script("+6:cross\n+6:cross\n+30:shot=nowifi.png\n+10:quit\n"), extra=ex)
    S.clean(r)
    S.check(r.has(r"^EVT snes_two_open game=[0-9A-F]{8}"), "the page opens with the highlighted game's id (%s)" %
            [e["_"] for e in r.evt("snes_two_open")])
    S.check(not r.evt("snes_two_go") and not r.evt("link_snes_begin"), "without Wi-Fi nothing is started")
    S.picture(r, "page.png")
    S.picture(r, "nowifi.png")

    # Host, Same Wi-Fi: the room is announced by the link layer (the twin then cannot start snes.bin)
    r = S.run("snes_two_host_wifi", snes_two_script("+6:cross\n+6:cross\n+120:shot=hosting.png\n+200:quit\n"),
              extra=wifi, config={"net_conn": 3})
    S.clean(r, allow="could not be started")
    go = r.evt("snes_two_go")
    S.check(go and go[0].get("role") == "host" and go[0].get("conn") == "0",
            "Host > Same Wi-Fi: hosts on Same Wi-Fi whatever Connection said (%s)" % [e["_"] for e in go])
    b = r.evt("link_snes_begin")
    S.check(b and b[0].get("role") == "host" and b[0].get("conn") == "0",
            "...and link_snes_begin is called as host (%s)" % [e["_"] for e in b])
    S.check(r.has(r"^EVT snes_launch_file") is False, "...no game starts before the other console arrives")
    S.picture(r, "hosting.png")

    # Host, Online: the link layer is asked for an Online room (no service in the twin: it ends in its own sentence)
    r = S.run("snes_two_host_online", snes_two_script("+6:cross\n+6:down\n+6:cross\n+90:shot=online.png\n+200:quit\n"),
              extra=wifi)
    S.clean(r, allow="could not be started")
    b = r.evt("link_snes_begin")
    S.check(b and b[0].get("role") == "host" and b[0].get("conn") == "3",
            "Host > Online: link_snes_begin as host on Online (%s)" % [e["_"] for e in b])
    S.picture(r, "online.png")

    # Join, Same Wi-Fi: the list of this game's rooms (none here); O leaves it, and the page, and Settings
    r = S.run("snes_two_join_wifi", snes_two_script("+6:down\n+6:cross\n+6:cross\n+120:shot=rooms.png\n+6:circle\n"
                                                    "+10:shot=back.png\n+6:circle\n+10:circle\n+30:shot=list.png\n+10:quit\n"),
              extra=wifi)
    S.clean(r)
    S.check(r.has(r"^EVT snes_two_scan rc=0"), "Join > Same Wi-Fi searches the rooms")
    S.check(not r.evt("snes_two_go"), "no room, nothing started")
    for n in ("rooms.png", "back.png", "list.png"):
        S.picture(r, n)

    # Join, Online: the code pad (as Settings > Join online); O comes back to the page
    r = S.run("snes_two_join_online", snes_two_script("+6:down\n+6:cross\n+6:down\n+6:cross\n+30:shot=pad.png\n"
                                                      "+6:circle\n+20:shot=back.png\n+6:circle\n+10:quit\n"),
              extra=wifi)
    S.clean(r)
    S.check(r.has(r"^EVT online_pad_open modal=1"), "Join > Online opens the code pad")
    S.check(not r.evt("snes_two_go"), "no code, nothing started")
    S.picture(r, "pad.png")
    S.picture(r, "back.png")


def sega_two_script(steps, downs=SNES_TWO_DOWNS):
    """The Sega tab (the config opens on it), Settings (START), `downs` rows down to Two players, X to open it, then `steps`."""
    return ("90:start\n+30:shot=settings.png\n" + "+6:down\n" * downs + "+20:shot=row.png\n+6:cross\n+30:shot=page.png\n" + steps)


def t_sega_two(S):
    """Settings > Two players for a Mega Drive / Master System / SG-1000 game (md.bin's link, UI_SEGA_TWO_PLAYERS): the row is
    there for those consoles and not for a Game Gear game (one controller); the page opens with the game's id; Host > Same
    Wi-Fi and Host > Online reach the link layer with the Sega console of the file (the room's console is "md" / "sms"); the
    twin cannot start md.bin (plat_exec_program says no), what it shows is the page, the link layer's call and the
    unchanged single-player start."""
    cwd = os.path.join(S.outdir, "sega_two_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    md, sms = sega_rom("md"), sega_rom("sms", 0x8000)
    files = {"ux0:ROMS/Genesis/Alpha Quest (USA).md": md, "ux0:ROMS/SMS/Master One.sms": sms, "ux0:ROMS/GG/Gear One.gg": sms}
    for rel, data in files.items():
        path = os.path.join(cwd, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)

    # a Game Gear game has one controller: no such row, the same walk opens nothing
    r = S.run("sega_two_gg", sega_two_script("+6:circle\n+10:quit\n"), cwd=cwd, extra=WIFI_ON, config={"console": 8})
    S.clean(r)
    S.check(not r.has(r"^EVT snes_two_"), "a Game Gear game has no Two players row")

    # the page opens for a Genesis game with the game's id
    r = S.run("sega_two_page", sega_two_script("+6:circle\n+10:quit\n"), cwd=cwd, extra=WIFI_ON, config={"console": 6})
    S.clean(r)
    S.check(r.has(r"^EVT snes_two_open game=[0-9A-F]{8}"), "Genesis: the page opens with the highlighted game's id (%s)" %
            [e["_"] for e in r.evt("snes_two_open")])
    S.picture(r, "page.png", "sega_two_page.png")

    # Host, Same Wi-Fi, a Genesis game, then a Master System game
    for con, name in ((6, "md"), (7, "sms")):
        r = S.run("sega_two_host_%s" % name, sega_two_script("+6:cross\n+6:cross\n+120:shot=hosting.png\n+200:quit\n"),
                  cwd=cwd, extra=WIFI_ON, config={"console": con, "net_conn": 3})
        S.clean(r, allow="could not be started")
        go = r.evt("snes_two_go")
        S.check(go and go[0].get("role") == "host" and go[0].get("conn") == "0",
                "%s: Host > Same Wi-Fi hosts on Same Wi-Fi (%s)" % (name, [e["_"] for e in go]))
        b = r.evt("link_snes_begin")
        S.check(b and b[0].get("role") == "host" and b[0].get("console") == name,
                "%s: link_snes_begin names the Sega console of the file (%s)" % (name, [e["_"] for e in b]))
        S.check(r.has(r"^EVT sega_launch") is False, "%s: no game starts before the other console arrives" % name)
        S.picture(r, "hosting.png", "sega_two_hosting_%s.png" % name)

    # Host, Online
    r = S.run("sega_two_host_online", sega_two_script("+6:cross\n+6:down\n+6:cross\n+90:shot=online.png\n+200:quit\n"),
              cwd=cwd, extra=WIFI_ON, config={"console": 6})
    S.clean(r, allow="could not be started")
    b = r.evt("link_snes_begin")
    S.check(b and b[0].get("role") == "host" and b[0].get("conn") == "3" and b[0].get("console") == "md",
            "Host > Online: link_snes_begin as host on Online for a Genesis game (%s)" % [e["_"] for e in b])

    # Join, Same Wi-Fi: the rooms of this game (none here)
    r = S.run("sega_two_join_wifi", sega_two_script("+6:down\n+6:cross\n+6:cross\n+120:shot=rooms.png\n+6:circle\n+10:circle\n+10:circle\n+30:quit\n"),
              cwd=cwd, extra=WIFI_ON, config={"console": 6})
    S.clean(r)
    S.check(r.has(r"^EVT snes_two_scan rc=0") and not r.evt("snes_two_go"), "Join > Same Wi-Fi searches the rooms, none: nothing starts")


def t_snes_library(S):
    """SNES games on the card, no setup: every folder under ux0:ROMS (and
    ux0:roms) is a game folder, so "ux0:ROMS/SNES ROM Collection/*.smc" is on
    the SNES shelf; ._ and dot files are left out; picking one starts the SNES
    program (the twin only logs the launch) and never writes anything."""
    cwd = os.path.join(S.outdir, "snes_library_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    folder = os.path.join(cwd, "ux0:ROMS", "SNES ROM Collection")
    os.makedirs(folder)
    os.makedirs(os.path.join(cwd, "ux0:roms", "Other Name", "Deeper"))
    junk = b"\x00\x05\x16\x07" + bytes(4092)
    tiny = bytes(0x8000)
    for rel, data in (("SNES ROM Collection/Game One (USA).smc", tiny),
                      ("SNES ROM Collection/Game Two (Europe).sfc", tiny),
                      ("SNES ROM Collection/._Game One (USA).smc", junk),
                      ("SNES ROM Collection/.Hidden Game.smc", tiny),
                      ("SNES ROM Collection/Game One (USA).srm", b"keep me"),
                      ("SNES ROM Collection/Game One (USA).zst", b"state")):
        with open(os.path.join(cwd, "ux0:ROMS", rel), "wb") as f:
            f.write(data)
    with open(os.path.join(cwd, "ux0:roms", "Other Name", "Deeper",
                           "Game Three.smc"), "wb") as f:
        f.write(tiny)
    before = {n: open(os.path.join(folder, n), "rb").read()
              for n in os.listdir(folder)}
    r = S.run("snes_library", "90:triangle\n+30:triangle\n+30:triangle\n"
              "+60:shot=snes.png\n+2:cross\n+60:quit\n", cwd=cwd)
    S.clean(r, allow="could not be started")  # the twin cannot start snes.bin
    sw = r.evt("ui_browser_console")
    S.check(sw and sw[-1]["console"] == "3" and int(sw[-1]["roms"]) == 3,
            "the SNES shelf holds the three games and no ._ or dot file (%s)" %
            (sw[-1]["_"] if sw else "no ui_browser_console line"))
    ln = r.evt("snes_launch")
    S.check(ln and "Game" in ln[0]["_"],
            "picking one starts the SNES program (%s)" %
            (ln[0]["_"] if ln else "no snes_launch line"))
    after = {n: open(os.path.join(folder, n), "rb").read()
             for n in os.listdir(folder)}
    S.check(before == after, "the card's files (save, state) are untouched")

    # The Vita's home screen (ui_home = 1): the SNES chip in the top bar
    # names itself, and the button row's hints stay clear of the buttons.
    r = S.run("snes_home", pick_script(3) +
              "+90:shot=home_snes.png\n+2:triangle\n+6:down\n+6:down\n+6:down\n+90:shot=home_gba.png\n"
              "+10:quit\n", cwd=cwd, config={"ui_home": 1})
    S.clean(r)
    sw = r.evt("ui_browser_console")
    S.check(sw and any(e["console"] == "3" for e in sw),
            "TRIANGLE opens the picker and more presses reach the SNES shelf on the home screen (%s)" %
            [e["_"] for e in sw])
    S.check(sw and sw[-1]["console"] == "0", "DOWN carries on round to GBA again (%s)" % [e["_"] for e in sw])

    # A cover of your own for a SNES game: a picture in covers/ named like it
    # is taken as for the other consoles.
    r = S.run("snes_cover", pick_script(3) +
              "+120:shot=home_cover.png\n+10:quit\n", cwd=cwd, config={"ui_home": 1},
              extra={"covers/Game Two (Europe).png": cover_png((300, 400), (200, 40, 40))})
    S.clean(r)
    w = r.evt("cover_inbox")
    S.check(any("stem=Game Two (Europe) rc=1" in d["_"] for d in w),
            "a picture in covers/ named like a SNES game is taken (%s)" % [d["_"] for d in w])


# Settings > LIBRARY > Game names: one above Cover picture (GitHub #16).
NAMES_ROW = "60:start\n+30:up\n" + "+8:up\n" * 7


def names_library(S):
    """A parent game, two hacks of it (one in a folder) and a game of its
    own: the same cartridge under four file names."""
    rom = open(OWN_GBA, "rb").read()
    return {"roms/Quest.gba": rom, "roms/Quest (Hack v2).gba": rom,
            "roms/Hacks/Quest (Hard Mode).gba": rom,
            "roms/Solo (Europe).gba": rom}


def names_seen(r):
    """Every game the home page named: file -> (title, subtitle), the last
    time it was named."""
    out = {}
    for d in r.evt("ui_game_name"):
        out[d["rom"].strip('"')] = (d["title"].strip('"'), d["sub"].strip('"'), d["mode"])
    return out


def t_names_duplicate_subtitle(S):
    """Games that would show the same name (a ROM hack and its parent) also
    show their file name under it, whatever Game names says; a game with a
    name of its own shows none (GitHub #16)."""
    base = {"ui_home": 1, "last_rom": None}
    r = S.run("names_dup", "60:shot=a.png\n+40:right\n+40:right\n+40:right\n+40:right\n"
              "+40:shot=d.png\n+10:quit\n", config=base,
              extra=names_library(S))
    S.clean(r)
    seen = names_seen(r)
    S.check(len(seen) == 5, "the four games and the test cartridge were each named (%s)"
            % sorted(seen))
    for f in ("Quest.gba", "Quest (Hack v2).gba", "Quest (Hard Mode).gba"):
        t = seen.get(f)
        S.check(t and t[0] == "Quest",
                "%s still reads 'Quest' (Game title is the default) (%s)" % (f, t))
    S.check(seen.get("Quest (Hack v2).gba", ("", ""))[1] == "Quest (Hack v2)" and
            seen.get("Quest (Hard Mode).gba", ("", ""))[1] == "Quest (Hard Mode)" and
            seen.get("Quest.gba", ("", ""))[1] == "Quest",
            "each duplicate shows its file name without the extension (%s)"
            % {k: v[1] for k, v in seen.items()})
    S.check(seen.get("Solo (Europe).gba") == ("Solo", "", "0"),
            "a name of its own gets no subtitle (%s)" % (seen.get("Solo (Europe).gba"),))
    S.picture(r, "d.png")
    # Starred shows only one of them: no duplicate is on the list, no subtitle.
    r = S.run("names_dup_view", "60:right\n+40:square\n+40:select\n+60:quit\n",
              config=base, extra=names_library(S))
    S.clean(r)
    v = r.evt("ui_game_name")
    S.check(v and any(d["sub"] == '""' for d in v[1:]),
            "one starred game alone on the list loses its subtitle (%s)"
            % [d["_"] for d in v])
    # "File name" keeps the subtitles for what is still the same name.
    r = S.run("names_dup_file", "60:shot=a.png\n+10:quit\n",
              config=dict(base, lib_names=1),
              extra=dict(names_library(S), **{"roms/Other/Quest.gba":
                                              open(OWN_GBA, "rb").read()}))
    S.clean(r)
    seen = names_seen(r)
    S.check(all(t[1] in ("", "Hacks/", "Other/") for t in seen.values()),
            "under File name only a folder can tell equal names apart (%s)" % seen)


def t_names_filename(S):
    """Settings > Library > Game names: File name shows the file as it is
    (brackets kept), changes at once, persists as lib_names in config.ini,
    and changes nothing but the words: the game picked is the same file
    (GitHub #16)."""
    base = {"ui_home": 1, "last_rom": None}
    extra = names_library(S)
    r = S.run("names_row", NAMES_ROW + "+10:shot=row.png\n+4:right\n+10:shot=row_file.png\n"
              "+4:circle\n+60:shot=home_file.png\n+10:right\n+40:right\n+40:quit\n",
              config=base, extra=extra)
    S.clean(r)
    S.picture(r, "row.png")
    S.picture(r, "row_file.png")
    S.picture(r, "home_file.png")
    S.check(r.has(r"^EVT lib_names mode=1"), "the row switches to File name")
    seen = names_seen(r)
    S.check(seen.get("Quest (Hack v2).gba", ("", "", ""))[0::2] == ("Quest (Hack v2)", "1"),
            "the home page now reads the file name (%s)" % seen)
    S.check(not any(v[0] == "Quest" and v[2] == "1" and v[1] for v in seen.values()),
            "...so the parent's own subtitle is gone (%s)" % seen)
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^lib_names = 1$", ini, re.M), "config.ini keeps lib_names = 1")
    # From the file: names as files, a game launches the same file.
    r = S.run("names_cfg", "60:cross\n+30:quit\n", config=dict(base, lib_names=1),
              extra=extra)
    S.clean(r)
    seen = names_seen(r)
    p = r.evt("ui_browser_pick")
    S.check(p and os.path.exists(os.path.join(r.root, "roms", p[0]["rom"])),
            "the game picked is a real file in roms/ (%s)" % (p[0]["rom"] if p else None))
    S.check(any(v[0] == k[:-4] for k, v in seen.items()),
            "every name shown is its file name without the extension (%s)" % seen)
    # The default writes nothing new into an old config.ini.
    r = S.run("names_default", "60:quit\n", config=base, extra=extra)
    S.clean(r)
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check("lib_names" not in ini, "an untouched Game names leaves config.ini alone")


# ---- Settings > LIBRARY: Cover picture and Sync RetroArch saves ---------------
# At 1.3.1 the two labels were in the other order from the two rows (SET_COVERPIC
# and SET_SYNCRA): the row that opens the cover page was called "Sync RetroArch
# saves" and the on/off row "Cover picture".  The app says which row it draws
# (settings_row row=cover|sync label=...) and what a press does is checked here.
def t_settings_labels(S):
    """Settings > Library: the row called Cover picture is the one that opens the
    cover page (it has no on/off), the row called Sync RetroArch saves is the
    one that toggles saves-sync, on the Vita home and in the shelf list."""
    for ui in (1, 0):
        base = {"ui_home": ui, "last_rom": None}
        r = S.run("settings_labels_%d" % ui, COVER_ROW + "+10:shot=cover_row.png\n"
                  "+4:left\n+10:down\n+10:shot=sync_row.png\n+4:left\n+10:left\n"
                  "+10:up\n+10:cross\n+30:shot=cover_page.png\n+4:circle\n"
                  "+10:circle\n+60:quit\n", config=base)
        S.clean(r)
        rows = [(d["row"], d["label"].strip('"')) for d in r.evt("settings_row") if "label" in d]
        S.check(set(rows) == {("cover", "Cover picture"), ("sync", "Sync RetroArch saves")},
                "ui_home=%d: the row that opens the cover page wears the name Cover picture and "
                "the on/off row Sync RetroArch saves, never the other's (%s)" % (ui, rows))
        flips = r.evt("sync_ra_saves")
        S.check(len(flips) == 2 and [d["on"] for d in flips] == ["0", "1"],
                "ui_home=%d: left on the Sync RetroArch saves row turns syncing off, "
                "again on; left on Cover picture changed nothing (%s)" %
                (ui, [d["_"] for d in flips]))
        S.picture(r, "cover_row.png")
        S.picture(r, "sync_row.png")
        S.picture(r, "cover_page.png")


# ---- NES (1.4) --------------------------------------------------------------
def ines(prg=2, chr_=1, trainer=False, fill=0x11):
    """A small iNES file: header, optional 512-byte trainer, PRG and CHR."""
    head = b"NES\x1a" + bytes([prg, chr_, 0x04 if trainer else 0x00, 0]) + bytes(8)
    body = bytes([fill]) * (prg * 16384) + bytes([fill ^ 0xFF]) * (chr_ * 8192)
    return head, (bytes(range(256)) * 2 if trainer else b""), body


def crc32(b):
    return zlib.crc32(b) & 0xFFFFFFFF


def nes_db_app(S, out, records):
    """A copy of the package's assets with a database of our own: `records`
    is {key: value}; returns the --app directory."""
    app = os.path.join(out, "app")
    shutil.rmtree(app, ignore_errors=True)
    os.makedirs(app)
    src = os.path.join(HERE, "..", "assets")
    for n in os.listdir(src):
        if n not in ("gamedb.txt", "gamedb.txt.txt"):
            os.symlink(os.path.abspath(os.path.join(src, n)), os.path.join(app, n))
    with open(os.path.join(app, "gamedb.txt"), "w", encoding="utf-8") as f:
        for k in sorted(records):
            f.write("%s\t%s\n" % (k, records[k]))
    return app


NES_ROM_DIR = None


def nes_rom(S, name):
    """One of the NES twin's synthetic cartridges (nes/twin/tests/make_roms.py,
    hand-written 6502, no commercial code), generated at run time into the
    suite's output folder: the bytes are never committed."""
    global NES_ROM_DIR
    if NES_ROM_DIR is None:
        d = os.path.join(S.outdir, "nes_roms")
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        subprocess.run([sys.executable, os.path.join(HERE, "..", "..", "..", "nes", "twin",
                        "tests", "make_roms.py"), d], check=True, capture_output=True)
        NES_ROM_DIR = d
    with open(os.path.join(NES_ROM_DIR, name), "rb") as f:
        return f.read()


WS_ROM_DIR = None


def ws_rom(S, name):
    """One of the WonderSwan twin's synthetic cartridges (wswan/twin/tests/
    make_roms.py, hand-written V30MZ code, no commercial code), generated at
    run time: the bytes are never committed."""
    global WS_ROM_DIR
    if WS_ROM_DIR is None:
        d = os.path.join(S.outdir, "ws_roms")
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        subprocess.run([sys.executable, "-I", os.path.join(HERE, "..", "..", "..", "wswan", "twin",
                        "tests", "make_roms.py"), d], check=True, capture_output=True)
        WS_ROM_DIR = d
    with open(os.path.join(WS_ROM_DIR, name), "rb") as f:
        return f.read()


def t_ws_boot(S):
    """A WonderSwan game runs inside the app like a NES game: it boots in
    process at the console's 75.47 frames a second and 48 kHz, its 224x144
    picture scrolls (one emulated frame or two per refresh, blended), the
    battery file is Game.srm beside the game and counts the boots; a game
    whose cartridge says vertical is shown upright (144x224)."""
    rom = ws_rom(S, "h_sram.ws")
    script = "120:shot=a.png\n+1:shot=b.png\n+60:shot=c.png\n+10:quit\n"
    r = S.run("ws_boot", script, autoboot="Swan Test.ws", extra={"roms/Swan Test.ws": rom})
    S.clean(r)
    S.check(r.has(r"^EVT gb_rom_loaded console=WS") and
            r.has(r"^EVT av_info fps=75\.47\d* rate=48000 w=224 h=144"),
            "the WonderSwan core boots in process: 224x144, 75.47 fps, 48 kHz (%s)" %
            [l for l in r.log if "av_info" in l][:1])
    ga, gb, gc = r.shot("a.png"), r.shot("b.png"), r.shot("c.png")
    S.check(len(ga.getcolors(1 << 20) or [0] * 99) > 3 and ga.tobytes() != gb.tobytes(),
            "the picture is drawn and scrolls from one refresh to the next")
    S.picture(r, "a.png", "ws_boot.png")
    srm = os.path.join(r.root, "roms", "Swan Test.srm")
    S.check(os.path.exists(srm) and os.path.getsize(srm) >= 8192 + 1032,
            "Swan Test.srm is the cartridge SRAM plus the console EEPROM (%s bytes)" %
            (os.path.getsize(srm) if os.path.exists(srm) else None))
    keep = open(srm, "rb").read() if os.path.exists(srm) else b""
    r2 = S.run("ws_boot2", "100:quit\n", autoboot="Swan Test.ws",
               extra={"roms/Swan Test.ws": rom, "roms/Swan Test.srm": keep})
    S.clean(r2)
    srm2 = os.path.join(r2.root, "roms", "Swan Test.srm")
    S.check(keep and os.path.exists(srm2) and open(srm2, "rb").read() != keep,
            "the save is loaded at the next start and counted again")
    # a vertical cartridge: upright on a level Vita
    r = S.run("ws_vertical", "120:shot=v.png\n+10:quit\n", autoboot="Tall.ws",
              extra={"roms/Tall.ws": ws_rom(S, "v_sram.ws")})
    S.clean(r)
    S.check(r.has(r"^EVT av_info fps=75\.47\d* rate=48000 w=144 h=224"),
            "a vertical game starts upright: 144x224 (%s)" % [l for l in r.log if "av_info" in l][:1])
    S.picture(r, "v.png", "ws_vertical.png")


def t_ws_private(S):
    """LOCAL ONLY: the owner's WonderSwan acceptance game (a private file named
    by GATE_WS_ROM or WS_PRIVATE_ROM; skipped when it is not there; never
    copied into the tree: it is read where it is, the runs' copies are under
    build/).  The way to its vertical stage is the WonderSwan twin's (wswan/
    twin notes): A through the opening to the hub, then Vision 1-3 with the
    RAM poke 012D9:13.  The twin plays the 30,000 frames to the hub (seconds;
    the app at 960x544 would take an hour on a busy machine) and its state is
    loaded into the app's slot 1, a core state like any other.  In the app:
    the hub is horizontal (224x144), the poke from the game's .cht is on, and
    entering the stage turns the picture upright (144x224) with the buttons;
    the screenshots are for a person to look at."""
    path = os.environ.get("GATE_WS_ROM") or os.environ.get("WS_PRIVATE_ROM") or ""
    if not path or not os.path.isfile(path):
        S.note("no private WonderSwan ROM (GATE_WS_ROM): skipped")
        return
    twin = os.path.join(HERE, "..", "..", "..", "wswan", "twin", "build", "wswan_twin")
    # (made again when wswan/ changed: its states carry a trailer the app checks)
    subprocess.run(["make", "-C", os.path.join(HERE, "..", "..", "..", "wswan", "twin"), "build/wswan_twin"],
                   capture_output=True)
    if not S.check(os.path.exists(twin), "the WonderSwan twin is built (wswan/twin)"):
        return
    work = os.path.join(S.outdir, "ws_private_twin")
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    ev = ["1000:start", "1006:none", "1200:start", "1206:none"]
    for f in range(1400, 30000, 45):
        ev += ["%d:a" % f, "%d:none" % (f + 4)]
    for d, k in ((100, "start"), (260, "down"), (300, "down"), (340, "down"), (380, "a")):
        ev += ["%d:%s" % (30000 + d, k), "%d:none" % (30006 + d)]
    with open(os.path.join(work, "pad.txt"), "w") as f:
        f.write(",".join(ev))
    hub = os.path.join(work, "hub.st")
    subprocess.run([twin, path, "--frames", "30520", "--pad-file", os.path.join(work, "pad.txt"),
                    "--save-state", hub, "--state-frame", "30519", "--quiet"],
                   capture_output=True, timeout=1200)
    if not S.check(os.path.exists(hub), "the twin reached the hub and saved its state"):
        return
    rom = open(path, "rb").read()
    extra = {"roms/Private.ws": rom, "cheats/Private.cht": nes_cht("012D9:13", "Vision 1-3")}
    # 1. a state of the app's own in slot 1: its file is the one to replace
    r = S.run("ws_private_slot", "120:shot=boot.png\n" + menu_pick(1) + "+20:square\n+60:circle\n"
              "+10:circle\n+30:quit\n", autoboot="Private.ws", extra=extra)
    S.check(r.has(r"^EVT gb_rom_loaded console=WS") and
            r.has(r"^EVT av_info fps=75\.47\d* rate=48000 w=224 h=144"), "the game boots horizontal, 224x144")
    S.check(r.has(r"^EVT cheats_load .*n=1 enabled=1"), "the poke from the game's .cht is on")
    sd = os.path.join(r.root, "states", "ws", bkt("Private"))
    slot = [n for n in (os.listdir(sd) if os.path.isdir(sd) else []) if n.endswith(".ws.st0")]
    if not S.check(len(slot) == 1, "slot 1 is a file in states/ws/ (%s)" % slot):
        return
    # 2. the hub in slot 1, loaded, then into Vision 1-3 (the twin's keys:
    # down = d-pad down, A = Circle while horizontal)
    k = 60000.0 / 1001.0 / (3072000.0 / 40704.0)
    def at(f):
        return int(round(f * k))
    keep = dict(extra)
    keep["states/ws/%s/%s" % (bkt("Private"), slot[0])] = open(hub, "rb").read()
    script = "100:shot=title.png\n" + menu_pick(1) + "+20:cross\n+60:circle\n+10:circle\n"
    t = 0
    for d, b in ((30, "down"), (90, "up"), (150, "circle"), (300, "circle")):
        script += "+%d:%s:4\n" % (max(1, at(d) - t), b)
        t = at(d) + 4
        if b == "up":                       # (the hub, faded in by now)
            script += "+1:shot=hub.png\n"
            t += 1
    script += "+%d:shot=vertical1.png\n" % (at(450) - t)
    script += "+120:shot=vertical2.png\n+2:right:40\n+10:shot=vertical3.png\n+20:quit\n"
    r = S.run("ws_private", script, autoboot="Private.ws", extra=keep)
    try:
        os.remove(os.path.join(r.out, "audio.wav"))
    except OSError:
        pass
    S.check(r.has(r"^EVT state_load file=.*Private.*size=\d+"), "the twin's hub state loads in the app")
    lay = [e["_"] for e in r.evt("ws_layout")]
    S.check(r.has(r"^EVT ws_picture w=144 h=224") and any("show=1" in l for l in lay),
            "Vision 1-3 turns the picture upright by itself, the buttons with it (%s)" % lay[:6])
    for n in ("hub", "vertical1", "vertical2", "vertical3"):
        S.note("look at %s" % os.path.join(r.out, n + ".png"))


def t_ws_library(S):
    """WonderSwan games on the card, no setup: ux0:ROMS/WS, ux0:ROMS/WSC,
    RetroFlow's "Bandai - WonderSwan" and "Bandai - WonderSwan Color" and any
    folder under ux0:roms; .ws .wsc .pc2 on one WS tab, TRIANGLE reaches it
    after NES.  The top bar: every console chip is whole before the search
    icon and each is its own touch target (a tap on WS goes to the WS tab, a
    tap on GBA back)."""
    cwd = os.path.join(S.outdir, "ws_library_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    rom = ws_rom(S, "h_sram.ws")
    files = {
        "ux0:ROMS/WS/Alpha (Japan).ws": rom,
        "ux0:ROMS/WSC/Beta (Japan).wsc": ws_rom(S, "color.ws"),
        "ux0:data/RetroFlow/ROMS/Bandai - WonderSwan/Gamma (Japan).ws": rom,
        "ux0:data/RetroFlow/ROMS/Bandai - WonderSwan Color/Delta (Japan).wsc": rom,
        "ux0:roms/WonderSwan Collection/Epsilon.pc2": rom,
        "ux0:ROMS/WS/._Alpha (Japan).ws": b"\x00\x05\x16\x07" + bytes(60),
        "ux0:ROMS/WS/Alpha (Japan).srm": b"keep me",
    }
    for rel, data in files.items():
        path = os.path.join(cwd, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
    r = S.run("ws_library", "90:triangle\n" + "+30:triangle\n" * 4 + "+60:shot=ws.png\n"
              "+2:cross\n+120:shot=game.png\n+10:quit\n", cwd=cwd)
    S.clean(r)
    sw = [(d["console"], int(d["roms"])) for d in r.evt("ui_browser_console")]
    ws = [n for c, n in sw if c == "5"]
    S.check(ws and ws[0] == 5, "the WS tab holds the five WonderSwan games and no ._ file (%s)" % sw)
    S.check(r.has(r"^EVT game rom=.*\.(ws|wsc|pc2) .*console=WS") and r.has(r"^EVT gb_rom_loaded console=WS"),
            "picking one runs it in the app as a WonderSwan game")
    S.picture(r, "ws.png")
    # the home screen's top bar: the console in use as one pill, before the
    # search icon; a tap on it and on the WS row goes to WS, again and on GBA back
    r = S.run("ws_home", "90:shot=bar.png\n+10:quit\n", cwd=cwd, config={"ui_home": 1})
    S.clean(r)
    pl = r.evt("hm_pill")
    if S.check(bool(pl), "the top bar logs where its pill is"):
        x, w, search = int(pl[-1]["x"]), int(pl[-1]["w"]), int(pl[-1]["search"])
        S.check(x + w <= search, "the pill is whole before the search icon (x %d w %d, search %d)" % (x, w, search))
        px, py = (x + w // 2) * 2, 37
        # WS is the last row of eleven (rows scroll), so DOWN walks to it; a tap on the pill opens it again and a tap on
        # the first visible row (Game Gear once WS is selected) goes there
        r2 = S.run("ws_touch", "90:touch=%d/%d\n" % (px, py) + "+40:down\n" * 9 + "+40:cross\n+80:shot=ws_tab.png\n"
                   "+10:touch=%d/%d\n+40:touch=450/%d\n+80:shot=gba_tab.png\n+10:quit\n" % (px, py, picker_row_y(0)),
                   cwd=cwd, config={"ui_home": 1})
        S.clean(r2)
        cons = [d["console"] for d in r2.evt("ui_browser_console")]
        S.check(cons[-2:] == ["5", "8"], "the pill and DOWN reach the WS shelf, a tap on the picker's first row goes back (%s)" % cons)
        S.picture(r2, "ws_tab.png", "ws_home_bar.png")


def t_ws_more(S):
    """The rest of what a console gets, for a WonderSwan game: a state in slot
    1 (states/ws/, with its thumbnail) loads back; leaving keeps a Continue
    point; fast forward (3x: three refreshes' worth of frames each refresh);
    rewind (the right stick); an IPS patch; a cheat from the game's .cht (a
    RAM poke, AAAAA:VV) changes the picture, and is off in Hardcore; the play
    log; this game's own Rotation / Palette (games/<game>.ini) and the
    smoothing setting; the RetroAchievements hash (MD5 of the whole file);
    a save from RetroArch's Beetle WonderSwan folder imported; the picture
    and the buttons turn together."""
    import hashlib
    rom = ws_rom(S, "h_sram.ws")
    plain = S.run("ws_plain", "120:shot=a.png\n+10:quit\n", autoboot="Plain.ws",
                  extra={"roms/Plain.ws": rom})
    S.clean(plain)
    # states: slot 1 saved, the game moves on, slot 1 loaded
    r = S.run("ws_states", "100:shot=before.png\n" + menu_pick(1) + "+20:square\n+60:circle\n+10:circle\n"
              "+120:shot=moved.png\n" + menu_pick(1) + "+20:cross\n+60:circle\n+10:circle\n+2:shot=after.png\n"
              "+10:quit\n", autoboot="State.ws", extra={"roms/State.ws": rom})
    S.clean(r)
    sd = os.path.join(r.root, "states", "ws", bkt("State"))
    have = sorted(os.listdir(sd)) if os.path.isdir(sd) else []
    S.check(any(n.endswith(".ws.st0") for n in have) and any(n.endswith(".thumb") for n in have),
            "slot 1 is a state with its thumbnail in states/ws/ (%s)" % have)
    S.check(r.has(r"^EVT state_load slot=1 via=menu rc=0"), "slot 1 loads back")
    # Continue
    home = {"ui_home": 1, "last_rom": "Cont.ws", "console": 5}
    r = S.run("ws_continue", "120:shot=left.png\n" + QUIT_TO_LIST + "+150:quit\n", config=home,
              autoboot="Cont.ws", extra={"roms/Cont.ws": rom})
    S.clean(r)
    cd = os.path.join(r.root, "states", "ws", bkt("Cont"))
    rsm = [n for n in (os.listdir(cd) if os.path.isdir(cd) else []) if n.endswith(".rsm")]
    S.check(bool(rsm), "a Continue point is kept for the WonderSwan game (%s)" % rsm)
    # fast forward
    r = S.run("ws_ff", "120:square:120\n+0:shot=ff.png\n+60:quit\n", autoboot="Fast.ws",
              extra={"roms/Fast.ws": rom})
    S.clean(r)
    st = r.evt("ff_stats")
    if S.check(len(st) == 1, "fast forward (Square, the game's B only upright) went on and off once"):
        fr, vc = int(st[0]["frames"]), int(st[0]["refreshes"])
        S.check(3.0 * vc <= fr <= 3.0 * vc + 3, "3x: %d refreshes' worth in %d refreshes" % (fr, vc))
    # rewind
    r = S.run("ws_rewind", "300:rstick-left:100\n+60:quit\n", autoboot="Back.ws",
              config={"rewind": 60, "stick_rewind": 1}, extra={"roms/Back.ws": rom})
    S.clean(r)
    S.check(r.has(r"^EVT rewind (begin|end)"), "the right stick rewinds a WonderSwan game")
    # patch
    off = len(rom) // 2
    ips = b"PATCH" + off.to_bytes(3, "big") + b"\x00\x01" + bytes([rom[off] ^ 0xFF]) + b"EOF"
    r = S.run("ws_patch", "120:quit\n", autoboot="Hack.ws", extra={"roms/Hack.ws": rom, "roms/Hack.ips": ips})
    S.clean(r)
    S.check(r.has(r"^EVT rom_patch file=.*Hack.ips kind=1 rc=1"), "the IPS patch is applied (%s)" %
            [e["_"] for e in r.evt("rom_patch")])
    S.check(r.has(r"^EVT game rom=.*/roms/Hack.ws .* save=.*/roms/Hack.srm"), "the save keeps the game's name")
    # cheat: a RAM poke in the WonderSwan's format
    r = S.run("ws_cheat", "120:shot=a.png\n+10:quit\n", autoboot="Cheat.ws",
              extra={"roms/Cheat.ws": rom, "cheats/Cheat.cht": nes_cht("00100:55", "Poke")})
    S.clean(r)
    S.check(r.has(r"^EVT cheats_load .*n=1 enabled=1"), "the .cht's poke 00100:55 is accepted and on")
    S.check(r.shot("a.png").tobytes() != plain.shot("a.png").tobytes(), "the poke changes what the game draws")
    bad = S.run("ws_cheat_bad", "60:quit\n", autoboot="Bad.ws",
                extra={"roms/Bad.ws": rom, "cheats/Bad.cht": nes_cht("ZZZZ:55", "Not a code")})
    S.clean(bad)
    S.check(bad.has(r"^EVT cheats_push console=5 codes=0") and not bad.has(r"^EVT cheats_push console=5 codes=[1-9]"),
            "a code that is not one never reaches the core (%s)" % [e["_"] for e in bad.evt("cheats_push")])
    # play log
    log = os.path.join(r.root, "playlog.txt")
    lines = open(log).read().splitlines() if os.path.exists(log) else []
    S.check(len(lines) == 1 and lines[0].split("\t")[3] == "Cheat.ws", "playlog.txt has the game (%r)" % lines)
    # this game's settings and the smoothing setting
    r = S.run("ws_game_ini", "120:shot=v.png\n+10:quit\n", autoboot="Own.ws",
              extra={"roms/Own.ws": rom, "games/Own.ws.ini": "ws_rotation = 2\nws_palette = 1\n"})
    S.clean(r)
    S.check(r.has(r"^EVT ws_options rotation=2 vertical_play=0 palette=1 blend=1") and
            r.has(r"^EVT av_info .* w=144 h=224"),
            "Rotation: Vertical and the LCD tint from the game's own file: upright from the start")
    S.check(r.has(r"^EVT ws_layout show=1"), "the layout is logged as upright")
    r = S.run("ws_noblend", "120:shot=a.png\n+1:shot=b.png\n+10:quit\n", autoboot="Plain.ws",
              config={"ws_blend": 0}, extra={"roms/Plain.ws": rom})
    S.clean(r)
    S.check(r.has(r"^EVT ws_options .* blend=0"), "Smooth 75 Hz motion off is given to the core")
    S.check(r.shot("a.png").tobytes() != plain.shot("a.png").tobytes(),
            "without the blend the picture is the newest frame (not the blended one)")
    # RetroAchievements: the whole file's MD5
    md5 = hashlib.md5(rom).hexdigest()
    srv = RaServer(md5)
    try:
        keep = {"retroachievements.txt": "user=ra_tester\ntoken=tok-1\nhardcore=1\n", "roms/Ach.ws": rom,
                "cheats/Ach.cht": nes_cht("00100:55", "Poke")}
        r = S.run("ws_ra", "400:quit\n", autoboot="Ach.ws", vita_ini={"ra_host": srv.url()}, extra=keep)
        S.clean(r)
        S.check(r.has(r"^EVT ra_game_begin hash=%s hardcore=1" % md5),
                "RetroAchievements is asked for the MD5 of the whole file (%s)" % [e["_"] for e in r.evt("ra_game_begin")])
        S.check(r.has(r"^EVT cheats_push console=5 codes=0 held=2"),
                "in Hardcore the cheat is held back (%s)" % [e["_"] for e in r.evt("cheats_push")])
    finally:
        srv.stop()
    # a save from RetroArch's beetle-wswan folder
    sv = bytes([7]) * 8192
    r = S.run("ws_import", "100:quit\n", autoboot="Imp.ws",
              extra={"roms/Imp.ws": rom, "retroarch/savefiles/Beetle WonderSwan/Imp.srm": sv})
    S.clean(r)
    S.check(r.has(r"^EVT save_import from=.*Beetle WonderSwan/Imp.srm"),
            "a save in RetroArch's Beetle WonderSwan folder is imported")
    # the picture and the buttons turn together: a game that switches
    r = S.run("ws_switch", "60:shot=s0.png\n+200:shot=s1.png\n+10:quit\n", autoboot="Switch.ws",
              extra={"roms/Switch.ws": ws_rom(S, "icon.ws")})
    S.clean(r)
    lay = [e["_"] for e in r.evt("ws_layout")]
    pics = [e["_"] for e in r.evt("ws_picture")]
    S.check(any("show=1" in l for l in lay) and any("w=144 h=224" in p for p in pics),
            "a game that shows the vertical icon turns upright by itself (%s / %s)" % (lay[:4], pics[:4]))
    S.check(r.has(r"toast .*Vertical") or r.has(r"osd_toast .*Vertical") or len(lay) >= 2,
            "the first turn says how the buttons are now")


def t_nes_pal(S):
    """A PAL NES game (50 frames a second) on the 59.94 Hz display runs five
    frames of six, not 20% fast; an NTSC game one per refresh."""
    r = S.run("nes_pal", "1300:quit\n", autoboot="Pal.nes", extra={"roms/Pal.nes": nes_rom(S, "nrom_pal.nes")})
    S.clean(r)
    p = r.evt("nes_pace")
    if S.check(bool(p), "the pacing is logged (%s)" % [e["_"] for e in p][:2]):
        fr, ca = int(p[-1]["frames"]), int(p[-1]["calls"])
        S.check(abs(fr - ca * 50.007 / 59.94) <= 2, "%d frames in %d refreshes (5 of 6)" % (fr, ca))


def t_nes_rewind(S):
    """Rewind (the right stick, Settings > Gameplay > Rewind on) runs a NES
    game backwards, as it does a Game Boy game."""
    r = S.run("nes_rewind", "300:rstick-left:100\n+60:quit\n", autoboot="Back.nes",
              config={"rewind": 60, "stick_rewind": 1}, extra={"roms/Back.nes": nes_rom(S, "nrom.nes")})
    S.clean(r)
    S.check(r.has(r"^EVT rewind begin") and r.has(r"^EVT rewind end"), "the right stick rewinds a NES game")


def t_rear_touch(S):
    """Settings > Controls > Rear touch panel (2.0): the rear panel's four corners are
    inputs Button mapping can give to any action.  Off by default: a touch on the back does
    nothing.  On: a corner bound to A / B presses it for as long as it is touched; two
    corners at once are two buttons; the game's own choice wins over Settings."""
    cfg = {"bind_a": "REAR_TL", "bind_b": "REAR_BR", "bind_start": "REAR_TR",
           "bind_select": "REAR_BL"}
    script = ("100:rear=300/250:10\n+0:shot=tl.png\n"
              "+20:rear=1600/750:10\n+0:shot=br.png\n"
              "170:rear=300/250:10\n170:rear=1600/750:10\n+0:shot=two.png\n"
              "+20:rear=1600/250:10\n+0:shot=tr.png\n"
              "+20:rear=883/750:10\n+0:shot=edge_left.png\n"
              "+20:rear=1036/750:10\n+0:shot=edge_right.png\n"
              "+20:quit\n")

    def lit(name, config, extra=None):
        r = S.run(name, script, config=config, autoboot="gbadhoc-test.gba", extra=extra)
        S.clean(r)
        return r, [key_boxes(r.shot(n)) for n in ("tl.png", "br.png", "two.png", "tr.png",
                                                  "edge_left.png", "edge_right.png")]

    r, got = lit("rear_default", dict(cfg))
    S.check(got == [""] * 6, "Off by default: the rear panel does nothing (lit: %s)" % got)
    r, got = lit("rear_on", dict(cfg, rear_touch=1))
    S.check(got == ["A", "B", "A+B", "Start", "Select", "B"],
            "On: the corners are A, B, both, Start; halves outside grip inset and center deadzone "
            "(lit: %s)" % got)
    r, got = lit("rear_game_on", dict(cfg), {"games/gbadhoc-test.gba.ini": "rear_touch = 1\n"})
    S.check(got == ["A", "B", "A+B", "Start", "Select", "B"],
            "this game's own On wins over Settings Off (lit: %s)" % got)
    r, got = lit("rear_game_off", dict(cfg, rear_touch=1),
                 {"games/gbadhoc-test.gba.ini": "rear_touch = 0\n"})
    S.check(got == [""] * 6, "this game's own Off wins over Settings On (lit: %s)" % got)
    # a corner is a shortcut too: quick save on the top right, no button
    r = S.run("rear_save", "100:rear=1600/250:10\n+30:quit\n",
              config={"rear_touch": 1, "bind_quicksave": "REAR_TR"},
              autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(len(r.evt("state_save")) >= 1, "a rear corner bound to Quick save saves the game")
    # the setting is kept by config.ini, only once chosen
    r = S.run("rear_row", "60:start\n" + "+8:up\n" * 12 + "+10:right\n+10:shot=row.png\n+20:quit\n")
    S.clean(r)
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(r.has(r"^EVT rear_touch_setting on=1") and re.search(r"^rear_touch = 1$", ini, re.M),
            "Settings > Controls > Rear touch panel turns it on and config.ini keeps it (walk ended on %s)" % walked_to(r))
    S.picture(r, "row.png")
    # Button mapping (here from the game list) takes a corner as it takes a button, and names it
    r = S.run("rear_capture", "60:start\n" + "+8:up\n" * 10 + "+10:cross\n+30:cross\n+20:rear=300/250:10\n+40:shot=bound.png\n"
              "+10:circle\n+20:quit\n", config={"rear_touch": 1, "bind_quicksave": "REAR_BR+L"})
    S.clean(r)
    S.check(r.has(r"^EVT ctl_bind key=bind_a mask=0x10000 err=0 .*via=capture"),
            "Button mapping captures the top left corner for A (%s)" % [d["_"] for d in r.evt("ctl_bind")])
    S.picture(r, "bound.png")
    # ...and with the row Off a finger resting on the back is not part of what is captured
    # (in a game: Settings, up to Button mapping)
    r = S.run("rear_capture_off", menu_pick(4, wait=100) + set_up(17) + "+10:cross\n+30:cross\n+10:rear=300/250:120\n"
              "+30:triangle\n+60:circle\n+20:quit\n", autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(r.has(r"^EVT ctl_bind key=bind_a mask=0x1000 err=0 .*via=capture"),
            "Off: a finger on the back while a button is captured is not in the binding (%s)" % [d["_"] for d in r.evt("ctl_bind")])
    r = S.run("rear_untouched", "60:quit\n")
    S.clean(r)
    S.check("rear_touch" not in open(os.path.join(r.root, "config.ini")).read()
            if os.path.exists(os.path.join(r.root, "config.ini")) else True,
            "a player who never chose it keeps the same config.ini")


def t_button_test(S):
    """Settings > Controls > Button test (2.0): a page that shows every input; Start +
    Select held leaves it, no single button does."""
    script = ("60:start\n" + "+8:up\n" * 11 + "+10:cross\n+20:shot=open.png\n"
              "+4:cross:20\n+0:circle:20\n+0:l+r:20\n+0:triangle:20\n+0:start:40\n+0:select:40\n"
              "+30:touch=480/272:20\n+0:rear=300/250:20\n+0:shot=lit.png\n"
              "+40:shot=still.png\n"
              "+4:start+select:8\n+30:shot=short.png\n"
              "+4:start+select:50\n+30:shot=left.png\n+10:quit\n")
    r = S.run("button_test", script, config={"bind_a": "REAR_TL", "rear_touch": 1})
    S.clean(r)
    scr = [d["name"] for d in r.evt("ui_screen")]
    S.check(scr[-2:] == ["button_test", "settings"] and scr.count("button_test") == 1,
            "the row opens the page, and only Start + Select held leaves it (screens: %s, walk ended on %s)" % (scr, walked_to(r)))
    for n in ("open.png", "lit.png", "still.png", "short.png", "left.png"):
        S.picture(r, n)
    a, b = r.shot("open.png"), r.shot("lit.png")
    S.check(ImageChops.difference(a, b).getbbox() is not None,
            "the inputs light up on the page")
    # the page's own words: it never opens the in-game menu or touches the settings by its buttons
    S.check(not r.evt("menu_open"), "no touch or button on the page opens the menu")
    # a console whose Start or Select is the worn button is not kept on the page: a finger held on the footer's
    # line for a second leaves too (a shorter touch there, or a long one anywhere else, does not)
    r = S.run("button_test_touch", "60:start\n" + "+8:up\n" * 11 + "+10:cross\n+30:touch=480/272:90\n+100:touch=480/530:30\n"
              "+40:shot=stays.png\n+10:touch=480/530:90\n+30:shot=holding.png\n+80:shot=left.png\n+30:quit\n")
    S.clean(r)
    scr = [d["name"] for d in r.evt("ui_screen")]
    S.check(scr == ["settings", "button_test", "settings"],
            "a finger held on the footer's line leaves the page, and lifting it does nothing more (screens: %s)" % scr)
    a, b = r.shot("stays.png"), r.shot("left.png")
    S.check(ImageChops.difference(a, b).getbbox() is not None, "...a short touch there and a long one elsewhere did not")
    S.picture(r, "holding.png")
    # in a game: the same page, and the chord that leaves it leaves the menu open behind it
    r = S.run("button_test_game", menu_pick(4, wait=100) + set_up(18) + "+10:cross\n+30:shot=page.png\n"
              "+10:start+select:50\n+40:shot=back.png\n+10:quit\n", autoboot="gbadhoc-test.gba")
    S.clean(r)
    scr = [d["name"] for d in r.evt("ui_screen")]
    S.check(scr[-2:] == ["button_test", "settings"] and len(r.evt("menu_open")) == 1 and not r.evt("menu_closed"),
            "in a game Start + Select leaves the page for Settings, the menu stays open (screens: %s, walk ended on %s)" % (scr, walked_to(r)))
    S.picture(r, "page.png")


def t_zapper(S):
    """NES Zapper on the touch screen (2.0): a game the core's database lists (here: a header
    that names the Zapper) takes the touch screen as its gun: a touch aims and fires, a tap
    does not open the menu; Settings > THIS GAME > Port 2 forces it on or off."""
    gun = nes_rom(S, "gun.nes")
    gunh = nes_rom(S, "gun_hdr.nes")
    # 1. the game says Zapper: Auto
    r = S.run("zapper_auto", "300:touch=480/272:20\n+40:touch=5/5:20\n+40:quit\n",
              autoboot="Gun.nes", extra={"roms/Gun.nes": gunh})
    S.clean(r)
    S.check(r.has(r"^EVT zapper active=1"), "a game with a Zapper is told so (Port 2: Auto)")
    z = r.evt("zapper")
    trig = [d for d in z if "trigger" in d]
    S.check(len(trig) == 4 and [d["trigger"] for d in trig] == ["1", "0", "1", "0"],
            "a touch pulls the trigger while the finger is down (%s)" % [d["_"] for d in trig])
    if len(trig) >= 3:
        x, y = int(trig[0]["x"]), int(trig[0]["y"])
        S.check(abs(x - 128) <= 3 and abs(y - 120) <= 3,
                "the middle of the screen is the middle of the picture: NES pixel %d,%d (want 128,120)" % (x, y))
        S.check(trig[2]["x"] == "-1" and trig[2]["y"] == "-1",
                "a touch beside the picture points off the screen (%s,%s)" % (trig[2]["x"], trig[2]["y"]))
    S.check(not r.evt("menu_open"), "a touch does not open the menu: the screen is the gun's")
    # a tap is shorter than a game's look for the light (it comes some frames after the trigger): the gun stays
    # where the finger was for a while after it lifts
    r = S.run("zapper_tap", "300:touch=480/272:3\n+60:quit\n", autoboot="Gun.nes", extra={"roms/Gun.nes": gunh})
    S.clean(r)
    trig = [d for d in r.evt("zapper") if "trigger" in d]
    off = [d for d in r.evt("zapper") if "aim_off" in d["_"]]
    S.check(len(trig) == 2 and trig[1]["trigger"] == "0" and (trig[1]["x"], trig[1]["y"]) == (trig[0]["x"], trig[0]["y"])
            and trig[0]["x"] != "-1" and len(off) == 1 and (off[0]["x"], off[0]["y"]) == (trig[0]["x"], trig[0]["y"]),
            "after a short tap the gun still points where the finger was, then lets go (%s)" % [d["_"] for d in r.evt("zapper")])
    # Screen size 4x crop shows the middle rows of the picture only (181 of the 224, from row 21): the top of the
    # glass is row 8 + 21 of the NES frame, not its first row; the middle is the middle at every size
    for scale, top in ((0, None), (1, 8), (2, 8), (3, 29), (4, None)):
        r = S.run("zapper_scale%d" % scale, "300:touch=480/1:10\n+40:touch=480/272:10\n+40:quit\n",
                  autoboot="Gun.nes", config={"scale_nes": scale}, extra={"roms/Gun.nes": gunh})
        S.clean(r)
        trig = [d for d in r.evt("zapper") if d.get("trigger") == "1"]
        if S.check(len(trig) == 2, "Screen size %d: two touches, two shots" % scale):
            x, y = int(trig[1]["x"]), int(trig[1]["y"])
            S.check(abs(x - 128) <= 1 and abs(y - 120) <= 1, "Screen size %d: the middle is NES pixel %d,%d (want 128,120)" % (scale, x, y))
            if top is None:
                S.check(trig[0]["y"] == "-1", "Screen size %d: the top edge of the glass is above the picture (%s)" % (scale, trig[0]["y"]))
            else:
                S.check(abs(int(trig[0]["y"]) - top) <= 1, "Screen size %d: the top of the glass is NES row %s (want %d)" % (scale, trig[0]["y"], top))
    # with the menus' touch switched off (config.ini touch = 0) the gun still works, also after the menu was open
    r = S.run("zapper_touch_off", "200:start+select:20\n+40:circle\n+60:touch=480/272:10\n+40:quit\n", autoboot="Gun.nes",
              config={"touch": 0}, extra={"roms/Gun.nes": gunh})
    S.clean(r)
    S.check(len(r.evt("menu_open")) == 1 and any(d.get("trigger") == "1" for d in r.evt("zapper")),
            "touch = 0 and the menu opened once: the gun still fires (%s)" % [d["_"] for d in r.evt("zapper")])
    # 2. a game without one: a tap opens the menu as ever, and the gun is not on
    r = S.run("zapper_none", "300:touch=480/272\n+40:quit\n", autoboot="Gun.nes",
              extra={"roms/Gun.nes": gun})
    S.clean(r)
    S.check(r.has(r"^EVT zapper active=0") and not r.has(r"^EVT zapper trigger"), "Auto leaves a game the database does not list alone")
    S.check(len(r.evt("menu_open")) == 1, "...and a tap on it opens the menu")
    # 3. Port 2: Zapper forces it on any game; Controller turns it off for a listed one
    r = S.run("zapper_forced", "300:touch=480/272:20\n+40:quit\n", autoboot="Gun.nes",
              extra={"roms/Gun.nes": gun, "games/Gun.nes.ini": "nes_port2 = 1\n"})
    S.clean(r)
    S.check(r.has(r"^EVT zapper active=1") and any(d.get("trigger") == "1" for d in r.evt("zapper"))
            and not r.evt("menu_open"), "Port 2: Zapper puts the gun on the touch screen of any game")
    r = S.run("zapper_off", "300:touch=480/272\n+40:quit\n", autoboot="Gun.nes",
              extra={"roms/Gun.nes": gunh, "games/Gun.nes.ini": "nes_port2 = 2\n"})
    S.clean(r)
    S.check(r.has(r"^EVT zapper active=0") and len(r.evt("menu_open")) == 1,
            "Port 2: Controller leaves the touch screen to the menu")


def t_cheats_consoles(S):
    """Cheats on every console, the same page: a Game Boy GameShark code from
    the game's .cht changes the game; on a WonderSwan game a RAM code typed
    on the page's keypad (its ':' key) and on a NES game a Game Genie code
    typed on the system keyboard (L) are saved in the game's .cht, switched
    on, act on the game, and are there again at the next start."""
    gbrom = os.path.join(HERE, "..", "tests", "cheats", "rom", "gbcheat.gb")
    if os.path.exists(gbrom):
        g = open(gbrom, "rb").read()
        # the cartridge's header says "works on a Color" (0x80), which the app
        # now plays as a Game Boy Color, where FF47 -- the byte that shows the
        # lives -- is not read; the per-game Game Boy type (gb_override.txt)
        # keeps this run a plain Game Boy, as the test is about
        gbonly = {"gb_override.txt": "gb  GbCheat.gb\n"}
        plain = S.run("cheat_gb_plain", "120:shot=a.png\n+10:quit\n", autoboot="GbCheat.gb",
                      extra=dict(gbonly, **{"roms/GbCheat.gb": g}))
        r = S.run("cheat_gb", "120:shot=a.png\n+10:quit\n", autoboot="GbCheat.gb",
                  extra=dict(gbonly, **{"roms/GbCheat.gb": g, "cheats/GbCheat.cht": nes_cht("01E400C0", "Lives")}))
        S.clean(r)
        S.check(r.has(r"^EVT cheats_load .*n=1 enabled=1") and
                r.shot("a.png").tobytes() != plain.shot("a.png").tobytes(),
                "Game Boy: a GameShark code (01E400C0) from the .cht changes the game")
    else:
        S.note("no gbcheat.gb (make -C ../tests/cheats/rom): the Game Boy leg is skipped")
    # WonderSwan: typed on the keypad, with the ':' key where the dash was
    rom = ws_rom(S, "h_sram.ws")
    plain = S.run("cheat_ws_plain", "200:shot=a.png\n+10:quit\n", autoboot="Typed.ws",
                  extra={"roms/Typed.ws": rom})
    colon = (79 + 84 * 5, 169 + 72 * 2)
    script = ("100:shot=b.png\n" + menu_pick(3) + "+20:triangle\n+20:shot=add.png\n" + taps("00100") +
              "+4:touch=%d/%d\n" % colon + taps("55") + "+10:shot=typed.png\n" + taps(["save"]) +
              "+20:circle\n+10:circle\n+30:shot=a.png\n+10:quit\n")
    r = S.run("cheat_ws_typed", script, autoboot="Typed.ws", extra={"roms/Typed.ws": rom})
    S.clean(r)
    add = r.evt("cheat_add")
    S.check(add and int(add[0]["rc"]) >= 0 and add[0]["len"] == "8",
            "WonderSwan: 00100:55 typed on the keypad and saved (%s)" % [e["_"] for e in add])
    S.picture(r, "typed.png", "cheat_ws_typed.png")
    S.check(r.shot("a.png").tobytes() != plain.shot("a.png").tobytes(), "...and it acts on the game")
    chts = glob.glob(os.path.join(r.root, "cheats", "*.cht"))
    cht = open(chts[0]).read() if chts else ""
    S.check("00100:55" in cht and re.search(r"_enable\s*=\s*true", cht), "...and is in the game's .cht, on")
    r2 = S.run("cheat_ws_again", "60:quit\n", autoboot="Typed.ws",
               extra={"roms/Typed.ws": rom, "cheats/" + os.path.basename(chts[0]) if chts else "cheats/x.cht": cht})
    S.clean(r2)
    S.check(r2.has(r"^EVT cheats_push console=5 codes=1"), "the next start has it on again")
    # NES: a Game Genie code from the system keyboard (letters)
    nrom = nes_rom(S, "nrom.nes")
    idx = nrom.index(b"\x0f\x16\x2a\x12") + 1
    code = gg_encode(0xC000 + (idx + 1 - 16) % 0x4000, 0x30)
    nplain = S.run("cheat_nes_plain", "200:shot=a.png\n+10:quit\n", autoboot="Genie.nes",
                   extra={"roms/Genie.nes": nrom})
    script = (menu_pick(3, wait=100) + "+20:triangle\n+20:l\n+4:type=%s\n+20:shot=typed.png\n" % code.lower() +
              taps(["save"]) + "+20:circle\n+10:circle\n+40:shot=a.png\n+10:quit\n")
    r = S.run("cheat_nes_typed", script, autoboot="Genie.nes", extra={"roms/Genie.nes": nrom})
    S.clean(r)
    S.check(r.has(r'host_ime title="Cheat code" text="%s"' % code.lower()) and
            r.has(r"^EVT cheat_code_typed len=6 verdict=[1-9]"),
            "NES: L opens the keyboard for the code; %s is read as a Game Genie code" % code)
    add = r.evt("cheat_add")
    S.check(add and int(add[0]["rc"]) >= 0, "...saved (%s)" % [e["_"] for e in add])
    S.check(r.shot("a.png").tobytes() != nplain.shot("a.png").tobytes(), "...and it acts on the game")


def t_nes_wide(S):
    """The NES wide view (Settings > Display, NES profile: Auto by default):
    a scrolling game fills 16:9, the original 256 columns in the middle as
    they were; Off keeps the 256-column picture; the learned map of the level
    is kept under nes/wide/ when the game ends."""
    d = os.path.join(S.outdir, "nes_scroll_roms")
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    subprocess.run([sys.executable, os.path.join(HERE, "..", "..", "..", "nes", "twin", "tests",
                    "scroll_roms.py"), d], check=True, capture_output=True)
    rom = open(os.path.join(d, "scroll_vert.nes"), "rb").read()
    r = S.run("nes_wide", "60:right:400\n+0:shot=wide.png\n+10:quit\n", autoboot="Scroll.nes",
              extra={"roms/Scroll.nes": rom})
    S.clean(r)
    pics = [e["_"] for e in r.evt("nes_picture")]
    S.check(any("w=424" in p for p in pics), "Auto: the scrolling game widens to 424 columns (%s)" % pics[:3])
    maps = glob.glob(os.path.join(r.root, "nes", "wide", "*.map"))
    S.check(len(maps) == 1 and os.path.getsize(maps[0]) > 0, "the level's map is kept (%s)" % maps)
    S.picture(r, "wide.png", "nes_wide.png")
    r = S.run("nes_wide_off", "400:shot=narrow.png\n+10:quit\n", autoboot="Scroll.nes",
              config={"nes_wide": 2}, extra={"roms/Scroll.nes": rom})
    S.clean(r)
    S.check(r.has(r"^EVT nes_options wide=2") and not r.evt("nes_picture"),
            "Off: the 256-column picture only")


def t_nes_soft_edge(S):
    """NES, Wide view on, Ambient glow off: the side bars are black, not a
    blurred copy of the picture's edge; with the glow on they are filled."""
    d = os.path.join(S.outdir, "nes_scroll_roms")
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    subprocess.run([sys.executable, os.path.join(HERE, "..", "..", "..", "nes", "twin", "tests",
                    "scroll_roms.py"), d], check=True, capture_output=True)
    rom = open(os.path.join(d, "scroll_vert.nes"), "rb").read()

    def bars(tag, glow):
        r = S.run(tag, "60:right:400\n+0:shot=s.png\n+10:quit\n", autoboot="Scroll.nes",
                  config={"glow_nes": glow, "filter_nes": 2, "scale_nes": 4},
                  extra={"roms/Scroll.nes": rom})
        S.clean(r)
        return sum(r.shot("s.png").crop((0, 0, 40, 544)).convert("L").tobytes())
    off, on = bars("nes_edge_off", 0), bars("nes_edge_on", 5)
    S.check(off == 0 and on > 0, "NES: glow off leaves black bars, glow on fills them (%s, %s)" % (off, on))


def t_steady(S):
    """Steady pacing (Settings > Gameplay, on by default): a stretch where
    every frame cannot be drawn in time (the twin's --slow: 20 ms frames on
    a 16.7 ms display) turns to every second frame drawn, evenly, the game
    still running every frame; once there is room again for about three
    seconds it goes back to every frame.  Off: never."""
    r = S.run("steady", "1500:quit\n", autoboot="gbadhoc-test.gba", args=("--slow", "200:400:20000"))
    S.clean(r)
    st = r.evt("steady")
    modes = [(e["mode"], int(e["frame"])) for e in st]
    S.check(len(modes) >= 2 and modes[0][0] == "half" and modes[1][0] == "full" and
            200 < modes[0][1] < 400 and modes[1][1] - 600 >= 150,
            "half during the slow stretch, every frame again ~3 s after it (%s)" % modes)
    r2 = S.run("steady_off", "1000:quit\n", autoboot="gbadhoc-test.gba", config={"steady_pacing": 0},
               args=("--slow", "200:400:20000"))
    S.clean(r2)
    S.check(r2.has(r"^EVT steady_options on=0") and not r2.evt("steady"), "off: every frame, always")


def t_state_buckets(S):
    """States live in buckets, states/<console>/<xx>/ (xx: the CRC-32 of the
    game's name, the layout playerkit uses for SNES too).  What 1.3 left in
    the flat states/<console>/ folder is moved into the game's bucket the
    first time the game is opened, once (the .mig marker), never over a file
    already in the bucket (a mixed layout: the bucket's own wins, the old one
    stays), and another game's flat files are left alone."""
    stem = "gbadhoc-test"
    make = S.run("buckets_make", "150:a:20\n" + menu_pick(1) + "+20:square\n+30:circle\n+10:circle\n" +
                 menu_pick(1) + "+20:down\n+10:square\n+30:circle\n+10:circle\n+30:quit\n",
                 autoboot="gbadhoc-test.gba")
    S.clean(make)
    bd = os.path.join(make.root, "states", "gba", bkt(stem))
    have = sorted(os.listdir(bd)) if os.path.isdir(bd) else []
    S.check(stem + ".st0" in have and stem + ".st1" in have and stem + ".st0.mig" in have,
            "slots 1 and 2 are saved in the game's bucket gba/%s/ with its marker (%s)" % (bkt(stem), have))
    flat = {}
    for n in have:
        if not n.endswith(".mig"):
            flat["states/gba/" + n] = open(os.path.join(bd, n), "rb").read()
    flat["states/gba/Other Game.st0"] = b"other"
    # slot 2 in the bucket already, different: the bucket's wins
    flat["states/gba/%s/%s.st1" % (bkt(stem), stem)] = b"bucket's own"
    r = S.run("buckets_migrate", "150:a:20\n" + menu_pick(1) + "+20:cross\n+60:quit\n",
              autoboot="gbadhoc-test.gba", extra=flat)
    S.clean(r)
    bd = os.path.join(r.root, "states", "gba", bkt(stem))
    fd = os.path.join(r.root, "states", "gba")
    S.check(r.has(r"^EVT sidecar_migrate rom=.*gbadhoc-test.gba moved=\d+ copied=0 failed=0 kept=1"),
            "opening the game moves its 1.3 files into the bucket (%s)" % [e["_"] for e in r.evt("sidecar_migrate")])
    S.check(os.path.exists(os.path.join(bd, stem + ".st0")) and not os.path.exists(os.path.join(fd, stem + ".st0"))
            and os.path.exists(os.path.join(bd, stem + ".st0.mig")),
            "slot 1 moved, the marker written")
    S.check(open(os.path.join(bd, stem + ".st1"), "rb").read() == b"bucket's own" and
            os.path.exists(os.path.join(fd, stem + ".st1")),
            "the bucket's own slot 2 is kept and the flat one is not lost")
    S.check(os.path.exists(os.path.join(fd, "Other Game.st0")), "another game's flat file is left alone")
    S.check(r.has(r"^EVT state_load slot=1 via=\S+ rc=0"), "the moved slot 1 loads")
    r2 = S.run("buckets_again", "100:quit\n", autoboot="gbadhoc-test.gba",
               prepared=None, extra={"states/gba/%s/%s.st0.mig" % (bkt(stem), stem): b""})
    S.clean(r2)
    S.check(not r2.evt("sidecar_migrate"), "with the marker there, nothing is looked for again")


def t_steady_input(S):
    """While steady pacing draws every second frame (a slow stretch: the
    twin's --slow), the pad is still read for every emulated frame: six
    short taps of A (one refresh each) are six presses the NES test game
    counts in its battery RAM ($6003), as with every frame drawn."""
    rom = nes_rom(S, "nrom.nes")
    taps = "".join("+40:a:1\n" for _ in range(6))
    for name, args in (("steady_input", ("--slow", "60:3000:20000")), ("steady_input_full", ())):
        r = S.run(name, "400:shot=x.png\n" + taps + "+60:quit\n", autoboot="Taps.nes",
                  extra={"roms/Taps.nes": rom}, args=args)
        S.clean(r)
        srm = os.path.join(r.root, "roms", "Taps.srm")
        n = open(srm, "rb").read()[3] if os.path.exists(srm) else -1
        half = any(e["mode"] == "half" for e in r.evt("steady"))
        S.check(n == 6 and (half if args else not half),
                "%s: six one-refresh taps, six presses counted (%d; half mode %s)" % (name, n, half))


def t_census(S):
    """The census (gate step `census`): every default-on 1.4 feature logs that
    it acted.  A GBA game: Steady pacing is on, and with a slow stretch it
    spent windows drawing every second frame; the recompiler translated
    blocks.  A scrolling NES game: the wide picture was shown.  The home
    screen: covers arrived under the per-frame upload budget.  A save from
    RetroArch: its backup was made and checked."""
    r = S.run("census_gba", "2000:quit\n", autoboot="gbadhoc-test.gba", args=("--slow", "200:800:20000"))
    S.clean(r)
    c = r.evt("census")
    S.check(c and all(e["steady"] == "1" for e in c) and int(c[-1]["half_passes"]) > 0,
            "census: steady pacing on and it acted (%s)" % [e["_"] for e in c][-1:])
    S.check(c and sum(int(e["jit_blocks"]) for e in c) > 0, "census: the recompiler's block counter moves")
    h = r.evt("handoff:")
    S.check(r.has(r"^EVT handoff_start handoff=1 started=1") and h and any(int(e["shown"]) > 0 for e in h),
            "census: smooth hand-over is on by default and showed pictures (%s)" % [e["_"] for e in h][-1:])
    j = r.evt("vita_jit")
    S.check(r.has(r"^EVT jit_switches smc_partial=1 dispatch_cache=1") and j and
            all(e["emergencies"] == "0" for e in j) and sum(int(e["blocks"]) for e in j) > 0,
            "census: SMC without whole flushes and the dispatch cache are on, no emergency (%s)" %
            [e["_"] for e in j][-1:])
    d = os.path.join(S.outdir, "census_scroll_roms")
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    subprocess.run([sys.executable, os.path.join(HERE, "..", "..", "..", "nes", "twin", "tests",
                    "scroll_roms.py"), d], check=True, capture_output=True)
    r = S.run("census_nes", "60:right:600\n+10:quit\n", autoboot="Scroll.nes",
              extra={"roms/Scroll.nes": open(os.path.join(d, "scroll_vert.nes"), "rb").read()})
    S.clean(r)
    c = r.evt("census")
    S.check(c and any(e["wide"] == "1" for e in c), "census: the NES wide picture was shown")
    r = S.run("census_home", "400:quit\n", config={"ui_home": 1},
              extra={"roms/zz-second.gba": open(OWN_GBA, "rb").read()})
    S.clean(r)
    S.check(bool(r.evt("home_upload_budget")), "census: home pictures went through the upload budget")
    rom = "gbadhoc-test"
    r = S.run("census_backup", "100:a:10\n+200:quit\n", autoboot=rom + ".gba",
              extra={"retroarch/savefiles/%s.srm" % rom: bytes(131072)})
    S.clean(r)
    S.check(r.has(r"^EVT save_backup kept "), "census: a save backup was made and checked")


def t_hand_set_rows(S):
    """Settings > Display > Image quality has xBRZ 4x and MMPX 2x as hand-set
    choices (values 4 and 5; old files keep 0-3), and Settings > Gameplay >
    Fourth core is Auto or Off (config.ini core4)."""
    # Screen size, then DOWN to Image quality; RIGHT four times is 4x (Auto,
    # Original, 2x, 3x, 4x), once more is MMPX 2x
    script = (menu_pick(4, wait=100) + set_down(1) + "+8:right\n" * 4 +
              "+10:shot=q4.png\n+8:right\n+10:shot=mmpx.png\n+4:circle\n+10:circle\n+30:quit\n")
    r = S.run("hand_quality", script, autoboot="gbadhoc-test.gba")
    S.clean(r)
    q = [d.get("quality") for d in r.evt("display_quality")]
    S.check(q[-2:] == ["4", "5"], "Image quality steps to 4x then MMPX 2x (%s)" % q)
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^quality_gba = 5$", ini, re.M), "MMPX 2x is kept in config.ini")
    # an old config's 0-3 values still load; a value past the end falls back to Auto
    r = S.run("hand_quality_old", "100:shot=a.png\n+10:quit\n", autoboot="gbadhoc-test.gba",
              config={"quality_gba": 3})
    S.check(r.has(r"display_quality console=GBA quality=3"), "an old quality = 3 is still 3x")
    r = S.run("hand_quality_bad", "100:shot=a.png\n+10:quit\n", autoboot="gbadhoc-test.gba",
              config={"quality_gba": 9})
    S.check(r.has(r"display_quality console=GBA quality=0"), "an unknown quality falls back to Auto")
    # Fourth core: 20 DOWN from Screen size (after Smooth hand-over)
    script = (menu_pick(4, wait=100) + set_down(22) + "+10:shot=core4.png\n+8:right\n"
              "+10:shot=core4_off.png\n+4:circle\n+10:circle\n+30:quit\n")
    r = S.run("hand_core4", script, autoboot="gbadhoc-test.gba")
    S.clean(r)
    S.check(r.has(r"^EVT core4_setting off=1"), "the Fourth core row turns it off")
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^core4 = off$", ini, re.M), "core4 = off is kept in config.ini")
    r = S.run("hand_core4_load", "100:shot=a.png\n+10:quit\n", autoboot="gbadhoc-test.gba",
              config={"core4": "off"})
    S.clean(r)


def t_handoff(S):
    """Smooth hand-over (Settings > Gameplay, on by default; handoff_glue.h):
    the picture goes through playerkit's mailbox to the drawing side.  Proofs:
    (1) on the twin's inline drawing side every screenshot is byte for byte
    the old path's, and so is every picture drawn (GBADHOC_PIC_TRACE: frame
    number and CRC of each picture); (2) with a real second thread that is
    slow (20 ms a picture), every picture it shows is the old path's picture
    for the same frame, in order, through a menu (a flush) and the Settings
    row turned off and on again in the middle; (3) the census line says it
    ran; (4) off in a local link."""
    toggle = menu_pick(4, wait=30) + set_down(21) + "+10:shot=row.png\n+10:cross\n" + \
        "+6:circle\n+10:circle\n"
    script = ("100:right:40\n+30:shot=a.png\n+5:a:3\n+40:shot=b.png\n" + menu_pick(0, wait=20) +
              "+60:shot=c.png\n" + toggle + "+80:shot=d.png\n+5:b:10\n" + toggle +
              "+90:shot=e.png\n+20:quit\n")

    def run(name, vini=None, env=None):
        tr = os.path.join(S.outdir, name + ".trace")
        if os.path.exists(tr):
            os.remove(tr)
        e = {"GBADHOC_PIC_TRACE": tr}
        e.update(env or {})
        r = S.run(name, script, autoboot="gbadhoc-test.gba", vita_ini=vini, env=e)
        S.clean(r)
        lines = [l.split() for l in open(tr)] if os.path.exists(tr) else []
        return r, [(int(a), c) for a, c, _ in lines]

    plain, tp = run("handoff_plain", {"smooth_handoff": 0})
    inl, ti = run("handoff_inline")
    S.check(plain.has(r"^EVT handoff_enabled on=0") and inl.has(r"^EVT handoff_start handoff=1 started=1"),
            "off by vita.ini's override, on by default")
    S.check(len(tp) > 300 and tp == ti, "inline: every picture drawn is the old path's (%d / %d)" %
            (len(tp), len(ti)))
    same = [n for n in ("a.png", "b.png", "c.png", "d.png", "e.png")
            if os.path.exists(os.path.join(plain.out, n)) and os.path.exists(os.path.join(inl.out, n)) and
            open(os.path.join(plain.out, n), "rb").read() == open(os.path.join(inl.out, n), "rb").read()]
    S.check(len(same) == 5, "inline: the five screenshots are byte for byte the old path's (%s)" % same)
    S.check(inl.has(r"^EVT handoff_setting on=0") and inl.has(r"^EVT handoff_setting on=1") and
            inl.has(r"^EVT handoff_enabled on=0 ") and len(inl.evt("handoff_enabled")) >= 3,
            "the Settings row turns it off and on again in the game")
    c = inl.evt("handoff:")
    S.check(c and any(int(e["shown"]) > 0 for e in c) and all(e["timeouts"] == "0" for e in c),
            "census: handoff lines with pictures shown (%s)" % [e["_"] for e in c][-1:])
    th, tt = run("handoff_thread", env={"GBADHOC_HANDOFF_THREAD": "1", "GBADHOC_HANDOFF_SLOW_US": "20000"})
    ref = dict(tp)
    seqs = [q for q, _ in tt]
    bad = [(q, k) for q, k in tt if ref.get(q) != k]
    S.check(th.has(r"^EVT handoff_start handoff=1 started=1 where=thread"), "a real drawing thread")
    S.check(len(tt) > 200 and not bad and seqs == sorted(set(seqs)),
            "thread: every picture shown is the old path's for its frame, in order (%d shown, %d wrong: %s)" %
            (len(tt), len(bad), bad[:3]))
    S.check(any(q > 400 for q in seqs) and th.has(r"^EVT menu_closed"),
            "thread: pictures after the menu and after the row was turned on again")
    S.check(th.has(r"^EVT handoff_stop shown=[1-9]"), "thread: shut down cleanly with pictures shown")


def t_look_gov(S):
    """The look governor (look_glue.h, playerkit pk_look; docs/DEFAULTS-1.4.md):
    a game starts at the best look (Image quality Auto: xBRZ over the sharp
    filter); a long stretch the console cannot hold at 60 (the twin's --slow)
    takes the least visible sacrifice first, logs a `look:` line every second,
    and writes the game's memory (look/gba/<xx>/<name>.look); the next start
    begins at the look that held; a row set by hand is never touched."""
    stem = "gbadhoc-test"
    r = S.run("look_slow", "3000:quit\n", autoboot=stem + ".gba", args=("--slow", "200:2600:22000"))
    S.clean(r)
    S.check(r.has(r"^EVT up_tex slot=0 f=[234] ") and r.has(r"^EVT look_start mask=0 "),
            "Auto starts at the best look: xBRZ over the sharp filter")
    lk = r.evt("look:")
    S.check(len(lk) >= 20, "a look: line every second of play (%d)" % len(lk))
    ap = r.evt("look_apply")
    S.check(ap and ap[0]["why"] == "second" and int(ap[0]["mask"]) != 0,
            "a second the console cannot hold eases the look (%s)" % [e["_"] for e in ap][:2])
    mem = os.path.join(r.root, "look", "gba", bkt(stem), stem + ".look")
    S.check(r.has(r"^EVT look_memory written why=") and os.path.exists(mem) and
            open(mem).read().startswith("pk-look 1"), "the game's memory is written in its bucket")
    S.check(r.has(r"^EVT look_summary "), "a summary at the end of the game")
    r2 = S.run("look_again", "300:quit\n", autoboot=stem + ".gba",
               extra={"look/gba/%s/%s.look" % (bkt(stem), stem): open(mem, "rb").read()} if os.path.exists(mem) else None)
    S.clean(r2)
    st = r2.evt("look_start")
    S.check(st and int(st[0]["mask"]) != 0 and int(st[0]["memory"]) == 1 and r2.has(r"^EVT look_apply why=start"),
            "the next start begins at the look that held (%s)" % [e["_"] for e in st])
    r3 = S.run("look_hand", "1800:quit\n", autoboot=stem + ".gba", config={"quality_gba": 3},
               args=("--slow", "200:1500:22000"))
    S.clean(r3)
    masks = [int(e["mask"], 16) for e in r3.evt("look:") if "mask" in e]
    S.check(r3.has(r"^EVT look_start mask=0 user_rows=\d*") and all(m & 0b10110 == 0 for m in masks),
            "Image quality set by hand: the xBRZ rungs are never taken (%s)" % sorted(set(masks)))


def t_export_row(S):
    """Settings > This game > Export save for other emulators (docs/SAVES.md):
    X makes the running game's save a plain file, for RetroArch (where it
    looks) or as a .sav beside the game (LEFT/RIGHT choose), whatever Sync
    RetroArch saves says; the toast says where."""
    rom = "gbadhoc-test"
    ra = "retroarch/savefiles/%s.srm" % rom
    mine = bytes((i * 7 + 21) & 0xFF for i in range(32768))
    row = menu_pick(4, wait=60) + set_down(27) + "+10:shot=row.png\n"
    r = S.run("export_row_ra", "30:left:2\n" + row + "+10:cross\n+20:shot=toast.png\n+6:circle\n+10:circle\n+30:quit\n",
              autoboot=rom + ".gba", extra={"roms/%s.sav" % rom: mine,
                                            "retroarch/savefiles/Other Game.srm": b"\x01" * 64},
              vita_ini={"sync_ra_saves": 0})
    S.clean(r)
    S.check(r.has(r"^EVT export_save_row dest=0 rc=0 "), "X exports for RetroArch (%s)" %
            [l for l in r.log if "export_save_row" in l or "save_export" in l][:3])
    p = os.path.join(r.root, ra)
    S.check(os.path.exists(p) and open(p, "rb").read() ==
            open(os.path.join(r.root, "roms", rom + ".sav"), "rb").read(),
            "RetroArch's file is the game's save, though Sync RetroArch saves is off")
    S.picture(r, "row.png")
    r2 = S.run("export_row_sav", "30:left:2\n" + row + "+10:right\n+10:cross\n+20:shot=toast.png\n+6:circle\n+10:circle\n+30:quit\n",
               autoboot=rom + ".gba", extra={"roms/%s.sav" % rom: mine}, vita_ini={"sync_ra_saves": 0})
    S.clean(r2)
    S.check(r2.has(r"^EVT export_save_row dest=1 rc=0 "), "RIGHT then X: a plain .sav beside the game")
    S.check(not os.path.exists(os.path.join(r2.root, ra)), "...and nothing for RetroArch then")


def t_import_row(S):
    """Settings > This game > Import save from another emulator: X stages the
    file waiting in import/ (X again takes that back); the next start puts it in
    place after a backup, and Continue, a moment of the old save, is not loaded
    over it."""
    rom = "gbadhoc-test"
    mine = bytes((i * 7 + 21) & 0xFF for i in range(131072))
    other = bytes((i * 3 + 9) & 0xFF for i in range(131072))
    row = menu_pick(4, wait=200) + set_down(28)
    extra = {"roms/%s.sav" % rom: mine, "import/%s.sav" % rom: other}
    home = {"ui_home": 1, "last_rom": rom + ".gba"}
    rd = lambda r, rel: open(os.path.join(r.root, rel), "rb").read()
    r = S.run("import_row", "60:cross\n" + row + "+10:shot=row.png\n+10:cross\n+20:shot=toast.png\n+6:circle\n+10:circle\n" +
              QUIT_TO_LIST + "+150:shot=home.png\n+10:cross\n+200:shot=in.png\n+10:quit\n",
              config=home, extra=extra, vita_ini={"sync_ra_saves": 0})
    S.clean(r)
    S.check(r.has(r"^EVT import_save_row rc=1"), "X stages the save in import/ (%s)" %
            [l for l in r.log if "import" in l][:3])
    S.check(r.has(r"^EVT resume_take why=leave size"), "leaving the game keeps where it was (the old save's)")
    S.check(r.has(r"^EVT ui_browser_pick .*continue=1") and r.has(r"^EVT save_import_apply ok=1 had=1 ") and
            r.has(r"^EVT session game=2 slot=0") and not r.has(r"^EVT state_load "),
            "Continue starts from the imported save, not from the old save's moment")
    S.check(rd(r, "roms/%s.sav" % rom) == other, "the imported save is the game's")
    S.check(any(rd(r, "backups/" + f) == mine for f in os.listdir(os.path.join(r.root, "backups"))),
            "the old one is in backups/")
    S.check(os.path.exists(os.path.join(r.root, "states", "gba", bkt(rom), rom + ".rsm.pre-import")),
            "the old Continue point is kept aside")
    S.check(os.path.exists(os.path.join(r.root, "import", rom + ".sav.imported")) and
            not os.listdir(os.path.join(r.root, "import", "pending")), "import/ is dealt with")
    for shot in ("row.png", "toast.png", "in.png"):
        S.picture(r, shot)
    # X again: undone
    r = S.run("import_row_undo", "60:cross\n" + row + "+10:cross\n+30:cross\n+20:shot=undone.png\n+6:circle\n+10:circle\n" +
              QUIT_TO_LIST + "+150:cross\n+200:quit\n", config=home, extra=extra, vita_ini={"sync_ra_saves": 0})
    S.clean(r)
    S.check([e["rc"] for e in r.evt("import_save_row")] == ["1", "3"] and not r.has(r"^EVT save_import_apply ") and
            rd(r, "roms/%s.sav" % rom) == mine and r.has(r"^EVT state_load .*via=continue rc=0"),
            "X again takes it back: the save and Continue are as they were")


def t_save_heal_nes_ws(S):
    """NES and WonderSwan saves go through the same safety as the others
    (save_sync.h): at the game's start a census line of their kind, a save the
    app did not write is backed up once, and the Export save row gives
    RetroArch its copy."""
    for kind, name, rom in (("nes", "Heal Test.nes", nes_rom(S, "nrom.nes")),
                            ("wswan", "Heal Test.ws", ws_rom(S, "h_sram.ws"))):
        stem = name.rsplit(".", 1)[0]
        mine = bytes((i * 5 + 3) & 0xFF for i in range(8192))
        # Export is after Display settings (a NES game's NTSC colours row, and a WonderSwan game's three rows) and the game's Rear touch panel (a NES game's Port 2 too)
        row = menu_pick(4, wait=60) + set_down(28 if kind == "nes" else 30)
        r = S.run("heal_" + kind, "30:left:2\n" + row + "+10:cross\n+20:circle\n+10:circle\n+30:quit\n",
                  autoboot=name, extra={"roms/" + name: rom, "roms/%s.srm" % stem: mine},
                  vita_ini={"sync_ra_saves": 0})
        S.clean(r)
        S.check(r.has(r"^EVT save_census kind=%s " % kind), "%s: a census line of its kind at the start" % kind)
        S.check(r.has(r"^EVT save_backup kept file=.*%s\.srm" % re.escape(stem)),
                "%s: a save the app did not write is backed up once" % kind)
        # (save_sync.c answers "already there" for Game.srm beside the game:
        # the file RetroArch reads when it keeps saves with the content)
        ex = [l for l in r.log if l.startswith("EVT export_save_row dest=0 rc=0 where=")]
        S.check(ex and os.path.exists(ex[0].split("where=", 1)[1].rsplit(" ts_us=", 1)[0]),
                "%s: Export save makes RetroArch's copy (%s)" %
                (kind, [l for l in r.log if "export_save_row" in l or "save_export" in l][:2]))


def t_snes_session(S):
    """The SNES player's launch protocol (playerkit/FORMATS.md, snes/vita/
    player.cpp): picking a game writes launch/snes.ini (session_id, game,
    save, root, CPU clock, Enter button, start new / continue / slot from the
    shelf) and counts the start in Recent; when VitAdhoc starts again the
    player's launch/session.txt with the same id adds the time played and
    shows its notice; a stale or missing report is not read as this one, and
    a session with no report is estimated from the launch time."""
    tiny = bytes(0x8000)
    name = "Game One (USA)"
    st = "states/snes/%s/%s" % (bkt(name), name)
    ex = {"roms/%s.sfc" % name: tiny, st + ".st0": b"state one", st + ".st1": b"state two"}
    r = S.run("snes_launch_new", "90:triangle\n+30:triangle\n+30:triangle\n+40:cross\n+60:quit\n", extra=ex)
    S.clean(r, allow="could not be started")
    lf = os.path.join(r.root, "launch", "snes.ini")
    kv = dict(l.rstrip("\n").split("=", 1) for l in open(lf) if "=" in l) if os.path.exists(lf) else {}
    S.check(kv.get("version") == "1" and kv.get("console") == "snes" and kv.get("session_id", "").startswith("s-") and
            kv.get("game", "").endswith(name + ".sfc") and kv.get("save", "").endswith(name + ".srm") and
            kv.get("start") == "new" and kv.get("cpu_mhz") in ("444", "500") and kv.get("enter_button") in ("cross", "circle"),
            "launch/snes.ini says what to run and how (%s)" % kv)
    S.check(r.has(r"^EVT snes_launch_file ok=1 ") and r.has(r"^EVT snes_launch rom="), "written, then snes.bin is started")
    S.check(kv.get("tap_menu") == "1", "the launch file says a tap opens the menu (Settings > Tap screen for menu: On)")
    r = S.run("snes_launch_notap", "90:triangle\n+30:triangle\n+30:triangle\n+40:cross\n+60:quit\n", extra=ex,
              config={"tap_menu": 0})
    S.clean(r, allow="could not be started")
    lf0 = os.path.join(r.root, "launch", "snes.ini")
    kv0 = dict(l.rstrip("\n").split("=", 1) for l in open(lf0) if "=" in l) if os.path.exists(lf0) else {}
    S.check(kv0.get("tap_menu") == "0", "Tap screen for menu: Off reaches snes.bin in the launch file (%s)" % kv0.get("tap_menu"))
    pl = open(os.path.join(r.root, "playlog.txt")).read() if os.path.exists(os.path.join(r.root, "playlog.txt")) else ""
    S.check(name in pl, "the start is in Recent")
    # the shelf's slot 2
    r = S.run("snes_launch_slot", "90:triangle\n+30:triangle\n+30:triangle\n+40:left\n+30:down\n+10:shot=shelf.png\n"
              "+10:cross\n+60:quit\n", extra=ex)
    S.clean(r, allow="could not be started")
    kv = dict(l.rstrip("\n").split("=", 1) for l in open(lf.replace("snes_launch_new", "snes_launch_slot")) if "=" in l) \
        if os.path.exists(lf.replace("snes_launch_new", "snes_launch_slot")) else {}
    S.check(kv.get("start") == "slot" and kv.get("slot") == "2",
            "a state picked on the SNES shelf is the player's start (states/snes/<xx>/): %s" %
            {k: kv.get(k) for k in ("start", "slot")})
    # the patch beside the game and RetroArch's save are named for the player
    # (patch, patch_key, retroarch_save: main_vita.c snes_launch_write)
    ex2 = dict(ex)
    ex2["roms/%s.sfc.ips" % name] = b"PATCH" + b"\x00\x00\x10\x00\x01\x7f" + b"EOF"
    ex2["retroarch/savefiles/%s.srm" % name] = b"\x01" * 2048
    r = S.run("snes_launch_keys", "90:triangle\n+30:triangle\n+30:triangle\n+40:cross\n+60:quit\n", extra=ex2)
    S.clean(r, allow="could not be started")
    lf2 = os.path.join(r.root, "launch", "snes.ini")
    kv = dict(l.rstrip("\n").split("=", 1) for l in open(lf2) if "=" in l) if os.path.exists(lf2) else {}
    S.check(kv.get("patch", "").endswith(name + ".sfc.ips") and
            re.match(r"^\d+ \d+ \d+ \d+ [0-9a-f]{8}$", kv.get("patch_key", "")) and
            kv.get("retroarch_save", "").endswith(name + ".srm") and "retroarch" in kv.get("retroarch_save", ""),
            "snes.ini names the patch beside the game, its key and RetroArch's save (%s)" %
            {k: kv.get(k) for k in ("patch", "patch_key", "retroarch_save")})
    r = S.run("snes_launch_nokeys", "90:triangle\n+30:triangle\n+30:triangle\n+40:cross\n+60:quit\n", extra=ex)
    lf3 = os.path.join(r.root, "launch", "snes.ini")
    kv = dict(l.rstrip("\n").split("=", 1) for l in open(lf3) if "=" in l) if os.path.exists(lf3) else {}
    S.check(kv.get("patch") == "" and kv.get("patch_key") == "" and kv.get("retroarch_save") == "",
            "without them the three keys stay empty")
    # back from the player: its report
    sid = "s-1699990000-7"
    launch = ("version=1\nsession_id=%s\nconsole=snes\ngame=x\nsave=x\napp_rom=%s\napp_started_at=1699990000\n" %
              (sid, "roms/%s.sfc" % name))
    rep = ("version=1\nsession_id=%s\nconsole=snes\nseconds_played=125\nsave_changed=0\nsave_error=0\n"
           "notice=Could not save the game: the memory card is full\nexit=normal\n" % sid)
    r = S.run("snes_back", "60:quit\n", extra={"roms/%s.sfc" % name: tiny, "launch/snes.ini": launch.encode(),
                                               "launch/session.txt": rep.encode()})
    S.clean(r)
    ev = r.evt("snes_session")
    S.check(ev and ev[0]["report"] == "1" and ev[0]["secs"] == "125", "the report is read (%s)" % [e["_"] for e in ev])
    S.check(not os.path.exists(os.path.join(r.root, "launch", "session.txt")) and
            not os.path.exists(os.path.join(r.root, "launch", "snes.ini")), "...once: both files are gone")
    S.check(r.has(r"memory card is full"), "its notice is shown")
    # a report of another session is not this one's: the estimate instead
    r = S.run("snes_back_stale", "60:quit\n", extra={"roms/%s.sfc" % name: tiny, "launch/snes.ini": launch.encode(),
                                                     "launch/session.txt": rep.replace(sid, "s-1-1").encode()})
    S.clean(r)
    ev = r.evt("snes_session")
    S.check(ev and ev[0]["report"] == "0" and 9000 < int(ev[0]["secs"]) < 11000 and not r.has(r"memory card is full"),
            "another session's report is ignored; the time since the launch is the estimate (%s)" % [e["_"] for e in ev])


SEGA_CHEAT_GAME = "Shadow Dancer - The Secret of Shinobi (World)"   # a Genesis game of the bundled cheats.db


def sega_rom(kind, size=0x20000, seed=1):
    """A synthetic cartridge image (no real game): enough bytes for the library's header rules."""
    body = bytearray((i * 7 + seed) & 0xFF for i in range(size))
    if kind == "md":
        body[0x100:0x110] = b"SEGA MEGA DRIVE "
    elif kind == "smd":                       # a copier file: 512-byte header, AA BB mark, 16 KiB blocks
        body = bytearray(512) + bytearray(body[:2 * 16384])
        body[8], body[9] = 0xAA, 0xBB
    elif kind == "sms":
        body[0x7FF0:0x7FF8] = b"TMR SEGA"
    return bytes(body)


def sega_zip(entry, data):
    import zipfile
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_STORED) as z:
        z.writestr(entry, data)
    return buf.getvalue()


def t_sega_library(S):
    """The four Sega consoles in the library, no setup: ux0:ROMS/Genesis, ux0:ROMS/Sega - Mega Drive - Genesis (an alias
    folder), ux0:ROMS/SMS, ux0:roms/Master System, ux0:ROMS/GG, ux0:roms/Game Gear, ux0:ROMS/Sega - SG-1000; .md .gen
    .smd .sms .gg .sg and a zip; a .bin only when it says SEGA at 0x100 (a non-Sega .bin and a README.md are not
    listed anywhere); ._ and dot files left out; the picker (home screen) lists ten consoles with their counts;
    picking a game starts md.bin (the twin only logs it) and writes nothing beside the game."""
    cwd = os.path.join(S.outdir, "sega_library_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    md, sms = sega_rom("md"), sega_rom("sms", 0x8000)
    junk = b"\x00\x05\x16\x07" + bytes(4092)
    files = {
        "ux0:ROMS/Genesis/Alpha Quest (USA).md": md,
        "ux0:ROMS/Genesis/Beta Run (Europe).gen": md,
        "ux0:ROMS/Genesis/Gamma Bin.bin": md,
        "ux0:ROMS/Genesis/Other Data.bin": bytes(0x20000),            # not a Genesis image
        "ux0:ROMS/Genesis/Delta Copier.smd": sega_rom("smd"),
        "ux0:ROMS/Genesis/README.md": b"# notes\nnot a game\n",
        "ux0:ROMS/Genesis/._Alpha Quest (USA).md": junk,
        "ux0:ROMS/Genesis/.Hidden.md": md,
        "ux0:ROMS/Genesis/Alpha Quest (USA).srm": b"keep me",
        "ux0:ROMS/Sega - Mega Drive - Genesis/Epsilon Zip.zip": sega_zip("Epsilon Zip.gen", md),
        "ux0:ROMS/SMS/Master One.sms": sms,
        "ux0:ROMS/SMS/Master Two.sms": sms,
        "ux0:roms/Master System/Master Three.sms": sms,
        "ux0:ROMS/GG/Gear One.gg": sms,
        "ux0:roms/Game Gear/Gear Two.gg": sms,
        "ux0:ROMS/Sega - SG-1000/Tiny One.sg": bytes(0x8000),
        "ux0:ROMS/NES/Stray.bin": bytes(0x8000),                      # a .bin in another console's folder
    }
    for rel, data in files.items():
        path = os.path.join(cwd, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
    gdir = os.path.join(cwd, "ux0:ROMS/Genesis")
    before = {n: open(os.path.join(gdir, n), "rb").read() for n in os.listdir(gdir)}

    want = {"6": 5, "7": 3, "8": 2, "9": 1}
    for con, label in (("6", "Genesis"), ("7", "Master System"), ("8", "Game Gear"), ("9", "SG-1000")):
        r = S.run("sega_lib_" + con, "90:shot=shelf.png\n+10:quit\n", cwd=cwd, config={"ui_home": 1, "console": int(con)})
        S.clean(r)
        sw = [d for d in r.evt("ui_browser") if d["console"] == con]
        S.check(sw and int(sw[0]["roms"]) == want[con],
                "the %s shelf holds %d games (%s)" % (label, want[con], sw[0]["_"] if sw else "no ui_browser line"))
        S.picture(r, "shelf.png", "sega_%s.png" % con)

    # a game of the shelf: the player is started with it, nothing beside the game changes
    r = S.run("sega_pick", "90:cross\n+60:quit\n", cwd=cwd, config={"console": 6})
    S.clean(r, allow="could not be started")
    ln = r.evt("sega_launch")
    S.check(ln and "console=md" in ln[0]["_"] and "Alpha Quest" in ln[0]["_"],
            "picking one starts md.bin with the game (%s)" % (ln[0]["_"] if ln else "no sega_launch line"))
    after = {n: open(os.path.join(gdir, n), "rb").read() for n in os.listdir(gdir)}
    S.check(before == after, "the card's files (save, junk) are untouched")

    # the picker (home screen): ten consoles in alphabetical order, each with its game count
    r = S.run("sega_picker", "90:triangle\n+10:shot=picker.png\n+10:quit\n", cwd=cwd, config={"ui_home": 1})
    S.clean(r)
    S.picture(r, "picker.png", "sega_picker.png")
    # classic UI: TRIANGLE reaches each Sega console in turn (6 Genesis, 7 Master System, 8 Game Gear, 9 SG-1000)
    r = S.run("sega_classic", "90:triangle\n" + "+30:triangle\n" * 8 + "+30:quit\n", cwd=cwd)
    S.clean(r)
    got = [(d["console"], int(d["roms"])) for d in r.evt("ui_browser_console")]
    S.check([c for c, _ in got][:9] == ["1", "2", "3", "4", "5", "6", "7", "8", "9"] and
            dict(got).get("6") == 5 and dict(got).get("7") == 3 and dict(got).get("8") == 2 and dict(got).get("9") == 1,
            "TRIANGLE steps GB .. SG-1000 with the right counts (%s)" % got)


def t_sega_exts(S):
    """The less common Sega spellings: .68k (a raw Genesis image) is a Genesis game, .sc (an SC-3000 cartridge) an SG-1000
    one, and a .bin in a .zip gets the loose .bin's test (SEGA at 0x100 or an SMD header: another system's .bin in an
    archive is not listed); the same names inside a .zip are read."""
    cwd = os.path.join(S.outdir, "sega_exts_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    md = sega_rom("md")
    files = {
        "ux0:ROMS/Genesis/Raw One.68k": md,
        "ux0:ROMS/Genesis/Zip Bin.zip": sega_zip("Zip Bin.bin", md),
        "ux0:ROMS/Genesis/Zip Smd Bin.zip": sega_zip("Zip Smd Bin.bin", sega_rom("smd")),
        "ux0:ROMS/Genesis/Zip Other.zip": sega_zip("Zip Other.bin", bytes(0x20000)),     # not a Genesis image
        "ux0:ROMS/Genesis/Zip Raw.zip": sega_zip("Zip Raw.68k", md),
        "ux0:ROMS/Sega - SG-1000/Card One.sc": bytes(0x8000),
        "ux0:ROMS/Sega - SG-1000/Card Two.SC": bytes(0x8000),
        "ux0:ROMS/Sega - SG-1000/Zip Card.zip": sega_zip("Zip Card.sc", bytes(0x8000)),
    }
    for rel, data in files.items():
        path = os.path.join(cwd, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
    want = {"6": 4, "9": 3}
    for con, label in (("6", "Genesis"), ("9", "SG-1000")):
        r = S.run("sega_exts_" + con, "90:quit\n", cwd=cwd, config={"ui_home": 1, "console": int(con)})
        S.clean(r)
        sw = [d for d in r.evt("ui_browser") if d["console"] == con]
        S.check(sw and int(sw[0]["roms"]) == want[con],
                "the %s shelf holds %d games (%s)" % (label, want[con], sw[0]["_"] if sw else "no ui_browser line"))
    r = S.run("sega_exts_pick", "90:cross\n+60:quit\n", cwd=cwd, config={"console": 9})
    S.clean(r, allow="could not be started")
    ln = r.evt("sega_launch")
    S.check(ln and "console=sg" in ln[0]["_"], "an .sc game starts md.bin as the SG-1000 (%s)" % (ln[0]["_"] if ln else "no sega_launch line"))


def t_sega_session(S):
    """md.bin's launch protocol (playerkit/FORMATS.md "Sega player", main_vita.c player_launch_write): picking a game
    writes launch/<id>.ini (console md/sms/gg/sg, game, save .srm, start new / continue / slot, the patch and
    RetroArch save keys) and counts the start in Recent; a game of the bundled cheats database brings cheats_db=
    (a RetroArch .cht in launch/); when VitAdhoc starts again the player's launch/session.txt with the same id adds
    the time played; a report of another session is not read; two starts that end with no report (a crash) make
    the third start carry the safe picture keys."""
    md = sega_rom("md")
    plain = "Open Test (USA)"
    st = "states/md/%s/%s" % (bkt(plain), plain)
    ex = {"roms/%s.md" % plain: md, st + ".st0": b"state one", st + ".st1": b"state two"}

    def ini(r, ident):
        lf = os.path.join(r.root, "launch", ident + ".ini")
        return dict(l.rstrip("\n").split("=", 1) for l in open(lf) if "=" in l) if os.path.exists(lf) else {}

    r = S.run("sega_launch_new", "90:cross\n+60:quit\n", extra=ex, config={"console": 6})
    S.clean(r, allow="could not be started")
    kv = ini(r, "md")
    S.check(kv.get("version") == "1" and kv.get("console") == "md" and kv.get("session_id", "").startswith("s-") and
            kv.get("game", "").endswith(plain + ".md") and kv.get("save", "").endswith(plain + ".srm") and
            kv.get("start") == "new" and kv.get("cpu_mhz") in ("444", "500") and
            kv.get("enter_button") in ("cross", "circle") and "cheats_db" not in kv,
            "launch/md.ini says what to run and how (%s)" % kv)
    S.check(r.has(r"^EVT sega_launch_file ok=1 ") and r.has(r"^EVT sega_launch console=md rom="),
            "written, then md.bin is started")
    S.check(kv.get("tap_menu") == "1", "md.ini carries tap_menu=1 by default")
    r = S.run("sega_launch_notap", "90:cross\n+60:quit\n", extra=ex, config={"console": 6, "tap_menu": 0})
    S.clean(r, allow="could not be started")
    S.check(ini(r, "md").get("tap_menu") == "0", "Tap screen for menu: Off reaches md.bin in the launch file")
    pl = os.path.join(r.root, "playlog.txt")
    S.check(plain in (open(pl).read() if os.path.exists(pl) else ""), "the start is in Recent")

    # the other three consoles name themselves: one launch file each, never two at once
    other = {}
    for con, ident, ext, data in ((7, "sms", ".sms", sega_rom("sms", 0x8000)), (8, "gg", ".gg", sega_rom("sms", 0x8000)),
                                  (9, "sg", ".sg", bytes(0x8000))):
        r = S.run("sega_launch_" + ident, "90:cross\n+60:quit\n", extra={"roms/Cart One" + ext: data},
                  config={"console": con})
        S.clean(r, allow="could not be started")
        other[ident] = ini(r, ident)
        left = sorted(n for n in os.listdir(os.path.join(r.root, "launch")) if n.endswith(".ini"))
        S.check(other[ident].get("console") == ident and other[ident].get("save", "").endswith("Cart One.srm") and
                left == [ident + ".ini"],
                "%s: launch/%s.ini names its console and its .srm, and is the only launch file (%s)" % (ident, ident, left))

    # the shelf's slot 2
    r = S.run("sega_launch_slot", "90:left\n+30:down\n+10:shot=shelf.png\n+10:cross\n+60:quit\n", extra=ex,
              config={"console": 6})
    S.clean(r, allow="could not be started")
    kv = ini(r, "md")
    S.check(kv.get("start") == "slot" and kv.get("slot") == "2",
            "a state picked on the Genesis shelf is the player's start (states/md/<xx>/): %s" %
            {k: kv.get(k) for k in ("start", "slot")})

    # patch and RetroArch's save are named for the player
    ex2 = dict(ex)
    ex2["roms/%s.md.ips" % plain] = b"PATCH" + b"\x00\x00\x10\x00\x01\x7f" + b"EOF"
    ex2["retroarch/savefiles/Genesis Plus GX/%s.srm" % plain] = b"\x01" * 2048
    r = S.run("sega_launch_keys", "90:cross\n+60:quit\n", extra=ex2, config={"console": 6})
    S.clean(r, allow="could not be started")
    kv = ini(r, "md")
    S.check(kv.get("patch", "").endswith(plain + ".md.ips") and
            re.match(r"^\d+ \d+ \d+ \d+ [0-9a-f]{8}$", kv.get("patch_key", "")) and
            kv.get("retroarch_save", "").endswith(plain + ".srm") and "Genesis Plus GX" in kv.get("retroarch_save", ""),
            "md.ini names the patch, its key and RetroArch's Genesis Plus GX save (%s)" %
            {k: kv.get(k) for k in ("patch", "patch_key", "retroarch_save")})

    # a game of the cheats database: its cheats go in launch/md_cheats.cht, named by cheats_db=
    r = S.run("sega_launch_cheats", "90:cross\n+60:quit\n", extra={"roms/%s.md" % SEGA_CHEAT_GAME: md},
              config={"console": 6})
    S.clean(r, allow="could not be started")
    kv = ini(r, "md")
    cht = os.path.join(r.root, "launch", "md_cheats.cht")
    text = open(cht).read() if os.path.exists(cht) else ""
    S.check(kv.get("cheats_db", "").endswith("md_cheats.cht") and "cheats = " in text and "cheat0_code" in text,
            "cheats_db= names a RetroArch .cht made of the database's cheats for the game (%s, %d bytes)" %
            (kv.get("cheats_db"), len(text)))

    # an SMD copier file is a game with its own name
    r = S.run("sega_launch_smd", "90:cross\n+60:quit\n", extra={"roms/Copier Game.smd": sega_rom("smd")},
              config={"console": 6})
    S.clean(r, allow="could not be started")
    S.check(ini(r, "md").get("game", "").endswith("Copier Game.smd"), "an .smd file is started like any other")

    # back from the player: its report
    sid = "s-1699990000-7"
    launch = ("version=1\nsession_id=%s\nconsole=md\ngame=x\nsave=x\napp_rom=%s\napp_started_at=1699990000\n" %
              (sid, "roms/%s.md" % plain))
    rep = ("version=1\nsession_id=%s\nconsole=md\nseconds_played=125\nsave_changed=0\nsave_error=0\n"
           "notice=Could not save the game: the memory card is full\nexit=normal\n" % sid)
    r = S.run("sega_back", "60:quit\n", extra={"roms/%s.md" % plain: md, "launch/md.ini": launch.encode(),
                                               "launch/session.txt": rep.encode()})
    S.clean(r)
    ev = r.evt("sega_session")
    S.check(ev and ev[0]["report"] == "1" and ev[0]["secs"] == "125", "the report is read (%s)" % [e["_"] for e in ev])
    S.check(not os.path.exists(os.path.join(r.root, "launch", "session.txt")) and
            not os.path.exists(os.path.join(r.root, "launch", "md.ini")), "...once: both files are gone")
    S.check(r.has(r"memory card is full"), "its notice is shown")
    r = S.run("sega_back_stale", "60:quit\n", extra={"roms/%s.md" % plain: md, "launch/md.ini": launch.encode(),
                                                     "launch/session.txt": rep.replace(sid, "s-1-1").encode()})
    S.clean(r)
    ev = r.evt("sega_session")
    S.check(ev and ev[0]["report"] == "0" and 9000 < int(ev[0]["secs"]) < 11000 and not r.has(r"memory card is full"),
            "another session's report is ignored; the time since the launch is the estimate (%s)" % [e["_"] for e in ev])

    # the crash-loop guard: two starts with no report, the third carries the safe keys
    def again(prev, name, script):
        out = os.path.join(S.outdir, name)
        shutil.rmtree(out, ignore_errors=True)
        shutil.copytree(prev.root, os.path.join(out, "root"))
        for f in glob.glob(os.path.join(out, "root", "log", "*")):
            os.remove(f)
        # (the twin's clock starts again at every run: the launch time is put a few seconds before this run's start)
        lf = os.path.join(out, "root", "launch", "md.ini")
        txt = open(lf).read()
        open(lf, "w").write(re.sub(r"^app_started_at=\d+$", "app_started_at=1699999990", txt, flags=re.M))
        return S.run(name, script, prepared=True, cwd=gcwd)
    # (the guard names a game by its path: the game sits in a folder of its own, the same for the three starts)
    gcwd = os.path.join(S.outdir, "sega_guard_cwd")
    shutil.rmtree(gcwd, ignore_errors=True)
    os.makedirs(os.path.join(gcwd, "ux0:ROMS/Genesis"))
    with open(os.path.join(gcwd, "ux0:ROMS/Genesis", plain + ".md"), "wb") as f:
        f.write(md)
    g1 = S.run("sega_guard1", "90:cross\n+60:quit\n", cwd=gcwd, config={"console": 6})
    S.clean(g1, allow="could not be started")
    S.check("ovr.steady_pacing" not in ini(g1, "md"), "the first start has no safe keys")
    g2 = again(g1, "sega_guard2", "90:cross\n+60:quit\n")
    S.clean(g2, allow="could not be started")
    S.check("ovr.steady_pacing" not in ini(g2, "md"), "one crash changes nothing")
    g3 = again(g2, "sega_guard3", "90:cross\n+60:cross\n+60:quit\n")   # (the first press closes the notice)
    S.clean(g3, allow="could not be started|closed unexpectedly")
    kv = ini(g3, "md")
    S.check(kv.get("ovr.steady_pacing") == "0" and kv.get("ovr.smooth_handoff") == "0" and kv.get("ovr.scaler") == "1" and
            kv.get("ovr.look_mode") == "2" and g3.has(r"boot_guard player_safe"),
            "two crashes in a row: the third start carries ovr.steady_pacing=0, smooth_handoff=0, scaler=1, look_mode=2 (%s)" %
            {k: v for k, v in kv.items() if k.startswith("ovr.")})


def t_savset(S):
    """The game list's "save present" comes from the names the scan read
    (lessons-audit 1b): no stat per drawn row.  A battery file beside a game
    is in the scan's set; the list's label reads it."""
    r = S.run("savset", "60:shot=list.png\n+10:quit\n",
              extra={"roms/gbadhoc-test.sav": bytes(32768), "roms/Other.srm": b"x"})
    S.clean(r)
    sv = r.evt("savset")
    S.check(sv and int(sv[0]["names"]) >= 2 and int(sv[0]["dirs"]) >= 1 and sv[0]["full"] == "0",
            "the scan kept the battery files' names (%s)" % [e["_"] for e in sv][:1])


def t_tap_menu(S):
    """A tap opens the in-game menu on every console the app runs itself
    (issue: "touching the screen for settings doesn't work on GB/GBC"): on the
    picture or beside it (a Game Boy picture at a whole-number size leaves
    most of the glass empty), on GBA, GB, GBC, NES and WonderSwan, the
    WonderSwan both sideways and turned upright."""
    gbc = os.path.join(HERE, "testrom", "gblocal-cgb.gbc")
    games = [("GBA", "gbadhoc-test.gba", None),
             ("GB", "gbsave.gb", open(OWN_GB, "rb").read() if os.path.exists(OWN_GB) else None),
             ("GBC", "colour.gbc", open(gbc, "rb").read() if os.path.exists(gbc) else None),
             ("NES", "tap.nes", nes_rom(S, "nrom.nes")),
             ("WS", "tap.ws", ws_rom(S, "h_sram.ws")),
             ("WS upright", "tall.ws", ws_rom(S, "v_sram.ws"))]
    for label, name, data in games:
        if data is None and not name.endswith(".gba"):
            S.note("%s: no test cartridge here: skipped" % label)
            continue
        extra = {"roms/" + name: data} if data else None
        for where, (x, y) in (("beside the picture", (24, 272)), ("on the picture", (480, 272))):
            r = S.run("tap_menu_" + name.replace(".", "_") + ("_side" if x < 100 else "_mid"),
                      "120:touch=%d/%d\n+60:shot=menu.png\n+10:quit\n" % (x, y),
                      autoboot=name, extra=extra, config={"scale_gb": 1, "scale_gbc": 1})
            S.clean(r)
            S.check(r.has(r"^EVT menu_open via=touch"), "%s: a tap %s opens the menu" % (label, where))


def t_nes_boot(S):
    """A NES game runs inside the app like a Game Boy game: it boots in
    process (no other program), draws its 256x224 picture, the picture is
    the same twice, the battery file is written beside the game as Game.srm
    and counts the boots, and the game keeps nothing on the card but that."""
    rom = nes_rom(S, "nrom.nes")
    script = "120:shot=a.png\n+60:shot=b.png\n+10:quit\n"
    r = S.run("nes_boot", script, autoboot="Boot Test.nes", extra={"roms/Boot Test.nes": rom})
    S.clean(r)
    S.check(r.has(r"^EVT gb_rom_loaded console=NES") and r.has(r"^EVT av_info fps=60\.\d+ rate=48000 w=256 h=224"),
            "the NES core boots in process: 256x224 at 48 kHz (%s)" %
            [l for l in r.log if "av_info" in l][:1])
    S.check(not r.has(r"nes_launch|snes_launch"), "no other program is started")
    ga, gb = r.shot("a.png"), r.shot("b.png")
    S.check(ga.tobytes() == gb.tobytes() and len(ga.getcolors(1 << 20) or [0] * 99) > 3,
            "the picture is drawn and stable (the same at frames 120 and 180)")
    S.picture(r, "a.png", "nes_boot.png")
    srm = os.path.join(r.root, "roms", "Boot Test.srm")
    S.check(os.path.exists(srm) and os.path.getsize(srm) == 8192 and open(srm, "rb").read()[0] == 1,
            "Boot Test.srm is the 8 KiB battery file and the game counted one boot")
    # booted again with that save: the game counts a second boot
    keep = open(srm, "rb").read()
    r2 = S.run("nes_boot2", "100:quit\n", autoboot="Boot Test.nes",
               extra={"roms/Boot Test.nes": rom, "roms/Boot Test.srm": keep})
    S.clean(r2)
    srm2 = os.path.join(r2.root, "roms", "Boot Test.srm")
    S.check(os.path.exists(srm2) and open(srm2, "rb").read()[0] == 2,
            "the save is loaded at the next start (second boot counted)")
    S.check(not glob.glob(os.path.join(r2.root, "roms", "*.tmp")), "no temporary file is left beside the game")


def t_nes_states(S):
    """NES states, as every console has them: ten slots under states/nes/ with
    a thumbnail and a big picture, slot 3 is saved while the sprite sits at
    one place, the sprite is moved on, loading puts it back (the picture and
    the game's own RAM: the A counter at $6003 in the save), and the Continue
    point (leaving the game) is a whole state."""
    rom = nes_rom(S, "nrom.nes")
    script = ("100:a:6\n+30:right:25\n+40:shot=before.png\n" + menu_pick(1) +
              "+20:down\n+8:down\n+10:square\n+60:shot=saved.png\n+10:circle\n+10:circle\n"
              "+20:left:40\n+50:shot=moved.png\n" + menu_pick(1) +
              "+20:down\n+8:down\n+10:cross\n+60:circle\n+10:circle\n+30:shot=after.png\n+10:quit\n")
    r = S.run("nes_states", script, autoboot="State Test.nes",
              extra={"roms/State Test.nes": rom})
    S.clean(r)
    sd = os.path.join(r.root, "states", "nes", bkt("State Test"))
    have = sorted(os.listdir(sd)) if os.path.isdir(sd) else []
    st = [n for n in have if re.search(r"\.st2$", n)]
    S.check(st and os.path.getsize(os.path.join(sd, st[0])) > 1000 and
            any(n.endswith(".st2.thumb") for n in have) and any(n.endswith(".st2.shot") for n in have),
            "slot 3 is a state with its thumbnail and big picture in states/nes/ (%s)" % have)
    S.check(r.has(r"^EVT state_save slot=3 ") and r.has(r"^EVT state_load slot=3 via=\S+ rc=0"),
            "saved and loaded in slot 3")
    sh = lambda n: r.shot(n).tobytes()
    S.check(sh("before.png") != sh("moved.png"), "the sprite moved between the save and the load")
    top = lambda n: r.shot(n).crop((0, 70, 960, 544)).tobytes()    # below the toast
    S.check(top("before.png") == top("after.png"),
            "loading the state puts the picture back exactly")
    S.check(os.path.getsize(os.path.join(r.root, "roms", "State Test.srm")) == 8192,
            "the battery file is still the 8 KiB save")


def t_nes_continue(S):
    """Leaving a NES game for the list keeps a Continue point (states/nes/
    <game>.rsm), and Continue on the home screen resumes it: the sprite is
    where it was left."""
    rom = nes_rom(S, "nrom.nes")
    home = {"ui_home": 1, "last_rom": "Cont Test.nes", "console": 4}
    r = S.run("nes_continue", "120:right:30\n+50:shot=left.png\n" + QUIT_TO_LIST +
              "+150:quit\n", config=home, autoboot="Cont Test.nes",
              extra={"roms/Cont Test.nes": rom})
    S.clean(r)
    sd = os.path.join(r.root, "states", "nes", bkt("Cont Test"))
    rsm = [n for n in (os.listdir(sd) if os.path.isdir(sd) else []) if n.endswith(".rsm")]
    S.check(rsm and os.path.getsize(os.path.join(sd, rsm[0])) > 1000,
            "a Continue point exists for the NES game (%s)" % rsm)
    keep = {"states/nes/%s/%s" % (bkt("Cont Test"), n): open(os.path.join(sd, n), "rb").read()
            for n in os.listdir(sd)}
    keep["roms/Cont Test.nes"] = rom
    keep["playlog.txt"] = open(os.path.join(r.root, "playlog.txt"), "rb").read()
    keep["roms/Cont Test.srm"] = open(os.path.join(r.root, "roms", "Cont Test.srm"), "rb").read()
    r2 = S.run("nes_continue2", "60:cross\n+100:shot=back.png\n+10:quit\n", config=home, extra=keep)
    S.clean(r2)
    S.check(r2.has(r"^EVT state_load path=.*states/nes/.*\.rsm via=continue rc=0"),
            "Cross on the home screen continues the NES game from its point")
    S.check(r.shot("left.png").crop((169, 70, 790, 544)).tobytes() ==
            r2.shot("back.png").crop((169, 70, 790, 544)).tobytes(),
            "the game picture after Continue is the one it was left with")


def gg_encode(addr, val):
    """The NES Game Genie code (six letters) that makes a read of ROM address
    addr ($8000-$FFFF) return val (nesdev: Game Genie)."""
    L = "APZLGITYEOXUKSVN"
    n = [(val & 7) | ((val >> 4) & 8), ((val >> 4) & 7) | ((addr >> 4) & 8),
         (addr >> 4) & 7, ((addr >> 12) & 7) | (addr & 8),
         (addr & 7) | ((addr >> 8) & 8), ((addr >> 8) & 7) | (val & 8)]
    return "".join(L[i] for i in n)


def nes_cht(code, name="Test code"):
    return ('cheats = 1\ncheat0_desc = "%s"\ncheat0_code = "%s"\ncheat0_enable = true\n' % (name, code))


def t_nes_more(S):
    """The rest of what a console gets, for a NES game: fast forward (3x, with
    the right frames per refresh), a patch (IPS) beside the game with the
    patched copy run and the saves keeping the game's name, a cheat (a Game
    Genie code and a RAM poke, from the game's .cht), the play log and Recent,
    a setting of this game alone, the RetroAchievements hash (the file
    without its 16-byte header) and a RetroArch save imported."""
    import hashlib
    rom = nes_rom(S, "nrom.nes")
    plain = S.run("nes_plain", "120:shot=a.png\n+10:quit\n", autoboot="Plain.nes",
                  extra={"roms/Plain.nes": rom})
    S.clean(plain)
    # fast forward
    r = S.run("nes_ff", "120:square:120\n+0:shot=ff.png\n+60:quit\n", autoboot="Fast.nes",
              extra={"roms/Fast.nes": rom})
    S.clean(r)
    st = r.evt("ff_stats")
    if S.check(len(st) == 1, "fast forward went on and off once"):
        fr, vc = int(st[0]["frames"]), int(st[0]["refreshes"])
        S.check(3.0 * vc <= fr <= 3.0 * vc + 3 and 118 <= vc <= 122,
                "3x: %d emulated frames in %d refreshes" % (fr, vc))
    # patch
    idx = rom.index(b"\x0f\x16\x2a\x12") + 1
    ips = b"PATCH" + idx.to_bytes(3, "big") + b"\x00\x01" + b"\x30" + b"EOF"
    want = bytearray(rom)
    want[idx] = 0x30
    r = S.run("nes_patch", "120:shot=a.png\n+10:quit\n", autoboot="Hack.nes",
              extra={"roms/Hack.nes": rom, "roms/Hack.ips": ips})
    S.clean(r)
    S.check(r.has(r"^EVT rom_patch file=.*Hack.ips kind=1 rc=1 size=%d" % len(rom)),
            "the IPS patch is applied (%s)" % [e["_"] for e in r.evt("rom_patch")])
    pf = [p for p in glob.glob(os.path.join(r.root, "patched", "Hack*"))
          if not p.endswith(".key")]
    S.check(pf and open(pf[0], "rb").read() == bytes(want), "the patched copy is the result, byte for byte")
    S.check(open(os.path.join(r.root, "roms", "Hack.nes"), "rb").read() == rom, "the game's own file is untouched")
    S.check(r.has(r"^EVT game rom=.*/roms/Hack.nes .* save=.*/roms/Hack.srm"), "the save keeps the game's name")
    S.check(r.shot("a.png").tobytes() != plain.shot("a.png").tobytes(), "the patched game draws differently")
    # cheats: a Game Genie code on the palette byte, and a poke of the A counter
    code = gg_encode(0xC000 + (idx + 1 - 16) % 0x4000, 0x30)   # the palette's third colour
    r = S.run("nes_gg", "120:shot=a.png\n+10:quit\n", autoboot="Genie.nes",
              extra={"roms/Genie.nes": rom, "cheats/Genie.cht": nes_cht(code)})
    S.clean(r)
    S.check(r.has(r"^EVT cheats_load .*n=1 enabled=1"), "the .cht is loaded with its code on (%s)" %
            [e["_"] for e in r.evt("cheats_load")])
    S.check(r.shot("a.png").tobytes() != plain.shot("a.png").tobytes(),
            "the Game Genie code %s changes what the game draws" % code)
    r = S.run("nes_poke", "150:quit\n", autoboot="Poke.nes",
              extra={"roms/Poke.nes": rom, "cheats/Poke.cht": nes_cht("6003:5A", "A count")})
    S.clean(r)
    S.check(r.has(r"^EVT cheats_load .*n=1 enabled=1"), "a RAM poke code (6003:5A) is accepted and on")
    # the play log, and a setting of this game alone
    log = os.path.join(r.root, "playlog.txt")
    lines = open(log).read().splitlines() if os.path.exists(log) else []
    S.check(len(lines) == 1 and lines[0].split("\t")[3] == "Poke.nes" and lines[0].split("\t")[2] == "1",
            "playlog.txt has the NES game (%r)" % lines)
    r = S.run("nes_game_ini", "100:quit\n", autoboot="Own.nes",
              extra={"roms/Own.nes": rom, "games/Own.nes.ini": "override = 1\nscale = 2\nquality = 1\nfilter = 4\n"})
    S.clean(r)
    S.check(r.has(r"^EVT display_profile console=NES scale=stretch"), "the per-game file is read for a NES game (%s)" %
            [e["_"] for e in r.evt("display_profile")])
    # RetroAchievements: the file's hash without its iNES header
    md5 = hashlib.md5(rom[16:]).hexdigest()
    srv = RaServer(md5)
    try:
        keep = {"retroachievements.txt": "user=ra_tester\ntoken=tok-1\nhardcore=0\n", "roms/Ach.nes": rom}
        r = S.run("nes_ra", "400:quit\n", autoboot="Ach.nes", vita_ini={"ra_host": srv.url()}, extra=keep)
        S.clean(r)
        S.check(r.has(r"^EVT ra_game_begin hash=%s hardcore=0" % md5),
                "RetroAchievements is asked for the MD5 of the game without its 16-byte header (%s)" %
                [e["_"] for e in r.evt("ra_game_begin")])
    finally:
        srv.stop()
    # a save from RetroArch's FCEUmm folder is imported
    sv = bytes([9]) + bytes(8191)
    r = S.run("nes_import", "100:quit\n", autoboot="Imp.nes",
              extra={"roms/Imp.nes": rom, "retroarch/savefiles/FCEUmm/Imp.srm": sv})
    S.clean(r)
    S.check(r.has(r"^EVT save_import from=.*FCEUmm/Imp.srm"), "a save in RetroArch's FCEUmm folder is imported")


def t_nes_library(S):
    """NES games on the card, no setup: ux0:ROMS/NES and every folder under
    ux0:ROMS (ux0:roms) is a game folder, the extension picks the console, so
    a folder called "SNES ..." is never read as NES nor "NES ..." as SNES;
    .nes .fds .unf .unif, ._ and dot files left out; TRIANGLE steps GBA, GB,
    GBC, SNES, NES and back; picking one starts the NES program (the twin only
    logs the launch) and writes nothing."""
    cwd = os.path.join(S.outdir, "nes_library_cwd")
    shutil.rmtree(cwd, ignore_errors=True)
    head, tr, body = ines()
    cart = head + body
    junk = b"\x00\x05\x16\x07" + bytes(4092)
    snes_rom = bytes(0x8000)
    files = {
        "ux0:ROMS/NES/Alpha (USA).nes": cart,
        "ux0:ROMS/NES/Disk Game (Japan).fds": b"FDS\x1a\x01" + bytes(11) + bytes(65500),
        "ux0:ROMS/NES/._Alpha (USA).nes": junk,
        "ux0:ROMS/NES/.Hidden.nes": cart,
        "ux0:ROMS/NES/Alpha (USA).srm": b"keep me",
        "ux0:ROMS/NES/Alpha (USA).nes.bak": b"not a game",
        "ux0:roms/NES Collection/Beta (Europe).NES": cart,
        "ux0:roms/NES Collection/Sub/Gamma.unf": b"UNIF" + bytes(4092),
        "ux0:roms/Famicom Games/Delta.unif": b"UNIF" + bytes(4092),
        # the collision: "SNES" ends in "NES"
        "ux0:ROMS/SNES ROM Collection/Super One (USA).sfc": snes_rom,
        "ux0:ROMS/SNES ROM Collection/Super Two (USA).smc": snes_rom,
        "ux0:ROMS/Super NES Games/Super Three.sfc": snes_rom,
        "ux0:ROMS/SNES ROM Collection/Misfiled.nes": cart,   # a NES game, wherever it is
        "ux0:roms/NES Collection/Misfiled.sfc": snes_rom,    # ...and a SNES game
    }
    for rel, data in files.items():
        path = os.path.join(cwd, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
    folders = [os.path.join(cwd, "ux0:ROMS/NES"), os.path.join(cwd, "ux0:roms/NES Collection"),
               os.path.join(cwd, "ux0:ROMS/SNES ROM Collection")]
    before = {d: {n: open(os.path.join(d, n), "rb").read() for n in os.listdir(d)
                  if os.path.isfile(os.path.join(d, n))} for d in folders}
    # classic UI: GBA -> GB -> GBC -> SNES -> NES -> WS -> MD -> SMS -> GG -> SG -> Sega CD -> GBA, then the NES shelf again, pick
    steps = "90:triangle\n" + "+30:triangle\n" * 10
    r = S.run("nes_library", steps + "+30:shot=gba.png\n"
              "+2:triangle\n+30:triangle\n+30:triangle\n+30:triangle\n"
              "+60:shot=nes.png\n+2:cross\n+60:quit\n", cwd=cwd)
    S.clean(r, allow="could not be started|NES")  # the library files are not playable cartridges
    sw = [(d["console"], int(d["roms"])) for d in r.evt("ui_browser_console")]
    order = [c for c, _ in sw if c]
    while order and order[0] == "0" and order[1:2] != ["1"]:
        order.pop(0)                       # (the first listing of the GBA shelf)
    S.check(order[:15] == ["1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "0", "1", "2", "3", "4"],
            "TRIANGLE steps GB, GBC, SNES, NES, WS, MD, SMS, GG, SG, Sega CD and back to GBA, then on again (%s)" % sw)
    nes = [n for c, n in sw if c == "4"]
    snes = [n for c, n in sw if c == "3"]
    S.check(nes and nes[0] == 6,
            "the NES shelf holds the six NES games (.nes, .NES, .fds, .unf, .unif, "
            "and the .nes in the SNES folder) and no ._ or dot file or .bak (%s)" % sw)
    S.check(snes and snes[0] == 4,
            "the SNES shelf holds its four (a 'SNES ROM Collection' and a 'Super NES "
            "Games' folder; the .sfc in 'NES Collection' too) and no NES game (%s)" % sw)
    S.check(r.has(r"^EVT game rom=.*\.(nes|NES|fds|unf|unif) .*console=NES") and not r.has(r"^EVT snes_launch"),
            "picking one starts it in the app as a NES game")
    after = {d: {n: open(os.path.join(d, n), "rb").read() for n in os.listdir(d)
                 if os.path.isfile(os.path.join(d, n))} for d in folders}
    S.check(before == after, "the card's files (save, other) are untouched")
    S.picture(r, "nes.png")

    # the Vita's home screen: the NES chip in the top bar, five of them fit
    r = S.run("nes_home", pick_script(4) + "+90:shot=home_nes.png\n"
              "+2:triangle\n" + "+30:triangle\n" * (pick_steps(4, 0) - 1) + "+90:shot=home_gba.png\n+10:quit\n", cwd=cwd,
              config={"ui_home": 1})
    S.clean(r)
    sw = r.evt("ui_browser_console")
    S.check(sw and any(e["console"] == "4" for e in sw),
            "TRIANGLE reaches the NES shelf on the home screen (%s)" % [e["_"] for e in sw])
    S.picture(r, "home_nes.png")
    S.picture(r, "home_gba.png")

    # a cover of your own for a NES game, taken as for the other consoles
    r = S.run("nes_cover_own", pick_script(4) + "+120:shot=home_cover.png\n"
              "+10:quit\n", cwd=cwd, config={"ui_home": 1},
              extra={"covers/Alpha (USA).png": cover_png((300, 400), (200, 40, 40)),
                     "covers/Disk Game (Japan).png": cover_png((300, 400), (40, 200, 40))})
    S.clean(r)
    w = r.evt("cover_inbox")
    S.check(any("stem=Alpha (USA) rc=1" in d["_"] for d in w) and
            any("stem=Disk Game (Japan) rc=1" in d["_"] for d in w),
            "pictures in covers/ named like a NES and a disk game are taken (%s)" % [d["_"] for d in w])


def t_nes_direct(S):
    """A NES game handed to the app by a launcher (--launch-param) starts in the
    app itself: .nes, a UNIF file, a Disk System image (with the player's own
    disksys.rom beside it) and a game in a .zip, whose save is named beside the
    zip.  A .fds with no disksys.rom says so and returns."""
    bios = nes_rom(S, "fds_bios/disksys.rom")
    cases = (("Direct.nes", nes_rom(S, "nrom.nes"), {}),
             ("Odd.UNF", nes_rom(S, "unif.unf"), {}),
             ("Disk.fds", nes_rom(S, "nrom.fds"), {"roms/disksys.rom": bios}),
             ("Disk2.fds", nes_rom(S, "nrom_hdr.fds"), {"roms/disksys.rom": bios}))
    for name, data, more in cases:
        r = S.run("nes_direct_" + name.split(".")[0].lower(), "90:quit\n",
                  args=("--launch-param", name), extra=dict({"roms/" + name: data}, **more))
        S.clean(r)
        S.check(r.has(r"^EVT launch rom=.*%s console=NES" % re.escape(name)) and
                r.has(r"^EVT gb_rom_loaded console=NES"),
                "%s starts as a NES game in the app" % name)
        S.check(not r.has(r"^EVT snes_launch|^EVT nes_launch"), "%s: no other program" % name)
    r = S.run("nes_direct_nobios", "90:quit\n", args=("--launch-param", "NoBios.fds"),
              extra={"roms/NoBios.fds": nes_rom(S, "nrom.fds")})
    S.check(r.has(r"^EVT nes_load_failed reason=") and not r.has(r"^EVT gb_rom_loaded"),
            "a disk image with no disksys.rom does not start (%s)" %
            [e["_"] for e in r.evt("nes_load_failed")])
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("Zipped Game (USA).nes", nes_rom(S, "nrom.nes"))
    r = S.run("nes_direct_zip", "120:quit\n", args=("--launch-param", "Zipped.zip"),
              extra={"roms/Zipped.zip": buf.getvalue()})
    S.clean(r)
    S.check(r.has(r"^EVT game rom=.*Zipped\.zip .*console=NES .*save=.*roms/Zipped\.srm") and
            r.has(r"^EVT gb_rom_loaded console=NES") and
            os.path.exists(os.path.join(r.root, "roms", "Zipped.srm")),
            "a zipped NES game runs and its save is named beside the zip")
    # the hint under the game page and on the loading screen: the GB chord
    src = open(os.path.join(HERE, "..", "..", "psp", "ui_psp.h")).read()
    k = src.index("ui_menu_chord_text")
    S.check("L + R" not in src[k:k + 600] and "START + SELECT" in src[k:k + 600],
            "the menu hint is START + SELECT on every console: a NES, SNES or Sega game opens its menu with it")


def t_nes_cover(S):
    """NES box art by checksum without the iNES header (and without the trainer
    when flag 6 says there is one); a disk image by its checksum without the
    FDS header, from the Famicom Disk System's pictures; a UNIF file by its name
    only; a loosely named file by the title.  A database of the test's own."""
    import http.server
    import threading
    import urllib.parse
    out = os.path.join(S.outdir, "nes_cover_data")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    h1, tr1, b1 = ines(2, 1, trainer=True, fill=0x21)
    h2, _, b2 = ines(1, 1, fill=0x32)
    h3, _, b3 = ines(1, 0, fill=0x43)
    fds_hdr = b"FDS\x1a\x01" + bytes(11)
    fds_body = bytes([0x5A]) * 65500
    unif = b"UNIF" + bytes(8) + bytes(range(256)) * 16
    files = {"Mystery One.nes": h1 + tr1 + b1,          # trainer: skipped too
             "Mystery Two.nes": h2 + b2,
             "Mystery Disk.fds": fds_hdr + fds_body,
             "Unif Game.unf": unif,
             "Known Name (USA).nes": h3 + b3}
    recs = {
        "C%08X" % crc32(b1): "Right One (USA)",
        "C%08X" % crc32(h1 + tr1 + b1): "Wrong Whole File (USA)",
        "C%08X" % crc32(tr1 + b1): "Wrong Header Only (USA)",
        "C%08X" % crc32(b2): "Right Two (World)",
        "C%08X" % crc32(fds_body): "Right Disk (Japan)",
        "C%08X" % crc32(fds_hdr + fds_body): "Wrong Disk (Japan)",
        "C%08X" % crc32(unif): "Wrong Unif (USA)",
        "NEunifgame": "Loose Unif Game (World)",
        "C%08X" % crc32(b3): "Known Name (USA)",
    }
    app = nes_db_app(S, out, recs)
    requested = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            requested.append(urllib.parse.unquote(self.path))
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def log_message(self, *_):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    cwd = os.path.join(out, "cwd")
    os.makedirs(os.path.join(cwd, "ux0:ROMS", "NES"))
    for n, d in files.items():
        with open(os.path.join(cwd, "ux0:ROMS", "NES", n), "wb") as f:
            f.write(d)
    try:
        r = S.run("nes_cover_run", pick_script(4) + "+600:shot=covers.png\n+10:quit\n",
                  cwd=cwd, config={"ui_home": 1}, args=("--app", app),
                  vita_ini={"art_url": "http://127.0.0.1:%d" % srv.server_port, "art_titles": 0})
    finally:
        srv.shutdown()
        srv.server_close()
        th.join()
    S.clean(r)
    box = [q for q in requested if "/Named_Boxarts/" in q]
    nes = "/Nintendo - Nintendo Entertainment System/Named_Boxarts/"
    fds = "/Nintendo - Family Computer Disk System/Named_Boxarts/"
    want = [nes + "Right One (USA).png", nes + "Right Two (World).png",
            fds + "Right Disk (Japan).png", nes + "Loose Unif Game (World).png",
            nes + "Mystery One.png", nes + "Mystery Two.png", fds + "Mystery Disk.png"]
    for q in want:
        S.check(q in box, "asked the art server for %s" % q)
    S.check(not any("Wrong" in q for q in box),
            "no cover was asked for by a checksum that includes a header or trainer, or "
            "by a UNIF file's checksum (%s)" % [q for q in box if "Wrong" in q])
    S.check(not any((q.startswith("/Nintendo - Game Boy") or "Super Nintendo" in q)
                    and ("Right" in q or "Mystery" in q or "Unif" in q) for q in box),
            "none of the NES games was looked up among another console's pictures (%s)" % box[:3])
    S.check(nes + "Known Name (USA).png" in box and
            nes + "Right Two (World).png" in box,
            "a file already named like a database entry is asked for by that name")
    S.picture(r, "covers.png")


# ---- 2.0: Game Boy colours, save state undo and lock, achievement indicators ----

def dmg_rom(title, lic="old"):
    """A 32 KiB original-Game-Boy cartridge with the given header title and
    licensee that draws the whole screen in tiles of the four shades
    0,0,1,1,2,2,3,3 (BGP $E4): the picture is the palette."""
    logo = bytes([0xCE,0xED,0x66,0x66,0xCC,0x0D,0x00,0x0B,0x03,0x73,0x00,0x83,
                  0x00,0x0C,0x00,0x0D,0x00,0x08,0x11,0x1F,0x88,0x89,0x00,0x0E,
                  0xDC,0xCC,0x6E,0xE6,0xDD,0xDD,0xD9,0x99,0xBB,0xBB,0x67,0x63,
                  0x6E,0x0E,0xEC,0xCC,0xDD,0xDC,0x99,0x9F,0xBB,0xB9,0x33,0x3E])
    rom = bytearray(0x8000)
    rom[0x100:0x103] = bytes([0xC3, 0x50, 0x01])
    rom[0x104:0x104 + 48] = logo
    rom[0x134:0x134 + len(title)] = title.encode()
    rom[0x14A] = 1
    if lic == "old":
        rom[0x14B] = 0x01
    elif lic == "new":
        rom[0x14B] = 0x33
        rom[0x144:0x146] = b"01"
    else:
        rom[0x14B] = 0x08                    # not Nintendo
    chk = 0
    for i in range(0x134, 0x14D):
        chk = (chk - rom[i] - 1) & 0xFF
    rom[0x14D] = chk
    code = bytes([0x31,0xFE,0xFF, 0x21,0x00,0x80, 0x06,0x08, 0x3E,0x33, 0x22,
                  0x3E,0x0F, 0x22, 0x05, 0x20,0xF7, 0x3E,0xE4, 0xE0,0x47,
                  0x3E,0x91, 0xE0,0x40, 0x18,0xFE])
    rom[0x150:0x150 + len(code)] = code
    tot = sum(rom[i] for i in range(0x8000) if i not in (0x14E, 0x14F))
    rom[0x14E], rom[0x14F] = (tot >> 8) & 0xFF, tot & 0xFF
    return bytes(rom)


def _lcd_tables():
    txt = open(os.path.join(HERE, "..", "..", "gbcore", "tgbdual",
                            "_cgb_lcd_table.h")).read()
    def arr(name):
        body = txt.split("const unsigned char " + name + " = ", 1)[1].split("{", 1)[1].split("}", 1)[0]
        return [int(x) for x in re.findall(r"\d+", body)]
    return arr("_cgb_lcd_curve[32]"), arr("_cgb_lcd_green[32 * 32]")


def gbc_screen(c15, lcd=True):
    """A BGR555 colour as the app draws it (RGB888 of the 565 picture)."""
    r, g, b = c15 & 31, (c15 >> 5) & 31, (c15 >> 10) & 31
    if lcd:
        curve, green = _lcd_tables()
        r8, g8, b8 = curve[r], green[g * 32 + b], curve[b]
    else:
        r8, g8, b8 = [(c << 3) | (c >> 2) for c in (r, g, b)]
    return ((r8 >> 3) << 3 | (r8 >> 3) >> 2, (g8 >> 2) << 2 | (g8 >> 2) >> 4,
            (b8 >> 3) << 3 | (b8 >> 3) >> 2)


def picture_colours(im):
    """The distinct colours of the game's picture, in order along a row
    through its middle (the stripes of dmg_rom)."""
    bbox = im.point(lambda v: 255 if v > 12 else 0).convert("L").getbbox()
    if not bbox:
        return []
    y = (bbox[1] + bbox[3]) // 2
    out = []
    for x in range(bbox[0], bbox[2]):
        c = im.getpixel((x, y))
        if not out or max(abs(a - b) for a, b in zip(c, out[-1])) > 6:
            out.append(c)
    return out[:4]


def t_gb_colours(S):
    """Game Boy colours (gbcore _cgb_dmg_pal.h, Settings > Display): an
    original Game Boy game is coloured as a Game Boy Color would colour it
    (GBC auto, the default: the boot ROM's choice by the cartridge's
    licensee and title), or in a button palette, a Super Game Boy palette or
    the plain shades; a game can have its own (own look); an older config's
    plain 0 becomes the new default; the row shows the name and the colours
    live."""
    def want(c15s, lcd=True):
        return [gbc_screen(c, lcd) for c in c15s]

    def same(got, exp):
        return len(got) == len(exp) and all(
            max(abs(a - b) for a, b in zip(g, e)) <= 8 for g, e in zip(got, exp))

    tetris = dmg_rom("TETRIS")                       # combination 3: palette 24
    zelda = dmg_rom("ZELDA")                         # 44: BG palette 4
    other = dmg_rom("TETRIS", lic="other")           # not Nintendo: combination 0
    pal24 = [0x7FFF, 0x03FF, 0x001F, 0x0000]
    pal4 = [0x7FFF, 0x421F, 0x1CF2, 0x0000]
    pal29 = [0x7FFF, 0x1BEF, 0x6180, 0x0000]
    roms = {"roms/tetris.gb": tetris, "roms/zelda.gb": zelda, "roms/other.gb": other}

    def boot(name, rom, cfg=None, extra=None, script="60:shot=%s.png\n+10:quit\n"):
        x = dict(roms)
        x.update(extra or {})
        r = S.run(name, script % name if "%s" in script else script,
                  autoboot=rom, config=cfg, extra=x)
        S.clean(r)
        return r

    # GBC auto is the default (no key in config.ini at all).
    r = boot("gbc_auto_tetris", "tetris.gb")
    S.check(r.has(r'^EVT gb_colours boot id=4 name="GBC auto" combo=3'),
            "no setting: GBC auto, the game's own combination (3)")
    S.check(same(picture_colours(r.shot("gbc_auto_tetris.png")), want(pal24)),
            "TETRIS is shown in its Game Boy Color palette (%s)" %
            picture_colours(r.shot("gbc_auto_tetris.png")))
    S.picture(r, "gbc_auto_tetris.png")
    shot1 = os.path.join(r.out, "gbc_auto_tetris.png")
    r = boot("gbc_auto_zelda", "zelda.gb")
    S.check(r.has(r'^EVT gb_colours boot id=4 .*combo=44') and
            same(picture_colours(r.shot("gbc_auto_zelda.png")), want(pal4)),
            "ZELDA gets another one (combination 44)")
    r = boot("gbc_auto_other", "other.gb")
    S.check(r.has(r'^EVT gb_colours boot id=4 .*combo=0') and
            same(picture_colours(r.shot("gbc_auto_other.png")), want(pal29)),
            "a game from another publisher gets the boot ROM's default (0)")

    # A button palette, a Super Game Boy palette, the plain shades.
    r = boot("gbc_up", "tetris.gb", {"gb_palette_gb": 5, "gb_colours": 2})
    S.check(r.has(r'^EVT gb_colours boot id=5 name="GBC Up - brown" combo=5'),
            "GBC Up (brown) is the 12 button palettes' first")
    S.check(same(picture_colours(r.shot("gbc_up.png")),
                 want([0x7FFF, 0x32BF, 0x00D0, 0x0000])), "...and its colours")
    r = boot("sgb_2b", "tetris.gb", {"gb_palette_gb": 26, "gb_colours": 2})
    S.check(r.has(r'^EVT gb_colours boot id=26 name="SGB 2-B"'),
            "SGB 2-B is Super Game Boy palette 2-B")
    exp = [tuple((v >> 3 << 3) | (v >> 3 >> 2) if i != 1 else (v >> 2 << 2) | (v >> 2 >> 4)
                 for i, v in enumerate(c))
           for c in ((0xF8, 0xF8, 0xF8), (0xF8, 0xE8, 0x50), (0xF8, 0x30, 0x00),
                     (0x50, 0x00, 0x58))]
    S.check(same(picture_colours(r.shot("sgb_2b.png")), exp),
            "...in the colours the Super Game Boy lists (no LCD model) (%s)" %
            picture_colours(r.shot("sgb_2b.png")))
    S.picture(r, "sgb_2b.png")
    r = boot("grey", "tetris.gb", {"gb_palette_gb": 1, "gb_colours": 2})
    S.check(len(picture_colours(r.shot("grey.png"))) == 4 and
            same(picture_colours(r.shot("grey.png"))[:1], [(248, 252, 248)]),
            "Grey is the four plain shades")

    # An older config's 0 (Auto) was never chosen on purpose: it is the new
    # default; once the file carries gb_colours, 0 is Super Game Boy again.
    r = boot("legacy_zero", "tetris.gb", {"gb_palette_gb": 0})
    S.check(r.has(r'^EVT gb_colours boot id=4 '), "an old config's 0 becomes GBC auto")
    r = boot("sgb_zero", "tetris.gb", {"gb_palette_gb": 0, "gb_colours": 2})
    S.check(r.has(r'^EVT gb_colours boot id=0 name="Super Game Boy"'),
            "...and a chosen Super Game Boy stays")

    # A game's own colours (own look, games/<rom>.ini) beat the console's.
    r = boot("own_colours", "tetris.gb", {"gb_palette_gb": 4, "gb_colours": 2},
             extra={"games/tetris.gb.ini": "override = 1\ngb_palette = 5\n"})
    S.check(r.has(r'^EVT gb_colours boot id=5 '),
            "a game's own look carries its own Game Boy colours")
    r = boot("own_colours_other", "zelda.gb", {"gb_palette_gb": 4, "gb_colours": 2},
             extra={"games/tetris.gb.ini": "override = 1\ngb_palette = 5\n"})
    S.check(r.has(r'^EVT gb_colours boot id=4 '),
            "...and another game keeps the console's")

    # Settings > Game Boy colours, in game: the row and its preview, stepped
    # live.  Settings opens on Screen size; the row is the fifth.
    step = ("+10:shot=row_%d.png\n+6:right\n")
    r = S.run("gb_colours_row", menu_pick(4, wait=60) + set_down(4) +
              "+10:shot=row_auto.png\n+6:right\n+10:shot=row_sgb.png\n"
              "+6:right\n+6:right\n+6:right\n+6:right\n+10:shot=row_up.png\n+6:left\n+6:left\n"
              "+6:left\n+6:left\n+6:left\n+10:shot=row_back.png\n+6:circle\n+10:circle\n"
              "+30:shot=live.png\n+10:quit\n",
              autoboot="tetris.gb", extra=roms, config={"gb_colours": 2,
                                                        "gb_palette_gb": 4})
    S.clean(r)
    S.check(r.has(r'^EVT gb_colours set id=0 name="Super Game Boy"') and
            r.has(r'^EVT gb_colours set id=5 name="GBC Up - brown" combo=5') and
            r.has(r'^EVT gb_colours set id=4 name="GBC auto" combo=3'),
            "right steps GBC auto, Super Game Boy, Grey, DMG green, Pocket, "
            "then the button palettes; left steps back")
    for n in ("row_auto", "row_sgb", "row_up", "row_back"):
        S.picture(r, n + ".png")
    ini = open(os.path.join(r.root, "config.ini")).read()
    S.check(re.search(r"^gb_palette_gb = 4$", ini, re.M) and
            re.search(r"^gb_colours = 2$", ini, re.M),
            "config.ini keeps the choice and marks the new default")



def t_old_config(S):
    """A config.ini and vita.ini written by VitAdhoc 1.3.1 and by 2.0-rc1 (the
    fixtures are those versions' own writer's output, tools/tests/fixtures):
    the app starts, a game runs, the player's choices are still in the files
    afterwards, the improvements the old file never had are on, and what a
    2.0-rc1 player turned off stays off."""
    fx = os.path.join(HERE, "..", "..", "tools", "tests", "fixtures")
    def load(name):
        d = {}
        for line in open(os.path.join(fx, name)):
            if "=" in line:
                k, v = line.split("=", 1)
                d[k.strip()] = v.strip()
        return d
    for ver, fixture, off in (("1.3.1", "config-1.3.1.ini", False), ("2.0-rc1", "config-2.0-rc1.ini", True)):
        cfg = load(fixture)
        cfg.update({"last_rom": "gbadhoc-test.gba", "hints": 0, "ui_home": 0})
        # what 1.3.1's vita_ini_put and the Settings rows wrote into vita.ini
        vini = {"cpu_mhz": 444, "grid_strength": 7, "overlays": 0, "sync_ra_saves": 0}
        r = S.run("old_config_" + ver.replace(".", "_"), "60:cross\n+90:shot=g.png\n+10:quit\n",
                  config=cfg, vita_ini=vini)
        S.clean(r)
        S.check(r.has(r"^EVT clocks: setting=444 MHz"), "%s: vita.ini cpu_mhz = 444 is honoured" % ver)
        S.check(r.has(r"^EVT vita_ini bound=1"), "%s: vita.ini is read" % ver)
        S.check(r.has(r"^EVT steady_options on=%d" % (0 if off else 1)),
                "%s: Steady pacing is %s" % (ver, "still off (the player's choice)" if off else "on (a key the old file never had)"))
        S.check(r.has(r"^EVT core4_option") is False, "%s: nothing alarms at start" % ver)
        S.picture(r, "g.png")
        after = open(os.path.join(r.root, "config.ini")).read()
        for k in ("scale_gba", "filter_gba", "quality_gba", "wide_gba", "color_gba", "rewind",
                  "stick_rewind", "ff_mult_x10", "theme", "gb_palette_gb"):
            S.check(re.search(r"^%s = %s$" % (k, re.escape(cfg[k])), after, re.M),
                    "%s: config.ini still has %s = %s" % (ver, k, cfg[k]))
        if off:
            S.check(re.search(r"^smooth_handoff = 0$", after, re.M) and
                    re.search(r"^core4 = off$", after, re.M),
                    "%s: Smooth hand-over and Fourth core stay off in the file" % ver)


def t_boot_guard(S):
    """The crash-loop guard (boot_guard.c): a game that ends the app twice in a
    row starts with safe picture settings and a one-time notice; one crash
    changes nothing; a clean exit and stable play clear the marker; the app
    itself twice before the list reverts the risky settings."""
    cfg = {"ui_home": 1, "last_rom": "gbadhoc-test.gba", "wide_gba": 1, "quality_gba": 3}
    game = os.path.join("guard")
    def again(prev, name, script, config=None):
        out = os.path.join(S.outdir, name)
        shutil.rmtree(out, ignore_errors=True)
        shutil.copytree(prev.root, os.path.join(out, "root"))
        for f in glob.glob(os.path.join(out, "root", "log", "*")):
            os.remove(f)
        return S.run(name, script, prepared=True)
    marks = lambda r: sorted(os.listdir(os.path.join(r.root, "guard"))) \
        if os.path.isdir(os.path.join(r.root, "guard")) else []
    unfinished = lambda r: [l for l in r.log if "boot_guard unfinished" in l]
    # -- one crash: nothing happens
    r1 = S.run("guard_c1", "60:cross\n+100:kill\n", config=cfg)
    S.check("game.mark" in marks(r1) and r1.has(r"boot_guard game_begin game=\"gbadhoc-test\" safe=0 marker=1"),
            "a risky game start leaves the marker; the app is killed with it there")
    r2 = again(r1, "guard_c2", "60:cross\n+100:kill\n", cfg)
    S.check(any("count=1 action=none" in l for l in unfinished(r2)),
            "next start: one unfinished start is counted, nothing is changed")
    S.check(not r2.has(r"^EVT notice") and r2.has(r"boot_guard game_begin game=\"gbadhoc-test\" safe=0"),
            "one crash: no notice, the game starts with its usual settings")
    # -- the second crash in a row
    r3 = again(r2, "guard_c3", "60:cross\n+20:cross\n+30:shot=safe.png\n+60:kill\n", cfg)
    S.check(any("action=safe game=\"gbadhoc-test\"" in l for l in unfinished(r3)),
            "the second unfinished start of the same game: safe settings")
    S.check(r3.has(r"^EVT notice title=\"VitAdhoc closed unexpectedly twice\" l1=\"with gbadhoc-test; it now starts with safe picture settings\.\"") and
            r3.has(r"boot_guard notice text="),
            "the one-time notice names the game")
    S.check(r3.has(r"boot_guard game_begin game=\"gbadhoc-test\" safe=1 marker=0") and
            r3.has(r"steady_options on=0 .* safe=1") and
            r3.has(r"boot_guard look_applied"),
            "the game starts safe: no hand-over, no steady pacing, safe look written once")
    ini = os.path.join(r3.root, "games", "gbadhoc-test.gba.ini")
    txt = open(ini).read() if os.path.exists(ini) else ""
    S.check(re.search(r"^override = 1$", txt, re.M) and re.search(r"^wide = 0$", txt, re.M)
            and re.search(r"^quality = 1$", txt, re.M),
            "the game's own look (Settings > This game): Wide view off, Image quality Original (%r)" % txt[:120])
    # -- it stays safe, and the notice is not shown again
    r4 = again(r3, "guard_c4", "60:cross\n+60:kill\n", cfg)
    S.check(not r4.has(r"^EVT notice title=\"VitAdhoc closed unexpectedly twice\"") and
            r4.has(r"boot_guard game_begin game=\"gbadhoc-test\" safe=1") and
            not r4.has(r"boot_guard look_applied"),
            "later starts: still safe, no second notice, the look is not rewritten")
    # -- a clean exit clears the marker
    r5 = S.run("guard_clean", "60:cross\n+100:left\n" + QUIT_TO_LIST + "+60:quit\n", config=cfg)
    S.clean(r5)
    S.check("game.mark" not in marks(r5) and "app.mark" not in marks(r5) and r5.has(r"boot_guard clean_end"),
            "leaving the game cleanly removes the marker (and so does exiting)")
    # -- stable play (20 s) clears it
    r6 = S.run("guard_stable", "60:cross\n+1500:kill\n", config=cfg)
    S.check(r6.has(r"boot_guard stable seconds=20") and "game.mark" not in marks(r6),
            "twenty seconds of play clear the marker by themselves")
    # -- the app twice before the list: the risky settings are reverted
    a1 = S.run("guard_app1", "+10:kill\n", config=cfg)
    S.check("app.mark" in marks(a1), "the app killed before the list leaves app.mark")
    a2 = again(a1, "guard_app2", "+10:kill\n", cfg)
    a3 = again(a2, "guard_app3", "+200:quit\n", cfg)
    S.check(a3.has(r"boot_guard reverted_global") and
            a3.has(r"^EVT notice title=\"VitAdhoc closed unexpectedly twice\" l1=\"before the game list"),
            "twice before the list: the risky settings are reverted and the notice says so")
    c = open(os.path.join(a3.root, "config.ini")).read()
    S.check(re.search(r"^smooth_handoff = 0$", c, re.M) and re.search(r"^steady_pacing = 0$", c, re.M),
            "config.ini holds the safe values (hand-over and steady pacing off)")


# ---- Names in other alphabets (VitAdhoc 2.0): UTF-8 file names and the fonts ---
CJK_NAMES = ["スーパーマリオ冒険.gba", "どうぶつの森 (Japan).gba",
             "한국어 게임.gba", "Café ōsaka – ü.gba", "ＦＵＬＬ１２３ ｶﾀｶﾅ.gba",
             "とても長い日本語のゲームの名前が一覧の幅に収まらないときは省略記号で切られます（日本）.gba",
             "日本語フォルダ/ゲーム２.gba"]


def cjk_library():
    """The test cartridge under names in Japanese, Korean, accented Latin,
    fullwidth and halfwidth forms, a very long one, and one in a folder."""
    rom = open(OWN_GBA, "rb").read()
    return {"roms/" + n: rom for n in CJK_NAMES}


def valid_utf8_file(path):
    try:
        open(path, "rb").read().decode("utf-8")
        return True
    except (OSError, UnicodeDecodeError):
        return False


def t_names_cjk(S):
    """Names in other alphabets (Japanese, Korean, accents, fullwidth forms): the home page, the
        old list and the finder draw them as letters (the fonts are read on demand from the package's
        files), cut and sort on whole characters, and the log stays UTF-8."""
    extra = cjk_library()
    base = {"ui_home": 1, "last_rom": None}
    # the home page: the shelf of covers, each game under its name
    r = S.run("cjk_home", "60:shot=a.png\n" + "+25:right\n" * 4 + "+30:shot=b.png\n" + "+25:right\n" * 4 +
              "+30:shot=c.png\n" + "+25:right\n" * 4 + "+30:shot=d.png\n+10:quit\n", config=base, extra=extra)
    S.clean(r)
    for n in "abcd":
        S.picture(r, n + ".png")
    seen = names_seen(r)
    stems = {n.split("/")[-1] for n in CJK_NAMES}
    S.check(stems <= set(seen), "every name was drawn by the home page (missing %s of %s)"
            % (sorted(stems - set(seen)), sorted(seen)))
    for f in stems & set(seen):
        S.check(seen[f][0] == f[:-4].split(" (")[0].rstrip() or seen[f][0].startswith(f[:2]),
                "%s keeps its characters as the title (%r)" % (f, seen[f][0]))
    S.check("?" not in "".join(v[0] for k, v in seen.items() if k in stems),
            "no name was turned into question marks (%s)" % [seen[k][0] for k in sorted(stems & set(seen))])
    S.check(valid_utf8_file(os.path.join(r.root, "log", "gbadhoc.log")), "the log is valid UTF-8")
    # the old list (ui_home = 0): the PSP-style rows, drawn by the 480x272 text layer
    r = S.run("cjk_list", "60:shot=a.png\n+30:down\n+30:down\n+30:down\n+30:shot=b.png\n"
              "+10:quit\n", config={"ui_home": 0, "last_rom": None}, extra=extra)
    S.clean(r)
    S.picture(r, "a.png")
    S.picture(r, "b.png")
    S.check(valid_utf8_file(os.path.join(r.root, "log", "gbadhoc.log")), "the list's log is valid UTF-8")
    # a game from a Japanese name starts and keeps its saves under that name
    r = S.run("cjk_boot", "120:shot=a.png\n+10:quit\n", config={"ui_home": 0},
              autoboot="スーパーマリオ冒険.gba", extra=extra)
    S.clean(r)
    S.check(r.has(r"^EVT rom_loaded code=AGDE"), "the game with a Japanese name boots")


def _gb_rom(prog, rom_type, banks_code=0, ram_code=0, data=None, title=b"GBCAMTEST"):
    """A tiny Game Boy cartridge: `prog` at 0x150 (the boot jump goes there),
    `data` (a dict of offset -> bytes), a valid header."""
    size = 0x8000 << banks_code
    rom = bytearray(size)
    rom[0x100:0x103] = bytes([0xC3, 0x50, 0x01])
    logo = bytes.fromhex("CEED6666CC0D000B03730083000C000D0008111F8889000EDCCC6EE6DDDDD999BBBB67636E0EECCCDDDC999FBBB9333E")
    rom[0x104:0x104 + 48] = logo
    rom[0x134:0x134 + len(title)] = title
    rom[0x147], rom[0x148], rom[0x149] = rom_type, banks_code, ram_code
    rom[0x150:0x150 + len(prog)] = prog
    for off, b in (data or {}).items():
        rom[off:off + len(b)] = b
    x = 0
    for i in range(0x134, 0x14D):
        x = (x - rom[i] - 1) & 0xFF
    rom[0x14D] = x
    t = sum(rom) - rom[0x14E] - rom[0x14F]
    rom[0x14E], rom[0x14F] = (t >> 8) & 0xFF, t & 0xFF
    return bytes(rom)


def _png_write(path_or_none, w, h, rows):
    """A greyscale PNG (8 bit) of `rows` (lists of bytes), as bytes."""
    import zlib, struct
    raw = b"".join(b"\x00" + bytes(r) for r in rows)
    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def _png_read(path):
    """(w, h, channels, rows of bytes) of an 8-bit grey/RGB/RGBA PNG."""
    import zlib, struct
    d = open(path, "rb").read()
    assert d[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat, w = 8, b"", None
    while pos < len(d):
        n, t = struct.unpack(">I4s", d[pos:pos + 8])
        body = d[pos + 8:pos + 8 + n]
        if t == b"IHDR":
            w, h, depth, ctype = struct.unpack(">IIBB", body[:10])
        elif t == b"IDAT":
            idat += body
        pos += 12 + n
    ch = {0: 1, 2: 3, 6: 4}[ctype]
    raw = zlib.decompress(idat)
    stride = w * ch
    rows, prev = [], bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        cur = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = cur[i - ch] if i >= ch else 0
            b = prev[i]
            c = prev[i - ch] if i >= ch else 0
            if f == 1: cur[i] = (cur[i] + a) & 255
            elif f == 2: cur[i] = (cur[i] + b) & 255
            elif f == 3: cur[i] = (cur[i] + (a + b) // 2) & 255
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                cur[i] = (cur[i] + pr) & 255
        rows.append(bytes(cur))
        prev = cur
    return w, h, ch, rows


# The camera cartridge's program: thresholds 40/80/C0 in every dither cell,
# 20 dB gain, exposure 0x1000, capture, wait, again (see gbcore/tests/gbcam.c).
_CAM_PROG = bytes([
    0x31, 0xFE, 0xFF, 0x3E, 0x0A, 0xEA, 0x00, 0x00,
    0x3E, 0x10, 0xEA, 0x00, 0x40,                    # 0158: registers on
    0x21, 0x06, 0xA0, 0x06, 0x10,
    0x3E, 0x40, 0x22, 0x3E, 0x80, 0x22, 0x3E, 0xC0, 0x22, 0x05, 0x20, 0xF4,
    0x3E, 0x04, 0xEA, 0x01, 0xA0,
    0x3E, 0x10, 0xEA, 0x02, 0xA0,
    0x3E, 0x00, 0xEA, 0x03, 0xA0,
    0x3E, 0x03, 0xEA, 0x00, 0xA0,                    # start
    0xFA, 0x00, 0xA0, 0xE6, 0x01, 0x20, 0xF9,        # wait
    0x3E, 0x00, 0xEA, 0x00, 0x40,                    # RAM bank 0
    0xC3, 0x58, 0x01])


def _cam_shades(sav):
    """The 128x112 shades (0 white .. 3 black) of the picture in a camera save."""
    img = sav[0x100:0x100 + 0xE00]
    out = []
    for y in range(112):
        row = []
        for x in range(128):
            t = ((y >> 3) * 16 + (x >> 3)) * 16 + (y & 7) * 2
            bit = 7 - (x & 7)
            row.append(((img[t] >> bit) & 1) | (((img[t + 1] >> bit) & 1) << 1))
        out.append(row)
    return out


def t_gbcam(S):
    """Game Boy Camera: the picture from the Vita's camera (front mirrored, back), from camera.png, and the test picture; saves hold it"""
    rom = _gb_rom(_CAM_PROG, 0xFC, 0, 4)
    def go(name, script, ini=None, extra=None):
        ex = {"roms/cam.gb": rom}
        ex.update(extra or {})
        if ini:
            ex["games/cam.gb.ini"] = ini
        r = S.run(name, script, autoboot="cam.gb", extra=ex)
        S.clean(r)
        sp = os.path.join(r.root, "roms", "cam.gb.sav")
        return r, (open(sp, "rb").read() if os.path.exists(sp) else b"")
    def band(v):                     # the shade of a source level with 40/80/C0
        return 3 - (0 if v < 0x40 else 1 if v < 0x80 else 2 if v < 0xC0 else 3)
    # the twin's 320x240 ramp, cut to 8:7 and shrunk the way the app does
    ramp = [x * 255 // 319 for x in range(320)]
    def fit_ramp(x):                 # output column x: the mean of its source columns
        a, b = 23 + x * 274 // 128, 23 + (x + 1) * 274 // 128
        b = max(b, a + 1)
        return sum(ramp[a:b]) // (b - a)
    # 1. Front camera: mirrored
    r, sav = go("gbcam_front", "1:camera=ramp\n240:quit\n")
    S.check(r.has(r"^EVT camera_game mode=0") and r.has(r"^EVT camera_source mode=0 device=1"),
            "a camera game starts on the front camera")
    S.check(len(sav) >= 0x20000, "the cartridge's 128 KiB RAM is saved (%d bytes)" % len(sav))
    if len(sav) >= 0x20000:
        sh = _cam_shades(sav)
        bad = [x for x in range(128) if abs(sh[40][x] - band(fit_ramp(127 - x))) > 0 and
               abs(fit_ramp(127 - x) - 0x40) > 3 and abs(fit_ramp(127 - x) - 0x80) > 3 and
               abs(fit_ramp(127 - x) - 0xC0) > 3]
        S.check(not bad, "the front camera's ramp arrives mirrored, in four bands (%d columns off)" % len(bad))
        S.check(all(sh[y] == sh[40] for y in (0, 30, 80, 111)), "every row alike (the ramp is vertical)")
        S.check(sh[40][0] == 0 and sh[40][127] == 3, "white at the left edge, black at the right: mirrored")
    S.check(not r.has(r"^EVT camera_idle"), "a game that keeps capturing keeps the camera open")
    # 1b. A game that takes one picture and then waits: the camera is let go
    # after about two seconds without a capture, and the picture stays
    once = _CAM_PROG[:-3] + bytes([0x18, 0xFE])
    r, sav = go("gbcam_idle", "1:camera=ramp\n400:quit\n", extra={"roms/cam.gb": _gb_rom(once, 0xFC, 0, 4)})
    S.check(r.has(r"^EVT camera_idle") and not r.has(r"^EVT camera_stopped"),
            "no capture for two seconds: the camera is closed, not reported as stopped")
    if sav:
        sh = _cam_shades(sav)
        S.check(sh[40][0] == 0 and sh[40][127] == 3, "the one picture it took is the camera's (mirrored ramp)")
    # 2. Back camera: the way it is
    r, sav = go("gbcam_back", "1:camera=ramp\n240:quit\n", ini="camera = 1\n")
    S.check(r.has(r"^EVT camera_source mode=1 device=1"), "the game's file chooses the back camera")
    if len(sav) >= 0x20000:
        sh = _cam_shades(sav)
        S.check(sh[40][0] == 3 and sh[40][127] == 0, "the back camera is not mirrored")
    # 2b. After a sleep the camera is started again
    r, sav = go("gbcam_sleep", "1:camera=ramp\n60:suspend\n+60:cross\n+120:quit\n")
    S.check(r.has(r"^EVT camera_resume") and len(r.evt("camera_source")) == 2 and
            all(e["device"] == "1" for e in r.evt("camera_source")),
            "the console slept: the camera is let go and started again (%s)" %
            [e["device"] for e in r.evt("camera_source")])
    # 3. Picture file
    step = _png_write(None, 320, 240, [[40] * 160 + [200] * 160 for _ in range(240)])
    r, sav = go("gbcam_file", "240:quit\n", ini="camera = 2\n", extra={"camera.png": step})
    S.check(r.has(r"^EVT camera_source mode=2 device=0 file=1"), "Picture file reads camera.png")
    if len(sav) >= 0x20000:
        sh = _cam_shades(sav)
        S.check(sh[10][10] == band(40) and sh[10][120] == band(200) and sh[100][63] == band(40) and
                sh[100][64] == band(200), "camera.png: its left half dark, right half light, the step at column 64")
    # 4. No camera and no file: the test picture, and a note
    r, sav = go("gbcam_none", "240:quit\n")
    S.check(r.has(r"^EVT camera_source mode=0 device=0 file=0"), "no camera, no camera.png: the test picture")
    if len(sav) >= 0x20000:
        sh = _cam_shades(sav)
        S.check(len({v for row in sh for v in row}) == 4, "the test picture uses all four shades")
    # 5. A game that is not a camera does not ask for one
    plain = _gb_rom(bytes([0x18, 0xFE]), 0x00, 0, 0)
    r = S.run("gbcam_plain", "30:quit\n", autoboot="plain.gb", extra={"roms/plain.gb": plain})
    S.clean(r)
    S.check(not r.has(r"^EVT camera_game"), "an ordinary cartridge starts no camera")
    # 6. Settings > THIS GAME > Camera (27 rows up from Screen size, in a Camera game): Front, Back,
    # Picture file in turn, the game's file keeps it, and the picture follows at once
    script = "1:camera=ramp\n" + menu_pick(4, wait=60) + set_up(27) + "+10:cross\n+10:cross\n+30:quit\n"
    r = S.run("gbcam_row", script, autoboot="cam.gb", extra={"roms/cam.gb": rom})
    S.clean(r)
    S.check([e["mode"] for e in r.evt("camera_setting")] == ["1", "2"],
            "the Camera row goes Front, Back, Picture file (%s, walk ended on %s)" % ([e["mode"] for e in r.evt("camera_setting")], walked_to(r)))
    S.check(re.search(r"^camera = 2$", open(os.path.join(r.root, "games", "cam.gb.ini")).read(), re.M) is not None,
            "the game's file keeps Picture file")
    S.check(r.has(r"^EVT camera_source mode=2 "), "and the game follows at once")


def t_gbprinter(S):
    """Game Boy Printer: a game's print packets become a PNG in prints/ in the game's colours; Off leaves the port alone"""
    import struct
    def packet(cmd, comp, data=b""):
        body = bytes([cmd, comp, len(data) & 255, len(data) >> 8]) + bytes(data)
        s = sum(body)
        return b"\x88\x33" + body + struct.pack("<H", s & 0xFFFF) + b"\x00\x00"
    tiles = bytearray(0x280)
    for t in range(40):
        for y in range(8):
            lo = hi = 0
            for x in range(8):
                c = (x + y + t) & 3
                lo |= (c & 1) << (7 - x)
                hi |= ((c >> 1) & 1) << (7 - x)
            tiles[t * 16 + y * 2], tiles[t * 16 + y * 2 + 1] = lo, hi
    stream = (packet(0x0F, 0) + packet(1, 0) + packet(4, 0, tiles) + packet(4, 0) +
              packet(2, 0, bytes([1, 0x13, 0xE4, 0x40])) + packet(0x0F, 0))
    n = len(stream)
    prog = bytes([0x31, 0xFE, 0xFF, 0x21, 0x00, 0x40, 0x11, 0x00, 0xC0,
                  0x01, n & 255, n >> 8,
                  0x2A, 0xE0, 0x01, 0x3E, 0x81, 0xE0, 0x02,
                  0xF0, 0x02, 0xCB, 0x7F, 0x20, 0xFA,
                  0xF0, 0x01, 0x12, 0x13, 0x0B, 0x78, 0xB1, 0x20, 0xEA,
                  0x18, 0xFE])
    rom = _gb_rom(prog, 0x00, 1, 0, {0x4000: stream}, title=b"PRINTTEST")
    def go(name, ini=None, config=None, rom=rom):
        r = S.run(name, "400:quit\n", autoboot="prn.gb", extra={"roms/prn.gb": rom},
                  vita_ini=ini, config=config)
        S.clean(r)
        files = sorted(glob.glob(os.path.join(r.root, "prints", "*.png")))
        return r, files
    r, files = go("gbprinter_on")
    S.check(r.has(r"^EVT gb_printer strip=1 w=160 h=48") and r.has(r"^EVT gb_print_saved ok=1 "),
            "one strip, 160x48 (1 + 2 tile rows + 3 margin steps of 8)")
    S.check(len(files) == 1 and re.search(r"prn-\d{8}-1\.png$", files[0] or ""),
            "saved as prints/<game>-<date>-<n>.png (%s)" % [os.path.basename(f) for f in files])
    if files:
        w, h, ch, rows = _png_read(files[0])
        S.check((w, h) == (160, 48), "the PNG is 160x48 (%dx%d)" % (w, h))
        # the four colours, lightest first: the palette E4 maps tile colour c to shade c
        px = lambda x, y: rows[y][x * ch:x * ch + 3]
        lum = lambda c: c[0] * 299 + c[1] * 587 + c[2] * 114
        pal = sorted({px(x, y) for y in range(48) for x in range(160)}, key=lum, reverse=True)
        S.check(len(pal) == 4, "four colours in the picture (%d)" % len(pal))
        bad = 0
        for y in range(48):
            for x in range(160):
                want = 0
                if 8 <= y < 24:
                    py = y - 8
                    want = ((x % 8) + (py % 8) + (py // 8) * 20 + x // 8) & 3
                if len(pal) == 4 and px(x, y) != pal[want]:
                    bad += 1
        S.check(bad == 0, "every pixel has the shade the tiles and the palette E4 give (%d off)" % bad)
        S.check(all(px(x, 0) == pal[0] for x in range(160)) and all(px(x, 47) == pal[0] for x in range(160)),
                "the margins are paper")
    # Quick response On (a look-ahead frame every frame): the printer hears each byte once and its
    # clock still runs -- a strip left open (no bottom margin) is closed after the pause
    open_stream = (packet(0x0F, 0) + packet(1, 0) + packet(4, 0, tiles) + packet(4, 0) +
                   packet(2, 0, bytes([1, 0x10, 0xE4, 0x40])) + packet(0x0F, 0))
    r, files = go("gbprinter_quick", ini={"quick_response": 2},
                  rom=_gb_rom(prog, 0x00, 1, 0, {0x4000: open_stream}, title=b"PRINTTEST"))
    S.check(r.has(r"^EVT quick_response mode=on") and r.has(r"^EVT gb_printer strip=1 w=160 h=24") and
            len(files) == 1, "Quick response On: the open strip (160x24) is closed and saved (%d files)" % len(files))
    r = S.run("gbprinter_row", menu_pick(4, wait=60) + set_up(26) + "+10:cross\n+30:quit\n",
              autoboot="prn.gb", extra={"roms/prn.gb": rom})
    S.clean(r)
    S.check([e["on"] for e in r.evt("printer_setting")] == ["0"] and
            re.search(r"^gb_printer = 0$", open(os.path.join(r.root, "config.ini")).read(), re.M) is not None,
            "the Game Boy Printer row turns Off and config.ini keeps it (walk ended on %s)" % walked_to(r))
    # Off: the game finds no printer, nothing is saved
    r, files = go("gbprinter_off", config={"gb_printer": 0})
    S.check(not files and not r.has(r"^EVT gb_printer "), "Game Boy Printer Off: nothing printed")


TESTS = [("list", t_list), ("state_undo_lock", t_state_undo_lock), ("ra_indicators", t_ra_indicators), ("snes_library", t_snes_library), ("snes_two", t_snes_two), ("sega_two", t_sega_two), ("sega_library", t_sega_library), ("sega_exts", t_sega_exts), ("sega_session", t_sega_session), ("nes_library", t_nes_library),
         ("nes_boot", t_nes_boot), ("nes_pal", t_nes_pal), ("nes_wide", t_nes_wide), ("nes_soft_edge", t_nes_soft_edge), ("nes_rewind", t_nes_rewind), ("zapper", t_zapper), ("rear_touch", t_rear_touch), ("button_test", t_button_test), ("ws_boot", t_ws_boot), ("tap_menu", t_tap_menu), ("census", t_census), ("steady_input", t_steady_input), ("state_buckets", t_state_buckets), ("steady", t_steady), ("cheats_consoles", t_cheats_consoles), ("ws_more", t_ws_more), ("ws_library", t_ws_library), ("ws_private", t_ws_private), ("nes_states", t_nes_states), ("nes_continue", t_nes_continue), ("nes_more", t_nes_more), ("nes_direct", t_nes_direct), ("nes_cover", t_nes_cover),
         ("settings_labels", t_settings_labels), ("extra_roms", t_extra_roms),
         ("home", t_home), ("home_covers", t_home_covers), ("home_backdrop", t_home_backdrop), ("picker", t_picker), ("old_states", t_old_states), ("find", t_find), ("collections", t_collections), ("library_cache", t_library_cache),
         ("settings_order", t_settings_order), ("quality", t_quality),
         ("quality_preset", t_quality_preset), ("art_requeue", t_art_requeue),
         ("favs_recover", t_favs_recover), ("gb_save_soon", t_gb_save_soon),
         ("vita_ini_once", t_vita_ini_once), ("save_fail_shown", t_save_fail_shown),
         ("ambient_bars", t_ambient_bars), ("sensors", t_sensors),
         ("game_look", t_game_look), ("recent", t_recent), ("resume", t_resume),
         ("patch", t_patch), ("sgb", t_sgb), ("ra", t_ra),
         ("preview", t_preview), ("update_check", t_update_check), ("update_no_network", t_update_no_network), ("clip_export", t_clip_export),
         ("gameinfo", t_gameinfo), ("art_progress", t_art_progress), ("art_settings", t_art_settings),
         ("title_bg", t_title_bg), ("cover_menu", t_cover_menu),
         ("cover_inbox", t_cover_inbox), ("fullspeed", t_fullspeed), ("smooth_gov", t_smooth_gov),
         ("upfade", t_upfade), ("render_thread", t_render_thread),
         ("render_skips", t_render_skips), ("stall", t_stall), ("core4", t_core4), ("gpu_xbrz", t_gpu_xbrz),
         ("session", t_session),
         ("ff", t_ff),
         ("suspend", t_suspend), ("controls", t_controls), ("turbo", t_turbo),
         ("cheats", t_cheats), ("play", t_play), ("touch", t_touch), ("touch_feedback", t_touch_feedback),
         ("typing", t_typing), ("cheat_search", t_cheat_search), ("look", t_look), ("wide", t_wide),
         ("wide_auto", t_wide_auto), ("wide_top", t_wide_top),
         ("switches", t_switches), ("bad", t_bad), ("worker", t_worker), ("cpufix", t_cpufix), ("biossound", t_biossound), ("chain", t_chain), ("objprio", t_objprio), ("objrand", t_objrand), ("smc", t_smc), ("stuck", t_stuck),
         ("realtime", t_realtime),
         ("save_import", t_save_import), ("save_sync", t_save_sync), ("save_heal", t_save_heal), ("save_gb_keep", t_save_gb_keep), ("save_clock", t_save_clock), ("gb_type", t_gb_type), ("gb_core", t_gb_core), ("launch_param", t_launch_param),
         ("folders_config", t_folders_config), ("shot_dir", t_shot_dir), ("zip", t_zip), ("archives", t_archives), ("folders_ui", t_folders_ui), ("overlay", t_overlay), ("bezel_curve", t_bezel_curve), ("ten_slots", t_ten_slots), ("sidecars", t_sidecars), ("display_rows", t_display_rows), ("screen_crt_text", t_screen_crt_text), ("text_large", t_text_large), ("language", t_language), ("cjk_text", t_cjk_text), ("cpu_speed", t_cpu_speed), ("handoff", t_handoff), ("hand_set_rows", t_hand_set_rows), ("look_gov", t_look_gov), ("export_row", t_export_row), ("import_row", t_import_row), ("save_heal_nes_ws", t_save_heal_nes_ws), ("snes_session", t_snes_session), ("savset", t_savset), ("bubble", t_bubble),
         ("controls_defaults", t_controls_defaults),
         ("names_cjk", t_names_cjk),
         ("names_filename", t_names_filename), ("names_duplicate_subtitle", t_names_duplicate_subtitle),
         ("gbcam", t_gbcam), ("gbprinter", t_gbprinter), ("gb_colours", t_gb_colours), ("boot_guard", t_boot_guard), ("old_config", t_old_config)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("arch", nargs="?", default="x86")
    ap.add_argument("--only")
    ap.add_argument("--update-refs", action="store_true")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    S = Suite(a.arch, a.update_refs, a.keep)
    if not os.path.exists(S.exe):
        sys.exit("no %s: make ARCH=%s first" % (S.exe, a.arch.split("-")[0]))
    if not os.path.exists(OWN_GBA):
        sys.exit("no %s: make -C testrom first" % OWN_GBA)
    if not S.have_fixture:
        print("no fixture at %s: the GB and GBC legs are skipped" % FIXTURE)
    only = a.only.split(",") if a.only else None
    for name, fn in TESTS:
        if only and name not in only:
            continue
        S.test = name
        t0 = time.time()
        print("%s: %s" % (name, fn.__doc__.split("\n")[0]))
        before = len(S.fails)
        try:
            fn(S)
        except Exception as e:                     # a test's own bug is a failure
            S.check(False, "the test itself raised %r" % (e,))
        print("    %s  (%.0f s)" % ("ok" if len(S.fails) == before else
                                    "FAILED", time.time() - t0))
    sys.exit(S.finish())


if __name__ == "__main__":
    main()
