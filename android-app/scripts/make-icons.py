# Builds the Android launcher icons from the COINTEL-FLO wordmark (resources/logo/logo.png):
# the wordmark's "C" and "F" glyphs, pixel-scaled, magenta on black.
# Run with any Python that has Pillow:  python android-app/scripts/make-icons.py
from pathlib import Path
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[2]
RES = ROOT / "android-app/android/app/src/main/res"
logo = Image.open(ROOT / "resources/logo/logo.png").convert("RGBA")
W, H = logo.size

def lit(x, y):
    return sum(logo.getpixel((x, y))[:3]) > 60

def glyph(x0, x1):
    """Crop one letter column range to its lit rows."""
    rows = [y for y in range(H) if any(lit(x, y) for x in range(x0, x1))]
    return logo.crop((x0, rows[0], x1, rows[-1] + 1))

# Letter column ranges in the wordmark: C = first letter, F = first letter of "FLO".
c, f = glyph(11, 90), glyph(593, 673)
gap = 8
pair = Image.new("RGBA", (c.width + gap + f.width, max(c.height, f.height)), (0, 0, 0, 0))
pair.paste(c, (0, 0)); pair.paste(f, (c.width + gap, 0))

def placed(size, frac):
    """The glyph pair centred on a black square, its width `frac` of the square."""
    img = Image.new("RGBA", (size, size), (0, 0, 0, 255))
    scale = size * frac / pair.width
    g = pair.resize((max(1, round(pair.width * scale)), max(1, round(pair.height * scale))), Image.LANCZOS)
    img.alpha_composite(g, ((size - g.width) // 2, (size - g.height) // 2))
    return img

DENS = {"mdpi": 1, "hdpi": 1.5, "xhdpi": 2, "xxhdpi": 3, "xxxhdpi": 4}
for d, k in DENS.items():
    out = RES / f"mipmap-{d}"
    # Adaptive foreground (108 dp): keep the art inside the 66 dp safe zone.
    placed(round(108 * k), 0.58).save(out / "ic_launcher_foreground.png")
    legacy = placed(round(48 * k), 0.80)
    legacy.convert("RGB").save(out / "ic_launcher.png")
    mask = Image.new("L", legacy.size, 0)
    ImageDraw.Draw(mask).ellipse((0, 0, legacy.width - 1, legacy.height - 1), fill=255)
    rnd = Image.new("RGBA", legacy.size, (0, 0, 0, 0)); rnd.paste(legacy, (0, 0), mask)
    rnd.save(out / "ic_launcher_round.png")
(RES / "values/ic_launcher_background.xml").write_text(
    '<?xml version="1.0" encoding="utf-8"?>\n<resources>\n    <color name="ic_launcher_background">#000000</color>\n</resources>\n')
print("icons written to", RES)

# --- Dev build icons (src/debug/res: only the ".dev" debug build uses them) ---
# Same glyphs in YELLOW plus a yellow "DEV" band, so the dev app can't be mistaken for the release app in the app picker.
from PIL import ImageFont
DEV_RES = ROOT / "android-app/android/app/src/debug/res"
YELLOW = (255, 196, 0, 255)
dev_pair = pair.copy()
px = dev_pair.load()
for y in range(dev_pair.height):
    for x in range(dev_pair.width):
        r, g, b, a = px[x, y]
        if a and r + g + b > 60:
            px[x, y] = YELLOW[:3] + (a,)

def dev_placed(size, frac, band_top, band_bot):
    """Yellow glyphs high in a black square, a yellow band with black "DEV" between band_top/band_bot (fractions)."""
    img = Image.new("RGBA", (size, size), (0, 0, 0, 255))
    scale = size * frac / dev_pair.width
    g = dev_pair.resize((max(1, round(dev_pair.width * scale)), max(1, round(dev_pair.height * scale))), Image.LANCZOS)
    img.alpha_composite(g, ((size - g.width) // 2, round(size * band_top) - g.height - round(size * 0.04)))
    d = ImageDraw.Draw(img)
    y0, y1 = round(size * band_top), round(size * band_bot)
    d.rectangle((0, y0, size, y1), fill=YELLOW)
    font = ImageFont.load_default(size=max(8, round((y1 - y0) * 0.8)))
    w = d.textlength("DEV", font=font)
    d.text(((size - w) / 2, (y0 + y1) / 2), "DEV", font=font, fill=(0, 0, 0, 255), anchor="lm")
    return img

for d, k in DENS.items():
    out = DEV_RES / f"mipmap-{d}"
    out.mkdir(parents=True, exist_ok=True)
    # Adaptive foreground: art inside the 66 dp safe zone (18..90 of 108 dp).
    dev_placed(round(108 * k), 0.50, 0.62, 0.78).save(out / "ic_launcher_foreground.png")
    legacy = dev_placed(round(48 * k), 0.70, 0.66, 0.90)
    legacy.convert("RGB").save(out / "ic_launcher.png")
    mask = Image.new("L", legacy.size, 0)
    ImageDraw.Draw(mask).ellipse((0, 0, legacy.width - 1, legacy.height - 1), fill=255)
    rnd = Image.new("RGBA", legacy.size, (0, 0, 0, 0)); rnd.paste(legacy, (0, 0), mask)
    rnd.save(out / "ic_launcher_round.png")
print("dev icons written to", DEV_RES)
