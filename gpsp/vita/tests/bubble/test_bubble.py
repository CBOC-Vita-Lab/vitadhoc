#!/usr/bin/env python3
"""test_bubble.py -- a game's own icon on the home screen (GitHub #14).

    python3 -I gpsp/vita/tests/bubble/test_bubble.py [--keep DIR]

1  test_bubble.c under ASan + UBSan: names, the list, the marker, the palette,
   and the whole way there and back against a pretend console (add, remove,
   refused, never started, cut in the middle, somebody else's title, a lost
   list, a full home screen, a game that moved).
2  The files, against other programs: param.sfo byte for byte against
   vita-mksfoex, the pictures decoded with Pillow (size, 8-bit palette, close
   to the cover they were made from), template.xml parsed, the package packed
   with vita-pack-vpk and read back, head.bin's three digests worked out again
   here from the public description of an unsigned package.
Without VitaSDK ($VITASDK, default /opt/vitasdk) the comparisons that need
its programs are left out, and said so."""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import xml.dom.minidom
import zipfile

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
VITA = os.path.normpath(os.path.join(HERE, "..", ".."))
GPSP = os.path.normpath(os.path.join(VITA, ".."))
SDK = os.environ.get("VITASDK", "/opt/vitasdk")
NAMES = ["Pok\u00e9mon - Emerald Version", "\u30bc\u30eb\u30c0\u306e\u4f1d\u8aac \u795e\u3005\u306e\u30c8\u30e9\u30a4\u30d5\u30a9\u30fc\u30b9",
         "Baldur's Gate: Dark Alliance & \"Friends\" 100% + the longest name anybody ever gave to a file on a memory card, really",
         "X", "\uc288\ud37c \ub9c8\ub9ac\uc624 \u4e09\u56fd\u5fd7"]
checks = fails = 0


def check(ok, what):
    global checks, fails
    checks += 1
    if not ok:
        fails += 1
        print("FAIL  " + what)
    return ok


def digest(data):
    s = hashlib.sha1(data).digest()
    b = s[4:12] * 2 + s[12:16] + bytes([s[16], s[1], s[2], s[3]])
    b += b[16:24]
    return hashlib.sha1(b.ljust(64, b"\0")).digest()[:16]


def build(tmp):
    exe = os.path.join(tmp, "test_bubble")
    pk = os.path.join(GPSP, "..", "playerkit", "src")
    inc = ["-I", VITA, "-I", pk, "-I", os.path.join(VITA, "third_party", "stb"), "-I", GPSP]
    san = ["-g", "-O1", "-fsanitize=address,undefined"]
    objs = []
    for src, cc, extra in (
            ("tests/bubble/test_bubble.c", "gcc", ["-Wall", "-Wextra", "-Werror", "-Wno-format-truncation", "-Wno-unused-result"]),
            ("bubble_pkg.c", "gcc", ["-Wall", "-Wextra", "-Werror", "-Wno-format-truncation"]),
            ("bubble_art.c", "gcc", ["-Wall", "-Wextra", "-Werror", "-Wno-format-truncation"]),
            ("bubble/install_core.c", "gcc", ["-Wall", "-Wextra", "-Werror", "-Wno-format-truncation"]),
            ("bubble/head_bin.c", "gcc", ["-Wall", "-Wextra", "-Werror"]),
            ("third_party/stb/stb_impl_vita.c", "gcc", ["-w"]),
            ("glyph_glue.cpp", "g++", ["-w", "-std=gnu++14"]),
            ("video_vita_fonts.S", "gcc", ["-I", os.path.join(GPSP, "assets", "fonts")])):
        o = os.path.join(tmp, os.path.basename(src) + ".o")
        subprocess.run([cc] + (san if not src.endswith(".S") else []) + inc + extra +
                       ["-c", os.path.join(VITA, src), "-o", o], check=True)
        objs.append(o)
    subprocess.run(["g++", "-fsanitize=address,undefined"] + objs + ["-lm", "-o", exe], check=True)
    return exe


def cover(kind, w, h):
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            if kind == "photo":
                px[x, y] = (40 + 200 * x // w, 30 + 180 * y // h, 90 + (x * y) // 97 % 120)
            else:
                px[x, y] = [(220, 40, 40), (250, 220, 60), (20, 60, 180), (245, 245, 245)][(x * 4 // w + y * 4 // h) % 4]
    return im


def to565(im):
    d = im.tobytes()
    return b"".join(struct.pack("<H", (d[i + 2] >> 3) << 11 | (d[i + 1] >> 2) << 5 | d[i] >> 3)
                    for i in range(0, len(d), 3))


def mean_diff(a, b):
    a, b = a.convert("RGB").tobytes(), b.convert("RGB").tobytes()
    return sum(abs(x - y) for x, y in zip(a, b)) / len(a)


def main():
    keep = sys.argv[sys.argv.index("--keep") + 1] if "--keep" in sys.argv else None
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1", TZ="UTC")
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(tmp)
        unit = os.path.join(tmp, "unit")
        assets = os.path.join(tmp, "app")
        os.makedirs(unit)
        os.makedirs(os.path.join(assets, "bubble"))
        for f in ("cjkfont.otf", "cjkfont-sc.otf"):
            os.symlink(os.path.join(VITA, "assets", f), os.path.join(assets, f))
        with open(os.path.join(assets, "bubble", "launcher.bin"), "wb") as f:
            f.write(b"SCE\0" + bytes(200))
        r = subprocess.run([exe, "unit", unit, assets], env=env, capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr[-4000:])
        check(r.returncode == 0, "test_bubble unit (exit %d)" % r.returncode)

        mksfo, pack = (os.path.join(SDK, "bin", n) for n in ("vita-mksfoex", "vita-pack-vpk"))
        sdk = os.path.exists(mksfo) and os.path.exists(pack)
        if not sdk:
            print("no VitaSDK at %s: param.sfo and the package are not compared" % SDK)
        arts = [None, ("photo", 256, 256), ("blocks", 183, 256), ("photo", 256, 176), ("blocks", 40, 30)]
        for i, name in enumerate(NAMES):
            out = os.path.join(keep or tmp, "case%d" % i)
            os.makedirs(out, exist_ok=True)
            tid = "VADH%05d" % (i * 7 + 1)
            args = [exe, "make", out, assets, tid, name]
            im = None
            if arts[i]:
                im = cover(*arts[i])
                raw = os.path.join(out, "art.565")
                with open(raw, "wb") as f:
                    f.write(to565(im))
                args += [raw, str(im.width), str(im.height)]
            r = subprocess.run(args, env=env, capture_output=True, text=True)
            if not check(r.returncode == 0, "make %d: %s" % (i, r.stderr[-1500:])):
                continue
            pkg = os.path.join(out, "pkg")
            sfo = open(os.path.join(pkg, "sce_sys", "param.sfo"), "rb").read()
            stitle = name.encode()[:51].decode("utf-8", "ignore").rstrip()
            title = name.encode()[:127].decode("utf-8", "ignore").rstrip()
            if sdk:
                ref = os.path.join(out, "ref.sfo")
                subprocess.run([mksfo, "-s", "TITLE_ID=" + tid, "-s", "APP_VER=01.00",
                                "-s", "STITLE=" + stitle, "-d", "ATTRIBUTE2=0", title, ref], check=True)
                want = bytearray(open(ref, "rb").read())
                # an STITLE given by hand gets no fixed room: 52 bytes, as its default has
                got = parse_sfo(sfo)
                check(got.keys() == parse_sfo(bytes(want)).keys() and
                      {k: v[0] for k, v in got.items()} == {k: v[0] for k, v in parse_sfo(bytes(want)).items()},
                      "%s: param.sfo says what vita-mksfoex's does" % tid)
                if len(name.encode()) < 52:
                    subprocess.run([mksfo, "-s", "TITLE_ID=" + tid, "-s", "APP_VER=01.00",
                                    "-d", "ATTRIBUTE2=0", name, ref], check=True)
                    check(sfo == open(ref, "rb").read(), "%s: param.sfo is vita-mksfoex's, byte for byte" % tid)
            sizes = {"icon0.png": (128, 128), "livearea/contents/bg.png": (840, 500),
                     "livearea/contents/startup.png": (280, 158)}
            for f, size in sizes.items():
                p = os.path.join(pkg, "sce_sys", f)
                raw = open(p, "rb").read()
                w, h, depth, kind, comp, filt, lace = struct.unpack(">IIBBBBB", raw[16:29])
                pic = Image.open(p)
                pic.load()
                check((w, h) == size == pic.size and (depth, kind, comp, filt, lace) == (8, 3, 0, 0, 0) and
                      pic.mode == "P", "%s: %s is an 8-bit palette PNG of %dx%d" % ((tid, f) + size))
                check(len(raw) < 420 * 1024, "%s: %s has %d bytes" % (tid, f, len(raw)))
            icon = Image.open(os.path.join(pkg, "sce_sys", "icon0.png"))
            if im:
                e = min(im.size)
                x, y = (im.width - e) / 2, (im.height - e) * 0.3
                want = im.resize((128, 128), Image.BOX if e >= 128 else Image.BILINEAR, box=(x, y, x + e, y + e))
                d = mean_diff(icon, want)
                check(d < 7, "%s: the icon is the cover's middle (mean difference %.1f)" % (tid, d))
            else:
                check(len(icon.getcolors(256)) > 20, "%s: a drawn icon" % tid)
            doc = xml.dom.minidom.parse(os.path.join(pkg, "sce_sys", "livearea", "contents", "template.xml"))
            check(doc.documentElement.getAttribute("style") == "a1" and
                  [n.firstChild.data for t in ("image", "startup-image") for n in doc.getElementsByTagName(t)] ==
                  ["bg.png", "startup.png"], "template.xml names the two pictures")
            h = open(os.path.join(out, "head.bin"), "rb").read()
            cid = ("HB0001-%s_00-0000000000000000" % tid).encode()
            u32 = lambda o: struct.unpack(">I", h[o:o + 4])[0]
            check(len(h) == 1072 and h[:4] == b"\x7fPKG" and h[0x30:0x60] == cid.ljust(48, b"\0"), "head.bin: magic and content id")
            blank = bytearray(h)
            n = u32(0xD0)
            check(h[n:n + 16] == digest(bytes(blank[:n])), "head.bin: the header's digest")
            off, n, at = u32(8), u32(0x10), u32(0xD4)
            check(h[at:at + 16] == digest(bytes(h[off:off + n - 64])), "head.bin: the information's digest")
            n = u32(0xE8)
            check(h[n:n + 16] == digest(bytes(h[:n])), "head.bin: the whole's digest")
            m = open(os.path.join(out, "message.a2"), "rb").read()
            w, hh = struct.unpack("<HH", m[4:8])
            check(m[:4] == b"A2M1" and len(m) == 8 + (w + 3) // 4 * hh and w <= 960 and
                  sum(1 for c in m[8:] if c) > 1000, "message.a2 has words in it")
            if sdk:
                vpk = os.path.join(out, "t.vpk")
                eboot = os.path.join(out, "eboot.bin")
                open(eboot, "wb").write(b"SCE\0" + bytes(60))
                add = []
                for f in ("icon0.png", "livearea/contents/bg.png", "livearea/contents/startup.png",
                          "livearea/contents/template.xml"):
                    add += ["-a", "%s=sce_sys/%s" % (os.path.join(pkg, "sce_sys", f), f)]
                add += ["-a", "%s=vitadhoc.txt" % os.path.join(pkg, "vitadhoc.txt")]
                r = subprocess.run([pack, "-s", os.path.join(pkg, "sce_sys", "param.sfo"), "-b", eboot] +
                                   add + [vpk], capture_output=True, text=True)
                z = zipfile.ZipFile(vpk) if check(r.returncode == 0, "vita-pack-vpk: " + r.stderr) else None
                ours = sorted(os.path.relpath(os.path.join(d, f), pkg) for d, _, fs in os.walk(pkg) for f in fs)
                check(z and sorted(n for n in z.namelist() if n != "eboot.bin") == ours and
                      all(z.read(n) == open(os.path.join(pkg, n), "rb").read() for n in ours),
                      "%s: the package has the layout of a VPK" % tid)
    print("test_bubble.py: %d checks, %d failed" % (checks, fails))
    return 1 if fails else 0


def parse_sfo(b):
    magic, ver, keys, vals, n = struct.unpack("<4sIIII", b[:20])
    assert magic == b"\0PSF" and ver == 0x101
    out = {}
    for i in range(n):
        ko, align, kind, size, room, at = struct.unpack("<HBBIII", b[20 + i * 16:36 + i * 16])
        key = b[keys + ko:b.index(b"\0", keys + ko)].decode()
        out[key] = (b[vals + at:vals + at + size], room)
    return out


if __name__ == "__main__":
    sys.exit(main())
