# Reader fonts from the companion app — v1

Implemented 2026-10-31. The app manages the fonts on the SD card through
CrossPoint’s font API and a memory-bounded companion settings handler. Additional fonts come
from **Settings › System › Manage Fonts** on the reader (CrossPoint's catalog)
or from a `.cpfont` file the user sends through the verified Pocket transfer to
`/.fonts/<family>/`.

## Advertisement

`GET /api/status` reports `"readerFonts": 1` only in the Same Wi-Fi companion
profile (`Profile::COMPANION`). The private-AP profile keeps its minimal route
set and omits the key. Stock CrossPoint has no key but serves the same routes in
File Transfer; the app treats a non-Pocket reader as capable and reports a 404
as unsupported.

The optional `scriptFonts: 1` capability is also exclusive to the companion
profile. It enables automatic selection of Pocket script families in EPUBs.
Clients without that key must skip automatic script transfers. The existing
font list, settings and file format remain usable.

In the Same Wi-Fi profile, S3 boards report `vectorFonts: 1`. This includes
TrueType and OpenType CFF outlines. The two S3 build configurations enable
FreeInkFont's optional CFF driver and its PostScript dependencies. Both X3
and original X4 still use bitmap files. A vector family has `sizes: [0]`.

The upload receipt confirms SD storage. A successful commit alone cannot
show that FreeType accepted the file. The registry inspects each face on
the next scan and can omit unsupported files or select a different file
for a duplicate style. The app should read back the catalog and check the
requested family and files before reporting that a font is available.
Earlier S3 development builds advertised vector support with the CFF
driver missing. They can store an OTF but omit it from the catalog.

For a regression, run the SDK's host font test with
`FREEINK_FONT_CFF_FIXTURE_DIR` set to the absolute path of
`lib/EpdFont/builtinFonts/source/OpenDyslexic`. Also check the actual
S3 firmware link map for `cff_driver_class` and confirm the uploaded
`OpenDyslexic-Regular.otf` on a reader. The host test enables the driver
itself and cannot establish which options the board used.

## Routes (companion profile)

| Method | Path | Handler | Notes |
|---|---|---|---|
| `GET` | `/api/fonts` | stock `handleFontList` | Marks the registry dirty first, so files the Pocket upload stream published are listed. |
| `POST` | `/api/fonts/delete` | stock `handleFontDelete` | `409 {"error":"Reader is busy"}` while a file mutation or transfer is active. A missing family returns `{"ok":true}` (stock). |
| `GET` | `/api/settings` | stock `handleGetSettings` | Streamed array (about 9 KB). The app reads only `fontFamily`. |
| `POST` | `/api/settings` | `handleCompanionFontSettings` | Send only `fontFamily` or `fontSize` or both. Invalid options return 400, a busy reader returns 409 and a failed save returns 503. |

Payloads are exactly those in [webserver-endpoints.md](webserver-endpoints.md)
(Settings API, Font Management API). `fontFamily` is an option index: the
built-in faces first, then the SD families in `/api/fonts` order. The routes
carry no reader identity; the app confirms `/api/status` `deviceID` and re-reads
the list immediately before each change.

As of 2026-12-27 the companion path accepts a nonempty JSON object up to
512 bytes. Both indices must be JSON integers in range. A size index uses
the sizes available before the request. The reader checks both fields before
applying either. It keeps the built-in fallback when choosing an SD family,
skips unchanged saves and restores the previous in-memory values if saving
fails. Saving streams the same board-specific fields from the base settings
list without constructing another menu. After a lost reply, verify the
reader identity and selected option before deciding whether it took effect.

## Reader behavior

A chosen SD family is used for books (`SdCardFontSystem::ensureAutomaticReaderFontLoaded`).
With a built-in selected, Korean EPUBs (ko or kor, including region tags)
use PocketGothic when present and the boot-installed PocketHangul otherwise.
The reader scales the closest size when an exact file is unavailable.
The app checks the identified Same Wi-Fi reader for the PocketHangul 12 pt
family after a Korean library book is saved. It sends only missing PocketGothic
and PocketMyeongjo files for the current size via the atomic upload route.
Changing size in the app fills missing sizes on readers that have an enhanced
family. An interrupted optional transfer does not undo the book receipt.
See [Korean fonts](../assets/fonts/PocketKR/README.md) for distribution terms.

Paragraph alignment 5 uses left alignment and a one-third-line extra gap for
Korean EPUBs, justification and a half-line extra gap elsewhere. The extra gap
requires the spacing toggle. The existing section key includes alignment.
Legacy 0 migrates once to 5 because the old format stored the same value for
default and manual justification. An explicit 0 with languageAlignmentV1 set
remains justified. Other saved alignments are unchanged.

For other languages, Pocket Daily reads books in the automatic
`PocketSansWorld` face when it is installed. Choosing `PocketSansWorld` itself
keeps the automatic, scaled path. The change applies to the next book opened.

## Script fonts

The Apple app supplies one 12 pt bitmap family per script, scaled by the
reader to the requested size. The EPUB language and explicit script subtag
select the family in `lib/Utf8/ScriptFamily.h`. A manually selected SD family
takes precedence. The app leaves the book and selection unchanged.

CrossPoint develop `e204e686` includes the Indic engine from `472021cb`.
This port uses the upstream layout blob, glyph tokens and OpenType shaper
for ten Indic scripts. Only the SD bitmap path is integrated. Text stays
Unicode in the page cache and is shaped for width and display. The v141
section version invalidates earlier line breaks. The no-PSRAM build uses
the upstream flash cache in the unused spiffs partition. Test on a C3
before publishing. A host run cannot verify flash wear or heap headroom.

Arabic uses MiniBidi and presentation forms. Thai uses zero-advance marks,
stacking and character-boundary wrapping. It has no dictionary segmenter.
Neither uses the Indic OpenType shaper. The family choice is per book and
does not promise coverage of every script in a multilingual paragraph.

## Download catalog

The catalog for manually chosen families is separate from automatic script
transfers. When generating the Pocket Daily catalog, pass
`--descriptions-from lib/EpdFont/scripts/sd-fonts.yaml` to
`scripts/generate-font-manifest.py`. For each advertised script the generator
checks representative characters in every size and style. Each sample needs a
valid interval, a bounded glyph record and a nonempty bitmap inside that style.
Add a sample before advertising a new script. These checks cannot establish
full language coverage, shaping quality or regional glyph forms.

As of 2026-12-26, NotoSansExtended supplies Latin, Greek and Cyrillic.
Its input fonts lack the Georgian, Armenian and Ethiopic samples. Older
catalogs may still list those scripts. The companion ignores those three claims
for this family and distinguishes Japanese, Simplified Chinese and Traditional
Chinese recommendations when the book and family provide enough information.
The broad `cjk` tag and the reader file format are unchanged.

## Multilingual checks

The companion supplies a missing PocketSansWorld family after saving an
EPUB tagged for Chinese, Japanese, Greek, Cyrillic or Hebrew text. It uses
the existing identified Pocket Daily font and atomic upload routes and
includes the font notices. No settings write is needed.

Run `scripts/simulator/check_global_reading.py` with Python and Pillow.
Pass `--fleet` pointing to the app's successful Mac `--world` run and
`--out` pointing to a new directory. An optional `--baseline` directory
of v10 simulators exercises cache migration and reopening. The gallery
records page turns, glyph coverage and restored page bodies. It cannot
measure physical contrast or establish typographic quality in each language.

Use a fresh output folder for every run. Each simulated SD card gets
independently writable fonts. Where supported on macOS, identical font
data shares disk blocks through copy-on-write. The gallery uses PNG files.
After all checks pass, the runner verifies the dimensions and every RGBA
pixel of each PNG before removing the matching temporary BMP. Failed runs
and captures without a PNG keep their raw files. Use `--keep-bmp` to keep
the raw set for a successful run as well.

For paired screen checks pass `--before` with the previous seven executables.
Run `scripts/simulator/check_script_ink.py <output>` with NumPy and Pillow
to count the renderer's dotted fallback rectangles and top or side edge ink.
Run `scripts/simulator/check_script_shapes.py --corpus` with uharfbuzz after
building the host tests. It compares the actual shipped layout blobs against
HarfBuzz via the upstream test CLI.

## Evidence

- Host: `LibraryFontSystem.ChosenSdFamilyWinsOverAutomaticWorldFace` (fails
  without the change); full host suite 1150/1150.
- X4, developer build `…fix-honor-chosen-reader-font-2b7598ce-w7ded7a3e`, Same
  Wi-Fi: `readerFonts:1`, list of 9 families, settings 9,061 B, font-only and
  invalid-JSON rejections, free heap 38,192 → 37,724 B with the routes
  registered. Rendering a book in a chosen face was not inspected on the panel.
