"""Render the Argile icon SVGs into argile.ico (app + installer) and the installer wizard images.

Needs Chrome (or Edge) for SVG rendering and Pillow:  python native/icon/make.py
Outputs next to this file: argile.ico, wizard-small.png, wizard.png. Commit them; build.bat and setup.iss use them.
"""
import os, struct, subprocess, sys, tempfile
from io import BytesIO
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
BROWSERS = [r"C:\Program Files\Google\Chrome\Application\chrome.exe",
            r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"]
SMALL_MAX = 32  # sizes up to this use icon-small.svg
ICO_SIZES = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]


def render(svg, w, h):
    browser = next((b for b in BROWSERS if os.path.exists(b)), None)
    if not browser:
        sys.exit("Chrome or Edge not found")
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "out.png")
        subprocess.run([browser, "--headless", "--disable-gpu", "--hide-scrollbars", "--default-background-color=00000000",
                        f"--window-size={w},{h}", f"--screenshot={out}", "file:///" + svg.replace("\\", "/")],
                       check=True, capture_output=True)
        im = Image.open(out).convert("RGBA")
        im.load()
    assert im.size == (w, h), f"{svg} rendered at {im.size}, wanted {(w, h)}"
    assert im.getpixel((0, 0))[3] == 0, "background is not transparent: is the browser too old for --default-background-color?"
    return im


def ico(images):
    """ICO with one PNG-compressed entry per image (supported since Windows Vista)."""
    blobs = []
    for im in images:
        b = BytesIO()
        im.save(b, "PNG")
        blobs.append(b.getvalue())
    head = struct.pack("<HHH", 0, 1, len(images))
    offset = len(head) + 16 * len(images)
    entries = b""
    for im, blob in zip(images, blobs):
        w = im.width if im.width < 256 else 0  # 0 means 256
        entries += struct.pack("<BBBBHHII", w, w, 0, 0, 1, 32, len(blob), offset)
        offset += len(blob)
    return head + entries + b"".join(blobs)


if __name__ == "__main__":
    big = render(os.path.join(HERE, "icon.svg"), 1024, 1024)
    small = render(os.path.join(HERE, "icon-small.svg"), 512, 512)
    images = [(small if s <= SMALL_MAX else big).resize((s, s), Image.LANCZOS) for s in ICO_SIZES]
    data = ico(images)
    with open(os.path.join(HERE, "argile.ico"), "wb") as f:
        f.write(data)
    # self-check: Pillow reads the icon back with every size
    back = Image.open(os.path.join(HERE, "argile.ico"))
    assert sorted(back.info["sizes"]) == sorted((s, s) for s in ICO_SIZES), back.info["sizes"]

    big.resize((128, 128), Image.LANCZOS).save(os.path.join(HERE, "wizard-small.png"))
    render(os.path.join(HERE, "wizard.svg"), 492, 942).save(os.path.join(HERE, "wizard.png"))  # 3x of Inno's 164x314
    print("wrote argile.ico, wizard-small.png, wizard.png")
