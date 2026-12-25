#!/usr/bin/env python3
"""Check native contact payloads and rendered QR symbols independently."""
import argparse
import io
from pathlib import Path
import subprocess
from urllib.parse import quote

from PIL import Image
import qrcode
from qrcode.util import MODE_8BIT_BYTE, QRData

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("fixture", type=Path)
parser.add_argument("--decode", action="store_true", help="also scan with zxing-cpp")
args = parser.parse_args()
if args.decode:
    import zxingcpp
checks = 0


def check(ok):
    global checks
    checks += 1
    assert ok, f"Native contact QR check {checks} failed"


key = "0b50f1e88b450d98bffff0ade310db612e9cc66596fc6f1fbe5e33d8bc8800c6"
fixtures = [
    ("noch@201:af82:9f2f:7809:be0c:360a:1587:6be7", 1337,
     "noch@201:af82:9f2f:7809:be0c:360a:1587:6be7"),
    ("Alice@AI-E.BAREV.V6.ALT.", 1444, "Alice@200::1"),
    ("Անի😀@0300:0:0:0:0:0:0:1", 65535, "Անի😀@300::1"),
    ('A+%?&#"<>é😀-._~@200::2', 1, 'A+%?&#"<>é😀-._~@200::2'),
    ("x"*256+"@200::1", 1337, "x"*256+"@200::1"),
    ("é"*128+"@200::1", 1337, "é"*128+"@200::1"),
]
for address, port, numeric in fixtures:
    result = subprocess.run([str(args.fixture.resolve()), address, str(port), key.upper()],
                            check=True, stdout=subprocess.PIPE, timeout=30)
    text, png = result.stdout.split(b"\n", 1)
    expected = f"barev://contact/v1/{quote(numeric, safe='-._~')}?port={port}&key={key}"
    check(text.decode() == expected)
    check(png.startswith(b"\x89PNG\r\n\x1a\n"))
    image = Image.open(io.BytesIO(png)).convert("RGB")
    width, height = image.size
    check(width == height and width % 4 == 0)
    pixels = image.load()
    grid = []
    for y in range(0, height, 4):
        row = []
        for x in range(0, width, 4):
            color = pixels[x, y]
            check(color in ((0, 0, 0), (255, 255, 255)))
            check(all(pixels[x+dx, y+dy] == color for dy in range(4) for dx in range(4)))
            row.append(color == (0, 0, 0))
        grid.append(row)
    check(not any(any(row) for row in grid[:4]+grid[-4:]))
    check(not any(any(row[:4]+row[-4:]) for row in grid))
    version = (width//4-25)//4
    matches = []
    for mask in range(8):
        qr = qrcode.QRCode(version=version, error_correction=qrcode.constants.ERROR_CORRECT_M,
                           box_size=4, border=4, mask_pattern=mask)
        qr.add_data(QRData(text, mode=MODE_8BIT_BYTE), optimize=0)
        qr.make(fit=False)
        if qr.get_matrix() == grid:
            matches.append(mask)
    check(len(matches) == 1)
    if args.decode:
        for scanned in (image, image.rotate(90)):
            result = zxingcpp.read_barcode(scanned)
            check(result is not None and result.bytes == text)
print(f"Native contact QR interoperability: {checks} checks passed")
