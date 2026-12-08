# Draws the background of the GVCap disk image window (660x420 points), at 1x and 2x.
# Needs Pillow and the Inter Display font. Icon centers used by settings.py: app (170, 250), Applications (490, 250).
import math, sys
from PIL import Image, ImageDraw, ImageFont, ImageFilter
FONT = "/usr/share/fonts/opentype/inter/"
W, H = 660, 420

def render(scale):
    S = scale * 4                                   # supersampled, scaled down at the end
    im = Image.new("RGB", (W * S, H * S))
    d = ImageDraw.Draw(im)
    top, bottom = (16, 22, 52), (30, 44, 104)       # deep navy, towards the icon's blue
    for y in range(H * S):
        t = y / (H * S - 1)
        d.line([(0, y), (W * S, y)], fill=tuple(int(top[i] + (bottom[i] - top[i]) * t) for i in range(3)))
    glow = Image.new("L", (W * S, H * S), 0); g = ImageDraw.Draw(glow)
    g.ellipse([-120 * S, 180 * S, 420 * S, 620 * S], fill=60)
    im = Image.composite(Image.new("RGB", im.size, (70, 110, 220)), im, glow.filter(ImageFilter.GaussianBlur(90 * S)))
    d = ImageDraw.Draw(im)
    # title
    bold = ImageFont.truetype(FONT + "InterDisplay-Bold.otf", 60 * S)
    light = ImageFont.truetype(FONT + "InterDisplay-Light.otf", 60 * S)
    x, y = 58 * S, 44 * S
    d.text((x, y), "GVCap", font=bold, fill=(255, 255, 255))
    x += d.textlength("GVCap ", font=bold)
    d.text((x, y), "VHS Capture", font=light, fill=(220, 226, 255))
    # curved arrow from the app to Applications: cassette orange -> red -> icon blue
    pts = []
    p0, p1, p2, p3 = (250, 268), (300, 175), (335, 262), (398, 256)
    for i in range(201):
        t = i / 200
        bx = (1-t)**3*p0[0] + 3*(1-t)**2*t*p1[0] + 3*(1-t)*t**2*p2[0] + t**3*p3[0]
        by = (1-t)**3*p0[1] + 3*(1-t)**2*t*p1[1] + 3*(1-t)*t**2*p2[1] + t**3*p3[1]
        pts.append((bx * S, by * S))
    cols = [(245, 150, 60), (228, 72, 72), (110, 150, 245)]
    def col(t):
        if t < 0.5: a, b, u = cols[0], cols[1], t / 0.5
        else: a, b, u = cols[1], cols[2], (t - 0.5) / 0.5
        return tuple(int(a[i] + (b[i] - a[i]) * u) for i in range(3))
    wdt = 7 * S
    for i in range(len(pts) - 1):
        c = col(i / (len(pts) - 1))
        d.line([pts[i], pts[i + 1]], fill=c, width=wdt)
        d.ellipse([pts[i][0] - wdt / 2, pts[i][1] - wdt / 2, pts[i][0] + wdt / 2, pts[i][1] + wdt / 2], fill=c)
    (ex, ey), (px, py) = pts[-1], pts[-12]
    ang = math.atan2(ey - py, ex - px); L, Wd = 26 * S, 15 * S
    tip = (ex + math.cos(ang) * L * 0.55, ey + math.sin(ang) * L * 0.55)
    base = (ex - math.cos(ang) * L * 0.45, ey - math.sin(ang) * L * 0.45)
    left = (base[0] + math.cos(ang + math.pi / 2) * Wd, base[1] + math.sin(ang + math.pi / 2) * Wd)
    right = (base[0] - math.cos(ang + math.pi / 2) * Wd, base[1] - math.sin(ang + math.pi / 2) * Wd)
    d.polygon([tip, left, right], fill=cols[2])
    # light plate behind the app's name (Finder draws the label in dark text over a background picture)
    d.rounded_rectangle([112 * S, 318 * S, 228 * S, 342 * S], radius=7 * S, fill=(222, 226, 246))
    return im.resize((W * scale, H * scale), Image.LANCZOS)

out = sys.argv[1] if len(sys.argv) > 1 else "."
render(1).save(f"{out}/background.png")
render(2).save(f"{out}/background@2x.png")
