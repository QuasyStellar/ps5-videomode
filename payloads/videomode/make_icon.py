"""Render the lucide `monitor` SVG (icon0.svg) onto an OLED-black 512x512 tile."""
from PIL import Image, ImageDraw

S = 512
SC = 320 / 24.0          # 24-unit viewBox -> 320 px
OX = OY = (S - 320) / 2
W = round(2 * SC)
FG = (245, 247, 250)

def p(x, y):
    return (OX + x * SC, OY + y * SC)

img = Image.new('RGB', (S, S), (0, 0, 0))
d = ImageDraw.Draw(img)

# <rect width="20" height="14" x="2" y="3" rx="2"/>
x0, y0 = p(2, 3)
x1, y1 = p(22, 17)
d.rounded_rectangle([x0, y0, x1, y1], radius=round(2 * SC), outline=FG, width=W)

# <line x1="8" x2="16" y1="21" y2="21"/> and <line x1="12" x2="12" y1="17" y2="21"/>
def cap_line(a, b):
    d.line([a, b], fill=FG, width=W)
    r = W / 2
    for (x, y) in (a, b):
        d.ellipse([x - r, y - r, x + r, y + r], fill=FG)

cap_line(p(8, 21), p(16, 21))
cap_line(p(12, 17), p(12, 21))

# full-bleed square: the PS5 home screen applies its own rounded mask
img.save('payloads/videomode/icon0.png', optimize=True)
print('saved', W, 'px stroke')
