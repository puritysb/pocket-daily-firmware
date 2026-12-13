# CrossPoint port checks

## Audit on 2026-12-13

[CrossPoint 2.0.0](https://github.com/crosspoint-reader/crosspoint-reader/releases/tag/2.0.0)
(`42d58daa`) is the latest published stable release checked. It is an ancestor
of Pocket Daily `8fb7e5a2`. The audit includes local firmware changes.
The [integration record](upstream-integration-2.0.0.md) explains which parts
of the reader, settings system and web server the fork retained.

Of 420 source markers, 362 match and 58 differ. A feature can produce multiple
markers. For example, removing clipping affects menu rows, handlers, activities,
options and sync settings. These counts measure source differences only.
The audit also found 57 absent paths. The exact lists and reasons are in
[the comparison policy](../scripts/crosspoint.json). Recording a gap keeps
it visible and lets the check detect further losses. It does not approve
dropping the feature permanently.

| Comparison | Matched / upstream | Findings |
| --- | ---: | --- |
| EPUB menu and dispatch | 18 / 19 and 16 / 17 | Bluetooth is missing in both. Home is still available in More. |
| Settings and numeric constants | 70 / 80 and 131 / 145 | The stock reader has seven spacing presets, configurable paragraph indentation and a transparent cover option. The fork has four spacing presets. |
| Activity files and launch sites | 58 / 61 and 14 / 15 | The fork opens SettingsActivity. The shared word picker handles clipping. The BLE and dedicated clip selection activities are absent. BMP viewing moved to ReaderNavigation. |
| Web routes and WebDAV method references | 24 / 42 and 11 / 11 | The stock browser plugin host, job, relay, crypto, fetch, book key, plugin filesystem and related assets are absent. |
| Plugin event emission | 5 / 5 | Book download, sleep, open, exit and session emission sites are present. |
| Home identifiers and build profiles | 6 / 6 and 6 / 9 | The identifiers include NONE. Profiles include slim. Metalio E-Ink 4, PaperMono and Picco are outside the seven simulator models. |
| Selected implementation checks | 3 / 10 | Sleep cover confirmation, font damage warnings and dictionary history are present. These checks deliberately target known divergences in rendering, formats, radio and reader UI. |

The registry comparison is separate. Of 81 literal names in the upstream
settings files, 70 are also present in the fork. See `registry.missing` for
the 11 differences. The web settings API now includes dictionaryName when
a dictionary is installed. CrossPoint now uses `lineHeight` and migrates old
`lineSpacing` values. Pocket Daily still writes `lineSpacing`. Check settings
round trips in both directions before changing either index mapping.

### Reader restoration on 2026-12-13

In EPUB, choose Create Clipping, move to the first word, select, move to the
last word and confirm. On touch panels, hold the first word and use Select,
tap the last word and choose Clip. View Clippings opens the current book's
list. Tap or confirm to jump, hold to delete with confirmation. The list
reads six entries at a time from /clippings/highlights.jsonl. Selection is
limited to one page and 1,024 UTF-8 bytes. The anchor is the saved page
position. Multi-page selection, persistent word highlighting, the stock
sidecar/export and remote clipping sync remain open.

The short power action uses ID 6 on button models. On models without a Home
key, long confirm uses ID 5 with longPressMenuOrder 2. Version 1 stored the
retired bilingual action there. Keep its migration to Disabled.
Dictionary definitions accept confirm or long touch for another lookup.
Back reopens up to six prior headwords and restores the definition page.
The viewer keeps one rendered definition. SD font validation checks packed
length and bitmap bounds before caching. A damaged glyph triggers one
reader warning per font load.

The C3 release image before the overnight preview fix measured 6,244,528 bytes with 309,072 bytes
free. Run `python3 scripts/check_reader_images.py` to rebuild all five
release binaries covering seven profiles and check the chip, board,
embedded version, digest and both partition slots. The output is
`build/crosspoint/images.json`. The optional `--existing` flag only checks
existing artifacts. It cannot establish whether they are current.

### Earlier X3/X4 font optimization on 2026-12-13

Actual PlatformIO gh_release binary sizes, including headers and padding.
Both projects use two 6,553,600-byte application slots. Compare each image
against one slot. The stock build uses the unmodified tag and SDK. The fork
uses the local board patches. The published X3/X4 asset is 5,537,104 bytes,
736 bytes smaller than the local stock build.

| Bytes | Stock 2.0.0 | Pocket Daily before | Pocket Daily after |
| --- | ---: | ---: | ---: |
| OTA image | 5,537,840 | 6,382,672 | 6,223,808 |
| Available | 1,015,760 | 170,928 | 329,792 |
| Noto Serif | 0 | 699,781 | 699,781 |
| Noto Sans | 916,817 | 711,511 | 711,511 |
| Ubuntu | 319,305 | 230,434 | 230,434 |
| Offline Japanese starter font | 0 | 336,319 | 173,665 |
| PocketDaily namespace | 0 | 353,815 | 353,759 |
| Translation strings | 435,773 | 425,793 | 426,920 |
| Hyphenation tries | 351,458 | 351,458 | 351,458 |
| Selected web assets | 79,568 | 90,369 | 90,369 |

Only the first two rows are image totals. Other rows match selected flash
symbol names and the old embedded font object. Aliases, inlining, omitted
libraries and linker alignment prevent summing these rows into an image.
Run `python3 scripts/firmware_space.py --nm /path/to/riscv32-esp-elf-nm
stock/firmware.bin .pio/build/gh_release/firmware.bin` with the corresponding
ELF and map files alongside each image. Local CI checks the actual OTA
size after both builds and saves JSON under build/ci-local.

The offline installer decompresses independent 4 KiB blocks, verifies the
decoded count and Adler-32, and only publishes a complete temporary file.
Revision 3 stays unchanged. The reader still uses the original SD bytes.
The decoder test checks exact output, short writes and truncation.

This pass restores nine markers. On touch boards without a Home key the
power menu exposes bookmark, sync and reader menu. The UI skips clipping
and maps its indices to persisted values 7–9. On boards without a Home key
long-press footnotes uses stored value 6. The monochrome image option keeps
text antialiasing. Plugin open follows the first displayed page. Session
accounting tracks successful forward turns and flushes before sleep or exit
for enabled subscribers. Plugin delivery and physical panel behavior need
separate device tests.

### What to review first

1. Review settings migration before copying upstream indices. Keep one-press sleep as the product default. Preserve
   existing spacing and font choices. KOReader server type and custom headers
   live in a separate activity. That does not imply the same web settings API.
2. Review the remaining reader interactions and BLE link note titles.
   The fork uses its own CJK layout and TXT reader. Compare rendering before
   porting engine code. The built-in bold italic fallback was a flash tradeoff.
3. Budget multi-page clipping and GIF decoding separately. Browser
   plugin APIs need their own access and storage review. The HID central-only
   configuration conflicts with Nearby Sync's peripheral role. LCP requires
   a different crypto configuration. Do not enable these via build flags alone.

The [development snapshot](https://github.com/crosspoint-reader/crosspoint-reader/tree/5937ec3abd6febb196033d9da68e408e98df7c57)
has 169 additional commits. Watch items include vocabulary history, publisher
fonts, sync on sleep, recent-book filtering, file extensions, side-button
orientation and power double-click. Some have downstream alternatives.
Development previews are advisory. They do not change the stable pin.

## Run the checks from the firmware checkout

- `python3 scripts/check_crosspoint.py` checks the working tree offline using
  the pinned Git history. Use a full clone. The output is
  `build/crosspoint/audit.json`.
- `scripts/sync-upstream.sh --check` fetches the two lines and writes
  `build/crosspoint/stable.json` and `develop.json`. With another branch
  selected, it compares that branch's committed tree. Preview findings do
  not block discovery. A missing development ref is reported explicitly.
- For a published tag, use the [sync procedure](../.claude/skills/fork-sync/SKILL.md).
  Preview its exact commit with `--dry-run --ref TAG`. The merge command
  leaves an uncommitted merge. A new pin or unresolved conflicts require
  review. Do not rerun the merge to verify a resolution.
- After resolving both sides, set `previous` to the old baseline and
  `baseline` to the full verified release commit in `scripts/crosspoint.json`.
  Only the initial audit uses identical pins. Run the offline check.
  For each `review_required` path, either integrate the exact upstream file
  or add a `reviews` entry keyed by path with the upstream blob ID in
  `upstream` (or `deleted`) and a specific `reason` describing the resolution.
  Remove obsolete reviews. Reconcile changed paths in `removed` and individual
  markers in `decisions` and registry keys in `registry`. Never copy the preview wholesale into the policy.
- Run `scripts/sync-upstream.sh --verify --ref TAG` on the checked-out branch.
  It checks the target, runs local CI including both firmware builds, then
  rebuilds all seven simulators and drives them with the sibling Mac app.
  Afterward, `python3 scripts/simulator/check_reader_actions.py` checks
  the X4 local event queue and compares the Sticky power and tap menus,
  bookmark file, persisted action IDs and first-boot font on clean cards.
  The clipping test exercises selection on every profile, button navigation
  back to the saved page and a nested StarDict lookup on X4.
  Local CI also runs the fleet when the policy differs from the comparison
  base. The Mac needs Xcode, ImageMagick and the matching companion renderer.
  Reports are under the sibling app's `.build/reader-fleet-*/report.json`.
  Hardware acceptance is separate. No command here approves a flash or push.

## Boundaries

The source check scans registration patterns, explicit numeric values and
selected calls. It also compares paths under `src`, `lib`, `platformio.ini`
and the SDK gitlink. Inspect conditional compilation, changed defaults,
third-party SDK internals and behavior manually when they change. The local
SDK can contain build patches. A matching identifier alone cannot establish
runtime behavior. Extend the scanner and its fault tests if upstream changes
registration syntax. The hosted workflow checks sources and host tests.
The Mac fleet covers app settings, rendering and navigation, including
Sticky's bottom swipe, More → Go Home and the two Pocket Daily shortcuts.
It does not run a stock CrossPoint binary or certify hardware.

## Multilingual regression checks

On 2026-12-13 the SD bitmap path gained CrossPoint's Indic shaper from
[upstream change 472021cb](https://github.com/crosspoint-reader/crosspoint-reader/commit/472021cb).
The stable audit pin stays unchanged. A port run with
`CROSSPOINT_PORT=1 scripts/ci_local.sh` now checks automatic font transfers,
the upstream syllable corpus and 28 reading cases on each model. Set
`READING_PYTHON` to a Python interpreter with Pillow and uharfbuzz.
For a paired screen comparison install NumPy there too and set
`READING_BEFORE` to the directory of previous simulator executables.
See [reader fonts](reader-fonts-v1.md#multilingual-checks) for the checks
and their limits.
