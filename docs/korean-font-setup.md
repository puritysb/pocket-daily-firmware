# Korean Font Setup (RIDIBatang)

Pocket Daily includes a Korean starter font. To use RIDIBatang for Korean
EPUBs, build the optional SD card family and select it in the reader.

## What gets installed

The [SD font catalog](../lib/EpdFont/scripts/sd-fonts.yaml) defines six
regular sizes for RIDIBatang. Bold and italic use the regular face.

```text
.fonts/RIDIBatang/RIDIBatang_8.cpfont
.fonts/RIDIBatang/RIDIBatang_10.cpfont
.fonts/RIDIBatang/RIDIBatang_12.cpfont
.fonts/RIDIBatang/RIDIBatang_14.cpfont
.fonts/RIDIBatang/RIDIBatang_16.cpfont
.fonts/RIDIBatang/RIDIBatang_18.cpfont
```

The builder downloads the [pinned font source](https://raw.githubusercontent.com/fonts-archive/RIDIBatang/f1628238e56fd41c12451dfc7d975527b61ebfc7/RIDIBatang.otf).
It converts the `hangul,latin-ext,punctuation,reading,symbols` presets and
fills missing characters from the default fallback where available.

## Installation

1. [Build the files](#rebuilding-from-source) and copy the RIDIBatang folder
   into `.fonts/` at the root of the SD card.
2. Safely eject the card, insert it into the reader and start the reader.
   It scans the font directories during startup.
3. Select **Settings → Reader → Font Family → RIDIBatang**.

## Verification

Open an EPUB with both Korean and Latin text. With Font Family set to
`RIDIBatang`, Hangul syllables and Latin letters both render.

If Korean characters still appear as boxes, check the directory and file
names above. On a development build, run `python3 scripts/debugging_monitor.py`
from the repository root. Look for `SDREG` messages about discovery and
`SDCF` messages about loading the selected file.

## License attribution

Required by SIL OFL — keep this notice with any redistribution of the font
files:

```
RIDIBatang is licensed under the SIL Open Font License 1.1.
Copyright (c) 리디주식회사 (RIDIBatang Inc.), all rights reserved.
Source: https://github.com/fonts-archive/RIDIBatang
```

## Rebuilding from source

```bash
cd lib/EpdFont/scripts
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
.venv/bin/python build-sd-fonts.py --only RIDIBatang
# → output/RIDIBatang/RIDIBatang_{8,10,12,14,16,18}.cpfont
```
