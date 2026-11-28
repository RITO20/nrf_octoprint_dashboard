#!/usr/bin/env python3
"""Run on the OctoPrint Raspberry Pi: poll OctoPrint's REST API and send the
printer status to the XIAO nRF52840 display (OctoDash) over USB serial.

Setup on the Pi:
    sudo apt install python3-serial python3-pil   # pyserial + Pillow (thumbnails)
    OctoPrint -> Settings -> Application Keys -> generate a key

Usage:
    # 1) Link/UI test with fake data that cycles through every screen
    #    (printing -> paused -> printing -> complete -> ready -> loaded -> printing ->
#    cancelled -> ready),
#    no OctoPrint needed. Fake runs never touch the saved "last job".
    python3 octoprint_bridge.py --fake
    # 2) Real data:
    OCTOPRINT_API_KEY=xxxx python3 octoprint_bridge.py
"""
import argparse
import base64
import glob
import hashlib
import io
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

import serial

try:
    from PIL import Image, ImageDraw
except ImportError:  # thumbnails disabled, everything else works
    Image = None

LAST_JOB_FILE = os.path.expanduser("~/.octodash_last_job.json")
MATERIAL_RE = re.compile(r"(?<![A-Za-z])(PLA|PETG|ABS|ASA|TPU|NYLON|PC|HIPS)(?![A-Za-z])", re.I)


# ---------------------------------------------------------------- serial ---
def find_port():
    # The XIAO enumerates as "Seeed ... XIAO nRF52840". Matching by id keeps us
    # off the printer's port, which is often also /dev/ttyACM*.
    for pattern in ("/dev/serial/by-id/*XIAO*", "/dev/serial/by-id/*Seeed*"):
        hits = sorted(glob.glob(pattern))
        if hits:
            return hits[0]
    sys.exit("XIAO not found under /dev/serial/by-id/ - plug it in or pass --port")


def send(ser, line):
    ser.write((line + "\n").encode())
    return ser.readline().decode(errors="replace").strip()


def clean(s):
    return str(s).replace("|", "/").replace("\n", " ")[:40]


# ------------------------------------------------------------- data source ---
def api_get(base, key, path):
    req = urllib.request.Request(base + path, headers={"X-Api-Key": key})
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return json.load(r)
    except urllib.error.HTTPError as e:
        if e.code == 409:  # printer not connected / not operational
            return None
        raise


def octoprint_snapshot(base, key):
    """Returns (printer, job) as OctoPrint shapes them; printer None if offline."""
    return api_get(base, key, "/api/printer"), api_get(base, key, "/api/job") or {}


class FakeOctoPrint:
    """Fake 130 s cycle: print 0-50 %, pause 6 s, print to 100 % (COMPLETE),
    idle, a second file gets selected (LOADED), printed and cancelled at 40 %
    (CANCELLED), then idle again with that file still selected."""

    def __init__(self):
        self.t0 = time.time()

    def snapshot(self):
        t = (time.time() - self.t0) % 130
        flags = {"printing": False, "paused": False, "cancelling": False}
        name = "benchy_0.2mm_PLA.gcode"
        if t < 20:
            flags["printing"], prog = True, t * 2.5
        elif t < 26:
            flags["paused"], prog = True, 50.0
        elif t < 46:
            flags["printing"], prog = True, 50 + (t - 26) * 2.5
        elif t < 72:
            prog = 100.0
        else:
            name = "calicat_PETG.gcode"
            if t < 80:  # selected, not started -> LOADED
                prog = 0.0
            elif t < 100:
                flags["printing"], prog = True, (t - 80) * 2.0
            elif t < 104:
                flags["printing"] = flags["cancelling"] = True  # OctoPrint sets both
                prog = None
            else:
                prog = None
        state = ("Cancelling" if flags["cancelling"] else "Printing" if flags["printing"]
                 else "Paused" if flags["paused"] else "Operational")
        total = 60  # fake 1-minute print, so the countdown is visible
        printer = {"state": {"text": state, "flags": flags}}
        job = {
            "job": {"file": {"name": name, "path": name, "origin": "fake"},
                    "estimatedPrintTime": total,
                    "filament": {"tool0": {"length": 3200.0}}},
            "progress": {"completion": prog,
                         "printTime": None if prog is None else int(total * prog / 100),
                         "printTimeLeft": None if prog is None else int(total * (100 - prog) / 100)},
        }
        return printer, job


# ------------------------------------------------------------- thumbnails ---
THUMB_RE = re.compile(r"^; thumbnail(?:_(PNG|JPG|QOI))? begin (\d+)x(\d+)")
THUMB_SLOTS = {"a": 80, "b": 56}  # a: current job, b: last job (idle screen)
PANEL_RGB = (20, 20, 20)  # #141414, the thumbnail box background


class Thumbs:
    """Gets a job's preview image and turns it into RGB565 for the display.

    1. OctoPrint's file API: the Slicer Thumbnails plugin adds a "thumbnail"
       URL to each file entry (it already extracted the image).
    2. Fallback: read the preview embedded in the gcode header ourselves.
    """

    def __init__(self, base, key):
        self.base, self.key = base, key
        self.images = {}   # (origin, path) -> PIL image or None
        self.blobs = {}    # (origin, path, size) -> (id, bytes)

    def image(self, origin, path):
        if Image is None or not path:
            return None
        k = (origin, path)
        if k not in self.images:
            try:
                self.images[k] = self._fake() if origin == "fake" else self._fetch(origin, path)
            except Exception as e:
                print(f"Thumbnail for {path}: {e}")
                self.images[k] = None
            if self.images[k] is None:
                print(f"No thumbnail in {path}")
        return self.images[k]

    def _get(self, url, timeout=10):
        req = urllib.request.Request(url, headers={"X-Api-Key": self.key})
        return urllib.request.urlopen(req, timeout=timeout)

    def plugin_thumb_url(self, origin, path):
        """Thumbnail URL from the Slicer Thumbnails plugin, or None."""
        with self._get(f"{self.base}/api/files/{origin}/{urllib.parse.quote(path)}") as r:
            info = json.load(r)
        rel = info.get("thumbnail")
        if not rel:
            return None
        return rel if rel.startswith("http") else f"{self.base}/{rel.lstrip('/')}"

    def _fetch(self, origin, path):
        try:
            url = self.plugin_thumb_url(origin, path)
        except Exception as e:
            print(f"Files API for {path}: {e}")
            url = None
        if url:
            with self._get(url) as r:
                return Image.open(io.BytesIO(r.read()))
        if origin != "local":  # files on the printer's SD card can't be downloaded
            return None
        return self._from_gcode(path)

    def _from_gcode(self, path):
        url = f"{self.base}/downloads/files/local/{urllib.parse.quote(path)}"
        best, cur, size, read = None, None, None, 0
        with self._get(url) as r:
            for raw in r:  # thumbnails sit in the comment header: stop at first command
                read += len(raw)
                line = raw.decode("latin-1").strip()
                if cur is not None:
                    if line.startswith("; thumbnail") and line.endswith(" end"):
                        if best is None or size[0] * size[1] > best[0][0] * best[0][1]:
                            best = (size, "".join(cur))
                        cur = None
                    else:
                        cur.append(line.lstrip("; "))
                    continue
                m = THUMB_RE.match(line)
                if m:
                    cur, size = [], (int(m.group(2)), int(m.group(3)))
                elif line[:1] in ("G", "M", "T") or read > 16 * 1024 * 1024:
                    break
        if not best:
            return None
        return Image.open(io.BytesIO(base64.b64decode(best[1])))

    @staticmethod
    def _fake():
        img = Image.new("RGB", (96, 96), PANEL_RGB)
        d = ImageDraw.Draw(img)
        d.polygon([(48, 10), (86, 30), (86, 70), (48, 90), (10, 70), (10, 30)], fill=(255, 140, 0))
        d.polygon([(48, 50), (86, 30), (86, 70), (48, 90)], fill=(200, 100, 0))
        d.polygon([(48, 50), (10, 30), (10, 70), (48, 90)], fill=(255, 180, 60))
        return img

    def blob(self, origin, path, size):
        k = (origin, path, size)
        if k not in self.blobs:
            src = self.image(origin, path)
            if src is None:
                return None
            img = src.convert("RGBA")
            img.thumbnail((size, size), Image.LANCZOS)
            box = Image.new("RGBA", (size, size), PANEL_RGB + (255,))
            box.alpha_composite(img, ((size - img.width) // 2, (size - img.height) // 2))
            data = bytearray()
            for r, g, b, _ in box.getdata():
                v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
                data += v.to_bytes(2, "little")
            self.blobs[k] = (hashlib.sha1(data).hexdigest()[:8], bytes(data))
        return self.blobs[k]


def thumb_test(base, key, path):
    """--thumb-test: walk through every step of loading a thumbnail and report."""
    if Image is None:
        print("Pillow: MISSING -> sudo apt install python3-pil")
    else:
        import PIL
        print(f"Pillow: {PIL.__version__}")
    if not path:
        job = api_get(base, key, "/api/job") or {}
        f = (job.get("job") or {}).get("file") or {}
        print(f"Selected job file: {f}")
        if f.get("origin") not in (None, "local"):
            print("-> File is on the printer's SD card; OctoPrint can't download it.")
            return
        path = f.get("path")
        if not path:
            print("-> No file selected in OctoPrint. Select one, or pass --thumb-test <path>.")
            return
    th = Thumbs(base, key)
    try:
        purl = th.plugin_thumb_url("local", path)
        print(f"Slicer Thumbnails plugin URL: {purl or 'none for this file'}")
        if purl and Image is not None:
            img = th.image("local", path)
            if img is not None:
                out = os.path.expanduser("~/octodash_thumb.png")
                img.save(out)
                print(f"OK: got {img.size[0]}x{img.size[1]} thumbnail from the plugin, saved to {out}")
                return
    except Exception as e:
        print(f"Files API / plugin thumbnail failed: {e}")
    url = f"{base}/downloads/files/local/{urllib.parse.quote(path)}"
    print(f"Downloading header of: {url}")
    req = urllib.request.Request(url, headers={"X-Api-Key": key})
    hits, first_cmd, n = [], None, 0
    with urllib.request.urlopen(req, timeout=10) as r:
        print(f"HTTP {r.status}, {r.headers.get('Content-Length')} bytes")
        for raw in r:
            n += 1
            line = raw.decode("latin-1").rstrip()
            low = line.lower()
            if any(w in low for w in ("thumbnail", "png", "jpg", "jpeg", "qoi", "gimage", "simage")) \
                    and len(line) < 120:
                hits.append((n, line))
            if first_cmd is None and line[:1] in ("G", "M", "T"):
                first_cmd = (n, line)
            if n > 20000:
                break
    print(f"First gcode command at line {first_cmd}")
    print("Image-related lines in the first 20000 lines:")
    for h in hits[:15]:
        print(f"  {h[0]:6}: {h[1]}")
    if not hits:
        print("  (none) -> the slicer didn't embed a preview. Enable G-code thumbnails and re-slice.")
    if Image is None:
        return
    img = th._from_gcode(path)
    if img is None:
        print("-> Could not extract a thumbnail with the current parser. Send me the lines above.")
        return
    out = os.path.expanduser("~/octodash_thumb.png")
    img.save(out)
    print(f"OK: decoded {img.size[0]}x{img.size[1]} {img.format} thumbnail, saved to {out}")


def send_thumb(ser, slot, tid, data):
    size = THUMB_SLOTS[slot]
    ser.write(f"T|{slot}|{tid}|{size}|{size}\n".encode() + data)
    return ser.readline().decode(errors="replace").strip()


# ----------------------------------------------------------- screen logic ---
class Dashboard:
    """Turns OctoPrint snapshots into the screen + fields the XIAO draws.

    OctoPrint only refreshes printTime/printTimeLeft when the file position
    moves, so they freeze while heating. We run our own clock instead:
    run time = wall time since start minus pauses, and time left counts down
    from OctoPrint's latest estimate.
    """

    def __init__(self, end_hold_s, persist=True):
        self.end_hold_s = end_hold_s
        self.persist = persist
        self.prev_active = False
        self._reset_job()
        self.ended = None             # COMPLETE / CANCELLED screen data while shown
        self.last_job = self._load_last_job() if persist else None

    def _reset_job(self):
        self.start = None             # wall time the print started
        self.paused_total = 0.0       # seconds spent paused (finished pauses)
        self.pause_start = None
        self.op_sig = None            # last (printTime, printTimeLeft) seen
        self.op_left = None           # OctoPrint's left estimate at that moment
        self.op_at = 0.0              # our run time at that moment
        self.last_prog = None

    @staticmethod
    def _load_last_job():
        try:
            with open(LAST_JOB_FILE) as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def _save_last_job(self):
        if not self.persist:
            return
        try:
            with open(LAST_JOB_FILE, "w") as f:
                json.dump(self.last_job, f)
        except OSError:
            pass

    def _is_loaded(self, printer, flags, name, ref, completion):
        """A file is selected and waiting to be printed.

        OctoPrint keeps the last file selected after a print ends, so ignore it
        when it's the job that just finished (100 %) or was cancelled (same
        file, progress not reset). Re-selecting a file resets progress to 0.
        """
        if printer is None or not name or flags.get("error"):
            return False
        if (completion or 0) >= 99.5:
            return False
        lj = self.last_job or {}
        same_as_last = ref == (lj.get("origin", "local"), lj.get("path", ""))
        return not same_as_last or completion == 0

    def _run_time(self, now):
        cur_pause = now - self.pause_start if self.pause_start else 0
        return max(0.0, now - self.start - self.paused_total - cur_pause)

    def fields(self, printer, job):
        now = time.time()
        f = {"tm": time.strftime("%H:%M"), "dt": time.strftime("%a %d %b")}

        if printer is None:
            flags, f["state"] = {}, "Offline"
        else:
            flags, f["state"] = printer["state"].get("flags", {}), printer["state"]["text"]

        info = job.get("job") or {}
        prog = job.get("progress") or {}
        finfo = info.get("file") or {}
        name = finfo.get("name") or ""
        ref = (finfo.get("origin") or "local", finfo.get("path") or "")
        completion = prog.get("completion")
        print_time = prog.get("printTime")
        left = prog.get("printTimeLeft")

        cancelling = bool(flags.get("cancelling"))
        paused = bool(flags.get("paused") or flags.get("pausing")) and not cancelling
        printing = bool(flags.get("printing")) and not paused and not cancelling
        active = printing or paused

        # ---- job start ----
        if active and self.start is None:
            self._reset_job()
            # If we join mid-print, trust OctoPrint's elapsed as the baseline.
            self.start = now - (print_time or 0)
            self.ended = None

        if active:
            # pause bookkeeping
            if paused and self.pause_start is None:
                self.pause_start = now
            elif not paused and self.pause_start is not None:
                self.paused_total += now - self.pause_start
                self.pause_start = None

            run = self._run_time(now)
            # Re-anchor the countdown whenever OctoPrint publishes new numbers.
            if left is not None and (print_time, left) != self.op_sig:
                self.op_sig = (print_time, left)
                self.op_left, self.op_at = left, run
            if completion is not None:
                self.last_prog = completion

        # ---- job end: complete or cancelled ----
        if self.prev_active and not active:
            run = int(self._run_time(now)) if self.start else 0
            ok = not cancelling and (completion or 0) >= 99.5
            self.ended = {"kind": "done" if ok else "cancel", "file": name, "tot": run, "ref": ref,
                          "at": time.strftime("%H:%M"), "prog": self.last_prog or 0, "t": now}
            self.last_job = {"name": name, "tot": run, "kind": self.ended["kind"],
                             "origin": ref[0], "path": ref[1]}
            self._save_last_job()
            self.start = None
        self.prev_active = active

        if active:
            run = self._run_time(now)
            if self.op_left is not None:
                rem = max(0.0, self.op_left - (run - self.op_at))
            else:
                est = (info.get("estimatedPrintTime") or 0)
                rem = max(0.0, est - run) if est else None
            f["scr"] = "pause" if paused else "print"
            f["file"] = name
            f["_cur"] = ref
            if self.last_prog is not None:
                f["prog"] = f"{self.last_prog:.1f}"
            f["el"] = int(run)
            if rem is not None:
                f["left"] = int(rem)
                f["tt"] = int(run + rem)
                f["eta"] = time.strftime("%H:%M", time.localtime(now + rem))
            if paused:
                f["pz"] = int(now - self.pause_start)
            m = MATERIAL_RE.search(name)
            f["mat"] = m.group(1).upper() if m else ""
            length = ((info.get("filament") or {}).get("tool0") or {}).get("length")
            f["fil"] = f"{length / 1000:.1f} m" if length else ""
        elif self.ended and now - self.ended["t"] < self.end_hold_s:
            e = self.ended
            f.update(scr=e["kind"], file=e["file"], tot=e["tot"], at=e["at"],
                     prog=f'{e["prog"]:.1f}', _cur=e["ref"])
        elif self._is_loaded(printer, flags, name, ref, completion):
            self.ended = None
            f.update(scr="loaded", file=name, _cur=ref)
            est = info.get("estimatedPrintTime")
            if est:
                f["tt"] = int(est)
            m = MATERIAL_RE.search(name)
            f["mat"] = m.group(1).upper() if m else ""
            length = ((info.get("filament") or {}).get("tool0") or {}).get("length")
            f["fil"] = f"{length / 1000:.1f} m" if length else ""
        else:
            self.ended = None
            f["scr"] = "idle"

        if self.last_job:
            f["lj"] = os.path.splitext(self.last_job["name"])[0]
            f["lt"] = self.last_job["tot"]
            f["lk"] = self.last_job.get("kind", "done")
            f["_last"] = (self.last_job.get("origin", "local"), self.last_job.get("path", ""))
        return f


# ------------------------------------------------------------------- main ---
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", help="serial port (default: auto-detect XIAO)")
    ap.add_argument("--url", default=os.environ.get("OCTOPRINT_URL", "http://localhost"))
    ap.add_argument("--key", default=os.environ.get("OCTOPRINT_API_KEY"))
    ap.add_argument("--interval", type=float, default=2.0)
    ap.add_argument("--done-minutes", type=float, default=15,
                    help="how long to show COMPLETE/CANCELLED before going back to READY")
    ap.add_argument("--fake", action="store_true", help="cycle fake data through all screens")
    ap.add_argument("--thumb-test", nargs="?", const="", metavar="PATH",
                    help="diagnose thumbnail loading for the selected file (or PATH) and exit")
    args = ap.parse_args()
    if args.thumb_test is not None:
        if not args.key:
            sys.exit("Set OCTOPRINT_API_KEY (or --key)")
        return thumb_test(args.url.rstrip("/"), args.key, args.thumb_test)
    if not args.fake and not args.key:
        sys.exit("Set OCTOPRINT_API_KEY (or --key), or use --fake")

    fake = FakeOctoPrint() if args.fake else None
    thumbs = Thumbs(args.url.rstrip("/"), args.key)
    if Image is None:
        print("Pillow not installed - thumbnails disabled (sudo apt install python3-pil)")
    dash = Dashboard(end_hold_s=15 if args.fake else args.done_minutes * 60,
                     persist=not args.fake)

    port = args.port or find_port()
    print(f"Opening {port}")
    ser = serial.Serial(port, 115200, timeout=2)
    time.sleep(1)
    ser.reset_input_buffer()

    reply = send(ser, "PING")
    print(f"PING -> {reply!r}")
    if reply != "PONG":
        sys.exit("No PONG - is the serial_link firmware flashed?")

    while True:
        try:
            printer, job = fake.snapshot() if fake else octoprint_snapshot(args.url, args.key)
            fields = dash.fields(printer, job)
        except Exception as e:  # OctoPrint down, bad key, etc.
            print(f"OctoPrint error: {e}")
            fields = {"scr": "idle", "state": "API error",
                      "tm": time.strftime("%H:%M"), "dt": time.strftime("%a %d %b")}
        # Thumbnails: tell the XIAO which ids to show; send the ones it lacks.
        cur, last = fields.pop("_cur", None), fields.pop("_last", None)
        blobs = {}
        try:
            if cur:
                blobs["a"] = thumbs.blob(*cur, THUMB_SLOTS["a"])
            if last:
                blobs["b"] = thumbs.blob(*last, THUMB_SLOTS["b"])
        except Exception as e:
            print(f"Thumbnail error: {e}")
        for s in THUMB_SLOTS:
            fields["t" + s] = blobs[s][0] if blobs.get(s) else ""

        line = "S|" + "|".join(f"{k}={clean(v)}" for k, v in fields.items())
        reply = send(ser, line)
        print(f"{line} -> {reply!r}")
        if reply.startswith("OK need="):
            for s in reply[len("OK need="):]:
                if blobs.get(s):
                    print(f"  thumbnail {s} ({THUMB_SLOTS[s]}px) -> {send_thumb(ser, s, *blobs[s])!r}")
        time.sleep(args.interval)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nStopped.")
