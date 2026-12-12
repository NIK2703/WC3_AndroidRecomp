#!/usr/bin/env python3
"""P8 gate: prove the layer AA never touches a pixel outside the 3D layers.

Two screenshots of the same scene, one per run, are compared:

    off.png    WC3_AA_MODE=off
    aa.png     WC3_AA_MODE=layer-fxaa  (or layer-smaa)

Assertions:

  * every pixel outside the --layer rectangles is bit-identical,
  * every pixel inside a --same rectangle is bit-identical,
  * the images have the same size,
  * and at least one pixel inside --layer does change: a run where nothing
    changed proves nothing, so it fails unless --allow-nochange is given.

The --same rectangles are for elements the mask must also protect although
they overlap a layer: a tooltip window above the world, floating combat text,
the unit portrait frame over the menu background.  Their bounding box is taken
by eye from the screenshot; no detection, no heuristics.

Rectangles use the same convention as the probe (D3D9 viewport, top-left
origin): --layer 0,23,1600,541.  Read the viewport off the screenshot first;
the two measured ones are the world 0,23,1600x541 and the portrait
414,580,181x103.

Only the RGB channels are compared by default.  The layer mask travels in the
alpha channel of the presented image, so alpha is expected to differ (0 outside
the layers); compare it only when checking the mask itself (--channels rgba).

--ignore excludes a rectangle from every check.  It exists for OS overlays that
change between two captures (the status-bar clock), never for application UI:
an app element under --ignore is an element nobody verified.

--self-test runs the tool over synthetic frames whose outcome is known, so a
gate that silently passes everything is caught: every PASS case has a matching
FAIL case built from the same frames.

Exit code: 0 = pass, 1 = fail, 2 = usage, I/O, or missing dependency.
"""

import argparse
import json
import os
import shutil
import sys

try:
    import numpy as np
except ImportError:  # pragma: no cover - environment guard
    print("aa_halo_check: numpy is required (python3 -m pip install numpy)",
          file=sys.stderr)
    sys.exit(2)
try:
    from PIL import Image
except ImportError:  # pragma: no cover - environment guard
    print("aa_halo_check: Pillow is required (python3 -m pip install pillow)",
          file=sys.stderr)
    sys.exit(2)


def rect(text):
    try:
        x, y, w, h = (int(v) for v in text.replace("x", ",").split(","))
    except ValueError:
        raise argparse.ArgumentTypeError(
            "expected X,Y,W,H (got %r)" % text)
    if w <= 0 or h <= 0:
        raise argparse.ArgumentTypeError(
            "rectangle must have a positive size (got %r)" % text)
    return x, y, w, h


def size(text):
    try:
        w, h = (int(v) for v in text.lower().replace("x", ",").split(","))
    except ValueError:
        raise argparse.ArgumentTypeError("expected WxH (got %r)" % text)
    if w <= 0 or h <= 0:
        raise argparse.ArgumentTypeError("size must be positive (got %r)" % text)
    return w, h


def load(path, channels):
    img = Image.open(path)
    mode = "RGBA" if channels == "rgba" else "RGB"
    if img.mode != mode:
        img = img.convert(mode)
    return img, np.asarray(img, dtype=np.int16)


def buckets(values, edges=(1, 2, 5, 9, 17, 33, 257)):
    out = {}
    for lo, hi in zip(edges, edges[1:]):
        if lo + 1 == hi:
            label = str(lo)
        elif hi == edges[-1]:
            label = "%d+" % lo
        else:
            label = "%d-%d" % (lo, hi - 1)
        out[label] = int(((values >= lo) & (values < hi)).sum())
    return out


def self_test():
    """Run the real CLI over synthetic frames whose verdict is known.

    A gate is only worth trusting if it fails on a leak, so the frames are
    built once and every PASS case is paired with a FAIL case that differs by
    a single pixel in the wrong place.
    """
    import subprocess
    import tempfile

    tmp = tempfile.mkdtemp(prefix="aa_halo_selftest_")

    def path(name):
        return os.path.join(tmp, name)

    width, height = 200, 120
    base = np.zeros((height, width, 3), np.uint8)
    base[..., 0] = np.arange(width, dtype=np.uint8)[None, :]
    base[..., 1] = np.arange(height, dtype=np.uint8)[:, None]
    base[..., 2] = (base[..., 0].astype(np.uint16) + base[..., 1]) % 256
    base[80:110, 140:190] = (250, 250, 250)      # "UI panel", outside the layer

    layer = "20,10,100,60"                       # x,y,w,h
    same = "140,80,50,30"                        # the panel, must not change

    Image.fromarray(base, "RGB").save(path("off.png"))
    inside = base.copy()
    inside[20:40, 30:60] = 0
    Image.fromarray(inside, "RGB").save(path("inside.png"))
    leak = base.copy()
    leak[95, 150] = (0, 0, 0)
    Image.fromarray(leak, "RGB").save(path("leak.png"))
    mixed = inside.copy()
    mixed[95, 150] = (0, 0, 0)
    Image.fromarray(mixed, "RGB").save(path("mixed.png"))
    Image.fromarray(base[:100], "RGB").save(path("short.png"))

    def with_alpha(rgb, alpha):
        return np.dstack([rgb, np.full((height, width), alpha, np.uint8)])

    Image.fromarray(with_alpha(base, 255), "RGBA").save(path("off_a.png"))
    Image.fromarray(with_alpha(inside, 0), "RGBA").save(path("aa_a.png"))

    report, preview = path("report.json"), path("preview.png")
    cases = [
        ("inside only",       ["off.png", "inside.png"], ["--layer", layer],
         0, "RESULT: PASS"),
        ("leak outside",      ["off.png", "leak.png"], ["--layer", layer],
         1, "outside-layer pixels differ"),
        ("vacuous run",       ["off.png", "off.png"], ["--layer", layer],
         1, "proves nothing"),
        ("vacuous accepted",  ["off.png", "off.png"],
         ["--layer", layer, "--allow-nochange"], 0, "RESULT: PASS"),
        ("ui region kept",    ["off.png", "inside.png"],
         ["--layer", layer, "--same", same], 0, "RESULT: PASS"),
        ("ui region leaked",  ["off.png", "leak.png"],
         ["--layer", layer, "--same", same], 1, "region [140, 80, 50, 30] differs"),
        ("rect out of image", ["off.png", "inside.png"],
         ["--layer", "190,10,100,60"], 2, "is outside the 200x120 image"),
        ("size mismatch",     ["off.png", "short.png"], ["--layer", layer],
         1, "sizes differ"),
        ("size as expected",  ["off.png", "inside.png"],
         ["--layer", layer, "--expect-size", "200x120"], 0, "RESULT: PASS"),
        ("size unexpected",   ["off.png", "inside.png"],
         ["--layer", layer, "--expect-size", "300x200"], 2,
         "wrong coordinate space"),
        ("ignore hides leak", ["off.png", "mixed.png"],
         ["--layer", layer, "--ignore", "150,95,1,1"], 0, "RESULT: PASS"),
        ("ignore elsewhere",  ["off.png", "mixed.png"],
         ["--layer", layer, "--ignore", "0,0,10,10"],
         1, "outside-layer pixels differ"),
        ("ignore out of image", ["off.png", "mixed.png"],
         ["--layer", layer, "--ignore", "199,0,50,1"], 2,
         "is outside the 200x120 image"),
        ("rgb ignores mask",  ["off_a.png", "aa_a.png"], ["--layer", layer],
         0, "RESULT: PASS"),
        ("rgba sees mask",    ["off_a.png", "aa_a.png"],
         ["--layer", layer, "--channels", "rgba"], 1,
         "outside-layer pixels differ"),
        ("json and preview",  ["off.png", "inside.png"],
         ["--layer", layer, "--json", report, "--preview", preview],
         0, "RESULT: PASS"),
    ]

    failures = []
    for name, files, extra, want_rc, token in cases:
        proc = subprocess.run(
            [sys.executable, os.path.abspath(__file__)]
            + [path(f) for f in files] + extra,
            capture_output=True, text=True)
        text = proc.stdout + proc.stderr
        if proc.returncode != want_rc:
            failures.append("%s: exit %d, want %d" % (name, proc.returncode,
                                                      want_rc))
        elif token not in text:
            failures.append("%s: output lacks %r" % (name, token))

    if not (os.path.exists(report) and os.path.exists(preview)):
        failures.append("json/preview were not written")
    else:
        with open(report) as fh:
            data = json.load(fh)
        if data.get("result") != "PASS" or not data.get("inside", {}).get("changed"):
            failures.append("json report is not a meaningful pass")

    shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        print("aa_halo_check self-test: %d failure(s)" % len(failures))
        for line in failures:
            print("  - " + line)
        return 1
    print("aa_halo_check self-test: %d cases ok" % len(cases))
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="P8: check that layer AA leaves non-layer pixels alone.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Example:\n"
               "  aa_halo_check.py off.png layer.png "
               "--layer 0,23,1600,541 --layer 414,580,181,103\n")
    ap.add_argument("--expect-size", type=size, metavar="WxH",
                    help="fail unless the screenshots are WxH, i.e. the back "
                         "buffer size the probe logged: catches a window the "
                         "compositor scaled, which would put the rectangles in "
                         "the wrong coordinate space")
    ap.add_argument("--self-test", action="store_true",
                    help="exercise the tool on synthetic frames and exit")
    ap.add_argument("off", nargs="?", help="screenshot with WC3_AA_MODE=off")
    ap.add_argument("aa", nargs="?",
                    help="screenshot with WC3_AA_MODE=layer-fxaa/-smaa")
    ap.add_argument("--layer", type=rect, action="append", default=[],
                    metavar="X,Y,W,H",
                    help="3D layer rectangle; repeat for each layer")
    ap.add_argument("--same", type=rect, action="append", default=[],
                    metavar="X,Y,W,H",
                    help="region that must match too, e.g. a tooltip above "
                         "the world")
    ap.add_argument("--channels", choices=("rgb", "rgba"), default="rgb",
                    help="channels to compare (default rgb)")
    ap.add_argument("--max-outside-delta", type=int, default=0, metavar="N",
                    help="tolerate channel deltas up to N outside the layers "
                         "(default 0: bit-identical)")
    ap.add_argument("--ignore", type=rect, action="append", default=[],
                    metavar="X,Y,W,H",
                    help="region excluded from every assertion: OS overlays "
                         "such as the status-bar clock, never app UI")
    ap.add_argument("--allow-nochange", action="store_true",
                    help="accept a run where the filter changed nothing "
                         "(makes the test vacuous)")
    ap.add_argument("--json", metavar="PATH", help="write the report as JSON")
    ap.add_argument("--preview", metavar="PATH",
                    help="write a PNG with outside-layer differences in red")
    a = ap.parse_args()

    if a.self_test:
        return self_test()
    if not a.off or not a.aa:
        ap.error("off and aa are required unless --self-test is given")
    if not a.layer:
        ap.error("at least one --layer rectangle is required")

    img_off, off = load(a.off, a.channels)
    img_aa, aa = load(a.aa, a.channels)
    if off.shape != aa.shape:
        print("FAIL: sizes differ: %s is %dx%d, %s is %dx%d"
              % (a.off, off.shape[1], off.shape[0],
                 a.aa, aa.shape[1], aa.shape[0]))
        return 1

    height, width = off.shape[:2]
    if a.expect_size and (width, height) != a.expect_size:
        print("error: screenshots are %dx%d but --expect-size says %dx%d; the "
              "probing rectangles would be in the wrong coordinate space"
              % (width, height, a.expect_size[0], a.expect_size[1]))
        return 2
    diff = np.abs(off - aa).max(axis=2)

    inside = np.zeros((height, width), bool)
    for x, y, w, h in a.layer:
        if x < 0 or y < 0 or x + w > width or y + h > height:
            print("error: --layer %d,%d,%d,%d is outside the %dx%d image"
                  % (x, y, w, h, width, height))
            return 2
        inside[y:y + h, x:x + w] = True

    ignored = np.zeros((height, width), bool)
    for x, y, w, h in a.ignore:
        if x < 0 or y < 0 or x + w > width or y + h > height:
            print("error: --ignore %d,%d,%d,%d is outside the %dx%d image"
                  % (x, y, w, h, width, height))
            return 2
        ignored[y:y + h, x:x + w] = True

    outside = diff.copy()
    outside[inside | ignored] = 0
    outside_bad = int((outside > a.max_outside_delta).sum())
    outside_max = int(outside.max()) if outside.size else 0
    bbox = None
    ys, xs = np.nonzero(outside > a.max_outside_delta)
    if len(xs):
        bbox = [int(xs.min()), int(ys.min()),
                int(xs.max() - xs.min() + 1), int(ys.max() - ys.min() + 1)]

    regions = []
    for x, y, w, h in a.same:
        if x < 0 or y < 0 or x + w > width or y + h > height:
            print("error: --same %d,%d,%d,%d is outside the %dx%d image"
                  % (x, y, w, h, width, height))
            return 2
        sub = diff[y:y + h, x:x + w]
        regions.append({"rect": [x, y, w, h],
                        "diff_pixels": int((sub > 0).sum()),
                        "max_delta": int(sub.max())})

    vals = diff[inside & ~ignored]
    inside_pixels = int(vals.size)
    inside_changed = int((vals > 0).sum())
    inside_max = int(vals.max()) if vals.size else 0

    failed = []
    if outside_bad > 0:
        failed.append("outside-layer pixels differ (%d, max delta %d, bbox %s)"
                      % (outside_bad, outside_max, bbox or "-"))
    for r in regions:
        if r["diff_pixels"]:
            failed.append("region %s differs (%d pixels, max delta %d)"
                          % (r["rect"], r["diff_pixels"], r["max_delta"]))
    if inside_changed == 0 and not a.allow_nochange:
        failed.append("nothing inside the layers changed: the filter did not "
                      "run, so the comparison proves nothing "
                      "(use --allow-nochange to accept this)")

    print("images        %dx%d, channels %s" % (width, height, a.channels))
    union = int(inside.sum())
    print("layer rects   %d: %s, union %d px (%.1f%%)"
          % (len(a.layer), " ".join(str(list(r)) for r in a.layer),
             union, 100.0 * union / float(width * height)))
    if a.ignore:
        print("ignored       %d: %s, %d px excluded from every check"
              % (len(a.ignore), " ".join(str(list(r)) for r in a.ignore),
                 int(ignored.sum())))
    print("outside       max delta %d, %d pixel(s) over %d -> %s"
          % (outside_max, outside_bad, a.max_outside_delta,
             "PASS" if outside_bad == 0 else "FAIL"))
    if regions:
        print("regions that must match")
        for r in regions:
            print("  %-22s diff %-7d max delta %d  %s"
                  % (r["rect"], r["diff_pixels"], r["max_delta"],
                     "PASS" if r["diff_pixels"] == 0 else "FAIL"))
    if inside_pixels:
        print("inside        changed %d of %d scored (%.2f%%), max delta %d"
              % (inside_changed, inside_pixels,
                 100.0 * inside_changed / inside_pixels, inside_max))
        hist = buckets(vals[vals > 0])
        print("              |delta| %s"
              % " ".join("%s:%d" % (k, v) for k, v in hist.items()))
    print("")
    print("RESULT: %s" % ("PASS" if not failed else "FAIL"))
    for reason in failed:
        print("  - %s" % reason)

    if a.json:
        with open(a.json, "w") as fh:
            json.dump({"off": a.off, "aa": a.aa,
                       "size": [width, height], "channels": a.channels,
                       "layer_rects": [list(r) for r in a.layer],
                       "ignore_rects": [list(r) for r in a.ignore],
                       "same_regions": regions,
                       "outside": {"max_delta": outside_max,
                                   "differing_pixels": outside_bad,
                                   "bbox": bbox},
                       "inside": {"pixels": inside_pixels,
                                  "changed": inside_changed,
                                  "max_delta": inside_max,
                                  "histogram": buckets(vals[vals > 0])
                                  if inside_pixels else {}},
                       "result": "PASS" if not failed else "FAIL",
                       "reasons": failed}, fh, indent=2)

    if a.preview:
        out = np.asarray(img_off.convert("RGB")).copy()
        out[outside > a.max_outside_delta] = (255, 0, 0)
        Image.fromarray(out, "RGB").save(a.preview)

    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
