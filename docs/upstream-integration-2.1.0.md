# CrossPoint 2.1.0 baseline integration

Merged in `ffc441ab` on the product branch. Hardware acceptance is still pending.

## Pinned inputs

- Product parent: `8510beda4fa05d3f85648400c39ff0b8577265c8c`.
- Previous upstream baseline: CrossPoint 2.0.0, `42d58daaabcf469a2e5e1ba871714fb9dcf51d29`.
- Integrated upstream tag `2.1.0`: `67cd59b8ee37008f0d766fd36ee4be4cebf0fb50`
  (published non-prerelease on 2026-12-15; tagged on `upstream/develop`, descending
  from `upstream/master` `2.0.0`).
- FreeInk SDK: `f588436f25c226d4d9e9de53ab042d1871a885ac` (was `5e94fe74`).
  `scripts/storage_sdk.patch` context refreshed for `SDCardManager::StartupError`;
  `scripts/input_trace_sdk.patch` applied cleanly unchanged.

`PocketDaily::FirmwareIdentity::CROSSPOINT_BASE` is updated to `2.1.0`
(`CROSSPOINT_COMMIT` `67cd59b8ee37008f0d766fd36ee4be4cebf0fb50`). The product
version remains `1.7.0`.

## Strategy: fork reader engine, upstream shell/services, compact built-in fonts

Follows the 2.0.0 integration boundary (`docs/upstream-integration-2.0.0.md`):

| Boundary | Resolution |
| --- | --- |
| Reader engine | Fork-owned (`lib/EpdFont`, `lib/GfxRenderer`, `lib/Epub`, `lib/Txt`, `lib/InflateReader`, `src/activities/reader/*`). Surgical ports: PR #4609 compact built-in font tables (`share_builtin_tables.py` + `EpdBuiltinGlyph`, saving ~331 KB Flash with 0 B extra DRAM and no cache/rendering changes), PR #4799 `GfxRenderer::displayWindow`, PR #4774 `panelGrayLevelsTag`, PR #4600 coverless 0-byte thumb marker, PR #4653/#4580 `Bitmap` ditherer reset & V4/V5 palette seek, PR #4295 MiniBidi L4 mirroring, PR #4743 `utf8ToLower`, PR #4396/#4724 dictionary Niqqud/Harakat strip and lowercase retry, PR #3666 `BmpStreamWriter` cover converters. |
| Settings & web | Fork-owned `CrossPointSettings`, `SettingsList.h`, `SettingsActivity`, `CrossPointWebServer`, `WebDAVHandler`, fork HTML pages. Adopted 2.1.0 `doublePwrBtn` (migrating `doubleClickPwrLight`), `sideButtonFollowOrientation` (default off on upgrade), `showFileExtensions`, `libraryRecentOpenedOnly`, `fadingFixSupported`, OPDS filename format, PR #4288 `WEBSOCKETS_SERVER_CLIENT_MAX=2`, PR #4562 `patch_arduino_dns.py`, PR #3908 `PluginHttp` `shouldAbort` + atomic `Storage.writeFile` token save. Reconciled WebDAV backport #4263. |
| Shell, HAL & themes | Adopted 2.1.0 HAL updates (`HalClock`, `HalGPIO` touch wake, `HalStorage` total/used bytes, `HalSystem::getEegoUid`, `HalDisplay::displayWindow`), PR #4407/#4765 `PowerButtonInput`/`PowerButtonClickInput`, PR #3908 `PluginDrainBudget` (over live STA link only), PR #4216 OPDS browser in File Transfer, PR #4549 Lyra progress bar, PR #4551 normalized header status, PR #4542 `sleepImageChanged`, PR #4373/#4603 `LibraryBuilder`, PR #4688 KOReader XPath fixes, PR #4813 USB VCOM refresh, PR #3806 XTC bit-depth detection. Preserved all Pocket Daily seams (`docs/SEAM.md`), `HalStorage::ready()`/`HalFile::rename()`, `ScreenshotUtil` 4-arg overload, and split `RTC_NOINIT_ATTR silentRebootData` to avoid bit-1 collision with `SILENT_REBOOT_SUPPRESS_POWER`. |
| I18n | Merged all 36 translation YAMLs (keeping every Pocket Daily key and adopting 2.1.0 updates/keys). |
| Excluded / deferred | `src/sync/*` (PR #4531/#4768 Sync on sleep: links wolfSSL `SecureHttpClient`, joins Wi-Fi on sleep, couples to removed `ClippingSync`; `KOReaderSettingsActivity` keeps Sync on Sleep hidden), `src/vocabulary/*` (PR #4294: fork keeps its dictionary history flow), `src/BookFontSystem.*` (PR #3934 embedded `@font-face`), PR #4563 custom UI font, PR #4654 `RowWindow` (8 KB heap), PR #4766 size+mtime EPUB cache dirs (preserves `/.crosspoint/epub_<hash>/progress.bin`), PR #4681 variable-weight font sources, PR #4428 `QueuedTurns`, S3-only `PortraitImage*`/`ImagePacked*`/`ScaledGlyph`, out-of-scope boards (`onepage`, `ws397`), and previously removed features in `scripts/crosspoint.json`. |

Persisted formats unchanged by the merge: `SECTION_FILE_VERSION = 141`, `BOOK_CACHE_VERSION = 128`,
EPUB cache path `/.crosspoint/epub_<hash>`, settings JSON backward-compatible.

## Flash and RAM measurements (ESP32-C3, 6,553,600 B OTA slot)

Before porting PR #4609, `default` measured 6,606,049 B (+52,449 B over the OTA
slot due to expanded 2.1.0 translations and adopted services). After porting
PR #4609 (`share_builtin_tables.py` sharing 55 built-in tables and compacting
`EpdGlyph` 16 B → 8 B `EpdBuiltinGlyph`):

| Environment | Program bytes | OTA slot free | Staged `.bin` | Static RAM (`.data`+`.bss`) |
| --- | ---: | ---: | ---: | ---: |
| `default` | 6,267,495 | 286,105 | 6,282,064 | 74,672 |
| `gh_release` | 6,188,739 | 364,861 | 6,203,264 | 73,120 |

Static size does not measure runtime heap or largest contiguous free block.

## Verification (host only)

- `default` and `gh_release` firmware builds: succeeded, zero warnings.
- Strict `cppcheck` (`--fail-on-defect low/medium/high`): 0 defects.
- Full host test suite (`ctest`): **1,527 / 1,527** passed (includes new
  `xtc_parser`, `font_manifest_reader`, `font_decompressor`, `bmp_stream_writer`,
  `png_to_bmp`, `button_remap_release`, `builtin_font_tables`).
- Audit & script gates: `scripts/check_crosspoint.py` (`366/429` markers, 63
  policy-tracked differences, 0 findings), `scripts/check_seam.py`,
  `scripts/check_crosspoint_plugin.py`, `test_patch_*.py` (14/14),
  `test_check_crosspoint*.py` (22/22), `test_sync_upstream.py` (15/15).

## Not verified — hardware acceptance required

- X3 and X4 runtime heap and largest free block across Wi-Fi bring-up, Nearby
  Sync, OTA, OPDS, and sleep transitions.
- Packed built-in fonts (PR #4609) rendering across all four orientations,
  especially UI headers (`BaseTheme`), reader fallback, and non-Latin scripts.
- Power-button short/long/double-click disambiguation (`PowerButtonClickInput`),
  sleep wake, and `displayWindow` partial refreshes on real X3/X4/S3 panels.
- Updated `freeink-sdk` (`f588436f`) SD mount/recovery, 16 MHz Xteink SPI
  display clock, and EEGO A4 VCOM refresh.

## Combined with the `main` reader tools (2026-12-23)

A three-way merge over `8510beda` of the reader tools and display work on `main`
with the 2.1.0 merge prepared on `feature/upstream-2.1.0`.

- Reader tools, Home covers, sync covers and the profile changes come from `main`.
- Dropped as duplicates of 2.1.0: `main`'s copy of the A4 driver, its idle
  power-off loop, its Calibrate Display action and strings, and its popup fix.
- Get Books lists Pocket Daily first and keeps OPDS Browser.
- The Home cover grid paints native-size covers, starts from the cached one, and
  keeps the 2.1.0 rule of not retrying a failed cover on every return.
- A4 book pages send the base and gray planes in one refresh.
- The simulator is pinned to upstream `841f1db`, which matches the 2.1.0 HAL, and
  both simulator patches were refreshed. The 2.1.0 branch alone cannot build it.

Checks on the combined tree: 1,535 host tests, the CrossPoint, seam and plugin
gates, cppcheck, every SDK host test, and Home, cover and sync-cover replays on
all seven simulated readers passed. App images of 6,553,600 B: `eego_a4` 94.8%,
`eego_a4_release` 94.1%, `default` 95.0%, `gh_release` 93.8%. Logs are in
`build/integration/` of the copy it was built in.

EEGO A4, 2026-12-23: the combined image (wf89cf3bc) booted, kept VCOM 0x3C and
reported BUSY and 550 ms refreshes. The user accepted its screens. Sleep covers
were washed out: the A4 used the legacy gray table. Dithering to the levels its
driver reports (we97d497b) fixed them, also accepted by the user. X3 and X4 have
not run this version, so their hardware rows for a release remain open.

## Fixes ported after the merge (2026-12-23)

An audit of the merged tree against the 2.1.0 tag found upstream fixes that had been
dropped in fork-owned files under a general "retained fork" reason. The gate only checks
that a reason exists, so it passed. These are now ported; `scripts/crosspoint.json`
names the PRs file by file.

| PR | Change |
| --- | --- |
| #4472 | Exact link path beats an earlier same-name file; image out-of-memory fails the build; bottom-up BMP past the screen edge; `drawImage` one-pixel offset; no ruby allocation without ruby; a saved position in the first spine item is kept; anchor and chapter-title lookups no longer reread the card; OPDS list separator |
| #4584 | Reader menu opened during a page render is painted once |
| #4732 | Closing punctuation stays attached after dashes and guillemets |
| #4442 | Headings are not hyphenated |
| #4444 | Bottom margin is the screen margin plus the status bar |
| #4363, #4512, #4633 | Dictionary uses the reader's touch zones, page buttons and line spacing |
| #4619, #4634 | EPUB archive stays open while indexing; Home progress reads single records |
| #4524 | EEGO A4: full gray levels for images, panel idle during long builds |
| #4431, #4284 | TrueType advances are not rounded twice; a failed face load is retried |
| #4683 | Serial test hooks in the development environments only |

A second review the same day asked of every item left out whether it was a decision or an
oversight. These were oversights and are ported too:

| PR | Change |
| --- | --- |
| #3883 (2.0.0) | A line can break after a dash with hyphenation off. Needed since #4442 turned hyphenation off in headings. Dashes only: splitting "well-known" would make dictionary lookup and highlights see two words |
| #4712 | CSS `text-transform` (uppercase, lowercase, capitalize), including inline styles and tables |
| #4325 | TrueType styles follow the file name when the font's own metadata is wrong. Unlike upstream, a file that cannot be read for a moment keeps its role, so the saved font choice survives |
| #4583 | The TrueType cache in PSRAM is sized from the font's table directory instead of always 1 MB |
| #4661 | Idle prewarm follows the reading direction |
| #3988 | HTML to plain text converts in place, without a second copy of the definition |
| #4097 (2.0.0) | The file browser asks with the translated question instead of "Delete" plus "? "; Korean gains both confirmation texts |
| #3589 (part) | Tokens split from a word keep exact source offsets when accents were composed (NFC). The fork applies the same rule to a dropped U+FEFF, which upstream does not |

At that revision `SECTION_FILE_VERSION` was 143 and `CSS_CACHE_VERSION` is 128: chapters are laid out again
once when opened. Saved positions and `book.bin` are unchanged. The CSS cache number is
fork-private from now on, because upstream uses 13 and up for its own layouts.

Section version 144 subsequently invalidated old layouts for the block and okina glyph fixes.

Fixes merged upstream after that review, ported on 2026-12-25:

| PR | Change |
| --- | --- |
| #4822 | Enlarging a JPEG no longer reads outside the decoded block. `test/jpeg_scaling` fails without it |
| #4949 | A catalogue download takes the render lock before it frees the SD font caches |
| #4954 (part) | Indexing lists are released once a book is open; the first clock read happens at boot; the page percentage is formatted without a float. The book font and clipping changes concern code the fork does not have |
| #4934 | Night Mode dithers book images on panels that skip the gray pass while inverted |

Not ported, with reasons:

- #4652: superseded by the fork's exact line culling in `ReaderPageRenderer`.
- #4659 (soft hyphens in the contents list): the fork already draws no invisible characters.
- #4713, #4428, #4379: they fix upstream code the fork replaced (`ManualTurnQueue.h`, its own
  link highlight and status area).
- #4176 (icons instead of labels in the quick settings panel): the fork keeps its text labels.
  CI runs `test/test_side_button_orientation.py` against the button mappings in all four orientations.
- #4284 release callback: the fork has no TTF variant cache to release.
- #4308, #4433 (sharing and speeding up TrueType faces): large; needs heap and timing
  measurements on a PSRAM reader first.
- #4587, #4738 (shaded boxes, small caps): they build on 2.0.0 typography the fork does not have.
- SD font catalogue (#4358, #4405, #4662, #4663, #4664, #4674): needs no firmware change. The
  reader downloads the list from upstream's font release, so new fonts already appear.
- #4643 (TXT decoding): it guards upstream's TXT-to-XHTML conversion, which the fork lacks.
- #4766, #4789 (cache identity by size and date): solved differently. The fork keeps the
  path-only folder name and records the book in `source.bin` inside it
  (`src/util/BookCacheIdentity.cpp`), so a book copied again unchanged keeps its position.
- `TxtReaderActivity` still takes the larger of margin and status bar. TXT progress is a
  bare page number, so changing its page height would move saved positions.
