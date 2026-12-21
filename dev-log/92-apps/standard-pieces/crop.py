# crop.py SHOTS OUT: cut the task's screen pictures for the dev-log, the panel's
# menus by fixed boxes and a window by where the screen differs from an empty
# desktop's.
import sys
from PIL import Image, ImageChops

shots, out = sys.argv[1], sys.argv[2]
base = Image.open(f"{shots}/39-removal-holds.png").convert("RGB")

def save(img, name):
    img = img.convert("RGB").quantize(colors=128, method=Image.Quantize.MEDIANCUT)
    img.save(f"{out}/{name}.png", optimize=True)

def box(src, name, b):
    save(Image.open(f"{shots}/{src}.png").crop(b), name)

def window(src, name):
    img = Image.open(f"{shots}/{src}.png").convert("RGB")
    d = ImageChops.difference(img, base).convert("L").point(lambda v: 255 if v > 40 else 0)
    d = d.crop((0, 28, 1366, 712))
    l, t, r, b = d.getbbox()
    save(img.crop((max(l - 4, 0), t + 28 - 4, min(r + 4, 1366), b + 28 + 4)), name)

strips = [Image.open(f"{shots}/{s}.png").crop((1030, 0, 1366, 28))
          for s in ("01-panel", "36-migrated", "39-removal-holds")]
panel = Image.new("RGB", (336, 3 * 28 + 2 * 4), (255, 255, 255))
for i, s in enumerate(strips):
    panel.paste(s, (0, i * 32))
save(panel, "panels")
box("02-clipman", "clipman", (1120, 0, 1300, 168))
box("07-disabled", "disabled", (1120, 0, 1336, 224))
box("12-dnd-held", "held", (860, 0, 1244, 194))
for src, name in (("15-seahorse", "seahorse"), ("26-applied", "panel-profiles"),
                  ("28-calc", "calculator"), ("30-baobab-scan", "baobab"),
                  ("31-guvcview", "guvcview"), ("32-settings", "settings")):
    window(src, name)
