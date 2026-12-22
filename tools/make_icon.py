# Draws the loader's app icon (pink glass tile with a white note) as a multi-size .ico.
import os

from PIL import Image, ImageDraw, ImageFilter, ImageFont

S = 1024
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_ICO = ROOT + r"\src\loader\app.ico"
OUT_PNG = ROOT + r"\build\app-preview.png"


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(len(a)))


def draw():
    pad, radius = 40, 230
    box = (pad, pad, S - pad, S - pad)

    # Vertical pink gradient, matching the window accent (#FF2D55).
    grad = Image.new("RGBA", (S, S))
    gd = ImageDraw.Draw(grad)
    top, bottom = (255, 104, 140, 255), (214, 22, 72, 255)
    for y in range(S):
        gd.line([(0, y), (S, y)], fill=lerp(top, bottom, y / (S - 1)))

    mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(mask).rounded_rectangle(box, radius, fill=255)
    tile = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    tile.paste(grad, (0, 0), mask)

    # Glass sheen across the top half and a soft rim.
    sheen = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sheen)
    for y in range(pad, S // 2):
        a = int(70 * (1 - (y - pad) / (S // 2 - pad)))
        sd.line([(0, y), (S, y)], fill=(255, 255, 255, a))
    sheen_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(sheen_mask).rounded_rectangle(box, radius, fill=255)
    tile = Image.alpha_composite(tile, Image.composite(sheen, Image.new("RGBA", (S, S), (0, 0, 0, 0)), sheen_mask))
    rim = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(rim).rounded_rectangle(box, radius, outline=(255, 255, 255, 90), width=10)
    tile = Image.alpha_composite(tile, rim)

    # White beamed note with a soft shadow.
    font = ImageFont.truetype(r"C:\Windows\Fonts\seguisym.ttf", 640)
    glyph = "\u266B"
    l, t, r, b = font.getbbox(glyph)
    x = (S - (r - l)) / 2 - l
    y = (S - (b - t)) / 2 - t + 10
    shadow = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(shadow).text((x, y + 18), glyph, font=font, fill=(120, 0, 30, 110))
    tile = Image.alpha_composite(tile, shadow.filter(ImageFilter.GaussianBlur(18)))
    ImageDraw.Draw(tile).text((x, y), glyph, font=font, fill=(255, 255, 255, 255))
    return tile


img = draw()
os.makedirs(os.path.dirname(OUT_PNG), exist_ok=True)
img.resize((256, 256), Image.LANCZOS).save(OUT_PNG)
img.save(OUT_ICO, sizes=[(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (128, 128), (256, 256)])
print("ok")
