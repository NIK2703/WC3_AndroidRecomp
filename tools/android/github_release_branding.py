#!/usr/bin/env python3
"""Generate the Android resource overlay for the GitHub release target.

The GitHub release build ships with alternate launcher icons and short RoC/TFT
labels instead of the original game icons and full titles.  The source PNGs
are user-supplied (`roc.png` and `tft.png`); this script converts them into the
density-specific legacy and adaptive-foreground mipmaps and writes the label
override (`app_name_roc`, `app_name_tft`) into a temporary resource directory.

The output directory is a release-only Android resource overlay; it is not
checked in and the normal product build remains untouched.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

try:
    from PIL import Image
except ImportError:  # pragma: no cover - the message is the useful part
    sys.exit("Pillow is required to generate the GitHub release icons: pip install pillow")

DEFAULT_ICONS_DIR = "/storage/emulated/0/Documents/Icons"

LEGACY_SIZES = {
    "ldpi": 36,
    "mdpi": 48,
    "hdpi": 72,
    "xhdpi": 96,
    "xxhdpi": 144,
    "xxxhdpi": 192,
}

FOREGROUND_SIZES = {
    "ldpi": 81,
    "mdpi": 108,
    "hdpi": 162,
    "xhdpi": 216,
    "xxhdpi": 324,
    "xxxhdpi": 432,
}
FOREGROUND_SCALE = 0.72

# mode -> (source filename, installed app label)
MODES = {
    "roc": ("roc.png", "RoC"),
    "tft": ("tft.png", "TFT"),
}

STRINGS_XML = """<?xml version="1.0" encoding="utf-8"?>
<resources>
    <!-- GitHub release target: short launcher labels instead of the full titles. -->
    <string name="app_name_roc" translatable="false">RoC</string>
    <string name="app_name_tft" translatable="false">TFT</string>
</resources>
"""


def resize(image: Image.Image, size: int) -> Image.Image:
    return image.resize((size, size), Image.Resampling.LANCZOS)


def write_legacy(icon: Image.Image, res_dir: Path, mode: str) -> int:
    count = 0
    name = f"ic_launcher_{mode}.png"
    for density, size in LEGACY_SIZES.items():
        target = res_dir / f"mipmap-{density}" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        resize(icon, size).save(target, optimize=True)
        count += 1
    return count


def write_foreground(icon: Image.Image, res_dir: Path, mode: str) -> int:
    count = 0
    name = f"ic_launcher_{mode}_foreground.png"
    for density, canvas_size in FOREGROUND_SIZES.items():
        canvas = Image.new("RGBA", (canvas_size, canvas_size), (0, 0, 0, 0))
        art_size = max(1, round(canvas_size * FOREGROUND_SCALE))
        art = resize(icon, art_size)
        offset = ((canvas_size - art_size) // 2, (canvas_size - art_size) // 2)
        canvas.alpha_composite(art, offset)
        target = res_dir / f"mipmap-{density}" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        canvas.save(target, optimize=True)
        count += 1
    return count


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--icons-dir", default=DEFAULT_ICONS_DIR,
                        help="directory containing roc.png and tft.png")
    parser.add_argument("--out-dir", required=True,
                        help="empty resource overlay directory to write")
    args = parser.parse_args()

    icons_dir = Path(args.icons_dir)
    res_dir = Path(args.out_dir)
    if not icons_dir.is_dir():
        raise SystemExit(f"GitHub release icon directory not found: {icons_dir}")
    if not res_dir.is_dir():
        raise SystemExit(f"GitHub release resource directory not found: {res_dir}")

    resources = 0
    for mode, (filename, label) in MODES.items():
        source = icons_dir / filename
        if not source.is_file():
            raise SystemExit(f"missing GitHub release icon: {source}")
        icon = Image.open(source)
        if icon.width != icon.height:
            raise SystemExit(
                f"GitHub release icon must be square: {source} is {icon.width}x{icon.height}")
        icon = icon.convert("RGBA")
        resources += write_legacy(icon, res_dir, mode)
        resources += write_foreground(icon, res_dir, mode)
        print(f"[github-res] {source} -> {mode} icon, label {label!r}")
        # Keep the mode/label pair checked here rather than in the XML only.
        assert label in ("RoC", "TFT")

    values_dir = res_dir / "values"
    values_dir.mkdir(parents=True, exist_ok=True)
    (values_dir / "strings.xml").write_text(STRINGS_XML, encoding="utf-8")
    print(f"[github-res] wrote {resources} icon PNGs and strings.xml under {res_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
