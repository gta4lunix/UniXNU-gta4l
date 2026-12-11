#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
from io import BytesIO
from pathlib import Path
import sys

import cairosvg
from PIL import Image

if len(sys.argv) != 3:
    raise SystemExit('usage: generate-gta4l-boot-logo.py SOURCE.svg OUTPUT.h')
source, output = map(Path, sys.argv[1:])
png = cairosvg.svg2png(url=str(source), output_width=170)
image = Image.open(BytesIO(png)).convert('RGBA')
mask = [((int(v) + 8) // 17) * 17 for v in image.getchannel('A').tobytes()]
rows = [', '.join(map(str, mask[i:i + image.width]))
        for i in range(0, len(mask), image.width)]
output.parent.mkdir(parents=True, exist_ok=True)
output.write_text(
    f'#define GTA4L_LOGO_WIDTH {image.width}\n'
    f'#define GTA4L_LOGO_HEIGHT {image.height}\n'
    '#define GTA4L_LOGO_RED 16\n#define GTA4L_LOGO_GREEN 24\n#define GTA4L_LOGO_BLUE 38\n'
    'static const unsigned char mGta4lLogoAlpha[] = {\n'
    + ''.join('  ' + row + ',\n' for row in rows) + '};\n')
