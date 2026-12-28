# Fork Delta Register

Every change this fork carries in files inherited from CrossPoint, classified so
that each one has an owner decision: send it upstream, keep it as a device or
product patch, or delete it. `docs/SEAM.md` owns the *mechanics* of the product
boundary (hooks, include rules, mirror obligations); this register owns the
*intent and evidence* behind each inherited-file change.

Baseline update 2026-11-06: `feature/upstream-2.0.0` merges CrossPoint 2.0.0
(`42d58daa`) and keeps the fork engine, settings and web server wholesale; the
per-file audit below predates it and must be re-run against 2.0.0 after that
branch lands. Boundary decisions: `docs/upstream-integration-2.0.0.md`.

Previous baseline: CrossPoint 1.6.5, `upstream/master` `93e98bb7`, fully merged into
`main` at `04aae8c3`. Audit date 2026-10-01. At that point the fork modified
120 inherited `src/`/`lib/` files (+13.3k/−2.8k lines outside the two product
directories). Reproduce with:

```sh
git diff --name-only --diff-filter=M upstream/master..HEAD -- src lib | grep -v pocket_daily
git diff --numstat upstream/master..HEAD -- src lib | grep -v pocket_daily
```

## Current status and next work — 2026-10-05

Checked against product `main` at `a96170e1` and live GitHub PR/CI status.
The latest main build workflow succeeded; the separate PR-links workflow was
skipped. No product PR is open. These are existing CI results, not a new local
build or device test. The 2026-10-01 inventory and measurements below remain
historical evidence; candidate status does not mean ready for submission.

### Completed in the product

- Shell labels/routing, stock theme restoration and UI-pack/frame-capture
  removal: PRs #8–#9. Hardware acceptance remains open.
- Bounded reader-file download (`readerFiles: 2`): PR #13, `433b3e7d`.
  Policy/reassembly tests exist; HTTP transport and device throughput remain
  unverified. See [reader-files.md](reader-files.md).
- 32-entry line-break gap window and nonuniform reference test: PR #16,
  `0ed52bf7`. The 64-entry device result does not validate this final revision.
- Stale book-origin fix: PR #18, `67828475`; stock opens reset the origin,
  reader-internal reopens preserve it.
- Version 0.1.0 / lineage 2 preparation: PR #19, `a96170e1`. Publication is
  separate from the completed merge.

### Software triage queue (proposed order)

This is a work queue, not a claim that the candidates have been re-ported,
benchmarked, or cleared of duplicates on today's upstream. For every U item,
first inspect current `develop` and search open/closed issues and PRs. Drop an
already-fixed or equivalent change; keep a fork-only dependency in H/P. Prepare
only an independently useful stock fix with a failing-before test. Record the
base SHA, fixture, command, output and fault-injection result beside each item.

| Order | Items | Next concrete proof / decision | Completion gate |
|---|---|---|---|
| 1 | U-EPUB-7 | Rework the patch so U+FEFF never enters the 200-byte word buffer, then clip the four affected Frankenstein paragraphs on a reader. | Word splits and NFC composition equal the base at the buffer boundary; heap and largest free block measured; the owner tests on hardware, writes the PR text and opens it. |
| 2 | U-HAL-2, U-EPUB-2 | Fail the allocation on stock and prove a clean error without a published partial cache. | Deterministic failure tests and unchanged section bytes. |
| 3 | D duplicates, Q automatic font/network | Recheck each D entry against current source before deleting; compare explicit font selection, OPDS limits, transfer profiles and TLS/power-save behavior with stock. | Per-item keep/remove rationale plus tests for the affected behavior; restore stock only where no required device/product behavior is lost. |
| 4 | U-FONT-1, U-HAL-1, U-GFX-1 | Re-port independently; measure calls/bytes, allocation history and stack; compare section bytes/pixels. Existing fork figures are not new stock benchmarks. | Host equivalence and Latin/CJK regressions first; device time/heap/four-orientation proof before claiming device gains. |
| 5 | U-EPUB-4/5, U-FONT-2, U-NET-3, U-SYS-1/2/3, U-UI-1 | Follow each row's missing-proof checklist. In particular, separate Unicode support from bundled product fonts. | Stock benefit and focused tests established before PR preparation; keep hardware-dependent assertions pending. |
| Deferred design | U-NET-4, layout prebuild, XPointer, deferred progress save | Compare upstream equivalents and discuss design before porting broad changes; TIME_WAIT uses private lwIP APIs. | RFC-quality evidence; no direct extraction of product files. |

R-8 (indexing/inflate) and Q stack sizes remain device-measurement work, not
confirmed fixes to implement blindly. Do not shrink stacks or remove network
limits based only on a host test. Existing R fixes still need the device cases
listed below; “Fixed” means the code change landed, not hardware acceptance.

### Submitted upstream and deferred acceptance

- [#3813](https://github.com/crosspoint-reader/crosspoint-reader/pull/3813):
  merged 2026-11-10.
- [#3814](https://github.com/crosspoint-reader/crosspoint-reader/pull/3814):
  closed by us 2026-10-30 after `develop` rewrote the gap rules.
- X3/X4 navigation, radio, download SHA-256, heap, sleep/recovery and release
  acceptance are deferred by the owner. Record exact commit/image hash in
  [release-checklist.md](release-checklist.md); no release is signed off here.
- App implementation and UI-host re-import belong to the app session. This
  audit does not assert their current completion. Cross-repository protocol
  acceptance remains a separate gate.

## Buckets

| Bucket | Meaning | Where it lives | On an upstream merge |
|---|---|---|---|
| **U** upstream candidate | Fixes a defect or cost for any CrossPoint user, independent of Pocket Daily, the companion app, or X3/X4-only constraints | Inherited file, as a separable commit | Keep until accepted upstream, then take upstream's version and delete ours |
| **H** device / fork | Only meaningful under the C3 no-PSRAM X3/X4 budget, or the fork's own formats and release channel | Inherited file, registered here | Reconcile by hand; never send upstream |
| **P** product | Exists for Pocket Daily, the companion contract, BLE, or Live Studio | `src/pocket_daily/` behind SEAM hooks | Re-apply hooks only |
| **D** duplicate | Upstream already has an equivalent | — | Delete ours, keep upstream's |
| **R** fork regression | The fork lost or broke something, usually during a merge | — | Fix in the fork first, with a test |
| **Q** stock deviation | Changes stock behavior a CrossPoint user would notice, without an agreed product reason | — | Decide: promote to P with a reason, or restore stock |

## Evidence standard for a U entry

A candidate is **PR-ready** only when every row below is filled with a checked
fact. Anything missing stays listed under "Missing proof".

1. **Defect / cost:** the concrete failure or measured cost on stock CrossPoint,
   not on the Pocket shell.
2. **Mechanism:** why the change removes it (for example DRAM vs SD I/O count).
3. **Numbers:** before → after, with the command or build that produced them.
   Host numbers must name the corpus. Device numbers must name the board,
   commit, and artifact hash.
4. **No-regression proof:** byte-identical outputs where layout must not change
   (section `.bin`, rendered frames), heap floor and largest block, and the
   existing host suite.
5. **Tests:** host tests that fail before and pass after, runnable on
   `upstream/master` plus the change alone. A test that guards new logic
   must also fail under an injected fault in that logic (off-by-one, wrong
   index), and its fixture must be able to tell the cases apart: the first
   long-line test for the #3814 gap window passed with every slot bug because
   the stub renderer's space advance was a uniform 4 px.
6. **Extraction:** the change applies as a standalone commit on
   `upstream/master` with no `pocket_daily` include and no fork-only format.
7. **Heap history:** a change that adds or enlarges a heap allocation, even a
   transient one freed in the same function, needs either an allocation trace
   identical to the baseline (count, sizes, order) or a device measurement of
   the largest free block (`ESP.getMaxAllocHeap()`) before and after. Total
   free heap is not enough, and reasoning about lifetimes is not evidence: a
   transient vector moves where the next long-lived allocations land
   (crosspoint-reader#3814 review, 2026-10-01: −13,312 B largest block on X3
   from a 4 B/word temporary). A stack alternative needs the
   compiler-reported frame of the function and any helper it adds
   (`PLATFORMIO_BUILD_FLAGS=-fstack-usage`, then the `.su` file next to the
   object): the same review counted +128 B of frame and an 80 B lambda frame
   that the first stack version had not disclosed.
8. **Disclosure:** the PR body states what was verified on a host and what was
   not verified on hardware, and the AI-usage line says who verified what. Do
   not write "verified by me" for checks the account owner did not perform.

Status values: `candidate` → `needs-port` (must be rewritten onto current
upstream code) → `evidence-ready` → `pr-open` → `merged-upstream`.

Upstream PR branches are cut from `upstream/develop` (the upstream default
and PR target; `upstream/master` is the stable line this fork merges) in a
separate worktree (`git worktree add ../crosspoint-upstream-pr upstream/develop`,
then `git submodule update --init freeink-sdk`), carry only the change plus an
upstream-style test that fails before and passes after, and are pushed to
`origin` as `upstream-pr/<topic>`. Before opening, search upstream issues and
PRs (open and closed) for the same change and cite any overlap. Opening the PR
against `crosspoint-reader/crosspoint-reader` is an owner-approved step.

## U — upstream candidates

Ordered by value divided by extraction cost. "Recorded" numbers come from the
cited commit or document and have not been re-measured in this audit.

| ID | Change | Status | Recorded numbers | Existing tests | Missing proof |
|---|---|---|---|---|---|
| U-HAL-1 | `HalFile` write-behind buffer (`HalFile::setWriteBuffer`, `lib/hal/HalStorage.h:139`; used by `Section.cpp:395`) — fd4a58df | candidate | ~59,000 → 83 `write` calls per 100 KB of chapter (fd4a58df, `docs/reader-perf.md`) | `test/hal_storage` `WriteBufferBatchesSmallWritesWithoutChangingBytes` | Device chapter-build time before/after; section `.bin` byte identity on a corpus; peak heap +2 KB. Split from the `ParsedText` half of fd4a58df |
| U-HAL-2 | OOM-safe `HalFile` (`makeUniqueNoThrow<Impl>`, no `assert(impl)`) — 391e12fd, b818e819 | **ready to prepare**: `develop` c23953ee still allocates with `std::make_unique` (`HalStorage.cpp:181,203,215,272`), which aborts on OOM under `-fno-exceptions` | — (correctness) | `test/hal_storage` StorageAllocation cases | Allocation-failure host test on upstream baseline |
| U-EPUB-1 | Measure each line-break gap once in `ParsedText::computeLineBreaks` — fd4a58df, re-ported 2026-10-01 onto upstream's gap rule | **closed by us** 2026-10-30 [#3814](https://github.com/crosspoint-reader/crosspoint-reader/pull/3814): `develop` rewrote its gap rules. Reopen only with new measurements | Host allocation trace, 3,328-word paragraph: baseline 1,549 allocations / peak 49,664 B; gap vector 1,550 / 62,976 B (+13,312 B, the reviewer's delta); stack window 1,549 / 49,664 B with the same size sequence. Lookups (400 words, 480 px): 5,847 → 1,137. Reviewer's X3 timing with the vector version: initial layout −10.8 % (English), −4.1 % (Korean); page rendering unchanged. Fork golden digest unchanged `0x6b8020d1993c5848`, host layout 157–165 ms (baseline 181–204 ms). Frames (RISC-V `-fstack-usage`): develop 176 B; 64-entry 304 B + 80 B helper; 32-entry 240 B. Lookups with 32 entries: 13 words/line 5,847 → 1,137; 24/line 51,532 → 5,831; 40/line 83,080 → 21,607; 66/line 135,662 → 74,189. Reviewer's X3 re-test of 2e53b6f4: initial layout −11.1 % English, −3.8 % Korean; largest block equal to baseline (17,396 B median) | `LineBreakCost.MeasuresEachWordGapOnceInTheBreakSearch`, `LineBreakCost.CachedGapsMatchDirectMeasurement` (pair-dependent gaps vs an independent reference, 200 paragraphs, mutation-checked; fork and upstream branch); off-tree differential run of 4,000 random paragraphs identical on develop and all three revisions, also under ASan/UBSan; fork `ReadingPositionLayout.SectionFilesMatchTheLayoutGolden`; upstream suite 419/419 on develop | Device timing, largest-free-block and stack headroom for final 32-entry revision `236cde79`; prior 64-entry device evidence is not this revision |
| U-EPUB-2 | nothrow `Page` allocation plus `outOfMemory_` in `ChapterHtmlSlimParser` — 5f1806a3 | **ready to prepare**: `develop` c23953ee has six bare `new Page()` calls in `ChapterHtmlSlimParser.cpp` (570, 807, 843, 2076, 3417, 3479) beside nothrow ones | Field abort at 12,276 B largest block (51191628) | none | Allocation-failure host test proving a clean build failure and no committed partial; hand-split from text-offset hunks |
| U-EPUB-3 | `Section::mayHaveMorePages()` / `isCatchingUp()` so a suspended partial does not skip the rest of the chapter — 5f1806a3 | **dropped** 2026-12-23: `develop` extends a partial chapter in its own loop (`EpubReaderActivity.cpp:2010-2022`) | — | `test/reader_layout` uses it, no dedicated case | Host test: paused partial, forward turn, assert same spine |
| U-EPUB-4 | Replace U+FFFD titles with the filename, clear U+FFFD authors (`Epub.cpp:17-45`) — 5bdacea0, 819ecd3d | candidate | — | none | Unit test on metadata sanitizing; exclude the `recent.bin` migration |
| U-EPUB-5 | Grapheme-safe hyphenation and CJK breaks (`Hyphenator.cpp:173-195`, `ParsedText.cpp:170-172`) — cd0f98c4 | needs-port | — | `test/hyphenation_eval/HyphenatorClusterTest.cpp`, `test/utf8_compose/Utf8ClusterTest.cpp` | Depends on fork `Utf8.h` helpers; send together with U-FONT-2 |
| U-EPUB-6 | Zero the whole `PageLink::href` buffer (`lib/Epub/Epub/PageLink.h`) | **merged** 2026-11-10 [#3813](https://github.com/crosspoint-reader/crosspoint-reader/pull/3813) | Upstream writes all 256 bytes of `href` (`FOOTNOTE_HREF_LEN`; the PR text first said 128, corrected after review) (`Page.cpp` serialize) after copying only the string, so section files carry uninitialized heap bytes: the same book produced different section bytes in Release vs ASan (`0xBE` fill) builds until fixed | Upstream branch: `PageLinkTest.ConstructionZeroesTheWholeHrefBuffer` (fails at byte 1 on the old constructor); upstream suite 418/418 on develop | Await upstream review; host-only verification disclosed |
| U-EPUB-7 | Count a dropped U+FEFF in source offsets | **not ready**: the 2026-12-24 patch regresses at the word-buffer boundary | Reproduced on `develop` c23953ee (2026-12-23): `time<U+FEFF>—<i>now</i>` is clipped as "time— now" instead of "time—now", and later tokens of the word report offsets one short. Standard Ebooks writes U+FEFF before dashes | Fork: `DroppedByteOrderMarksKeepSplitTokenOffsets` | Local branch `upstream-pr/feff-source-offsets` (not pushed) fixes four paragraphs of the Standard Ebooks Frankenstein, but puts U+FEFF in the 200-byte word buffer. That moves the split: jamo and accents near it stop composing, and 66 CJK characters before U+FEFF and a dash still gain the space. Add those cases, keep the splits, and recheck the v82 rebuild. CrossInk already has an offset test |
| U-ZIP-1 | `ZipFile` reads the EOCD signature and fields through `reinterpret_cast<uint32_t*>` at byte offsets (`ZipFile.cpp:253,270`) | **do not propose**: open [#2614](https://github.com/crosspoint-reader/crosspoint-reader/pull/2614) replaces the same reads, and #3483 was closed for lack of device evidence. UBSan reports both loads at `ZipFile.cpp:213,228` on `develop` c23953ee with the stock `ZipFileTest` | UBSan: misaligned 4-byte loads on every EPUB open (host) | none | `memcpy` reads; UBSan-clean host run. Works on the C3 today, so this is portability/UB, not a device crash. 2026-12-24: the #2614 scan, ported into a 1.7.0 developer image, opened a normal EPUB and its test books 02, 04 and 06 on X3 and X4 (about 3 KB more heap during a scan). 2026-12-26 · The fork now scans in 1 KiB windows with a 21-byte overlap. App and reader host code opened 95 matching EPUBs with comments up to 65,535 bytes. The earlier hardware observations apply only to that earlier port. Check the new loop on C3 before release. |
| U-FONT-1 | Bounded LRU advance cache with batched reads — 347c6ec8 | needs-port | 1,596 distinct syllables: 10,217 → 3 opens, 21,548 → 2 seeks, 21,616 → 419 reads, byte-identical sections (347c6ec8, `history/PROJECT_MEMORY-to-2026-10-13.md`) | `test/sd_font/SdCardFontAdvanceTest.cpp` | Re-port onto upstream `SdCardFont` without BoundedUI; stock EPUB with >768 distinct CJK codepoints; Latin no-regression |
| U-FONT-2 | Zero-width Default_Ignorable codepoints, emoji clusters drawn once (`lib/Utf8/Utf8.h:121,133`) — 77cec6ab, part of cd0f98c4 | needs-port | — (correctness) | `test/utf8_compose`, `test/gfx_host/GlyphFallbackTest.cpp` | Golden frames for ZWJ/VS16 strings; separate from the PocketSymbols fallback font |
| U-GFX-1 | Ink-row strip culling and `blitGlyph` — d4ae64bb | candidate | Host BW render 0.13 → 0.08 ms, gray strips 0.32 → 0.19 ms, frames identical (`docs/reader-perf.md`) | `GfxHostInkRows.*` in `test/gfx_host` | X4 turn-time A/B; pixel identity in four orientations; caller is fork `ReaderPageRenderer` |
| U-NET-1 | WebDAV GET streams the file (`WebDAVHandler.cpp:365-389`) — 1ed19672 | **dropped**: fixed upstream by #3410 | "only consumed one byte on X3" (commit comment) | none | Reproduce on a stock X4 build: `curl` GET over WebDAV, compare sha256. Upstream calls `client.write(file)` (upstream `WebDAVHandler.cpp:331`), which may bind to `write(uint8_t)` via `operator bool`. Use a ≤1 KiB stack buffer |
| U-NET-2 | `KOReaderSyncClient::errorString` handles `USER_EXISTS` | **dropped** 2026-12-23: the only caller (`KOReaderAuthActivity.cpp:50`) shows its own text for `USER_EXISTS`, so users never see "Unknown error" | — | none | One host assertion |
| U-NET-3 | `HttpDownloader::lastFailure()` stage/code/TLS/heap diagnostics and `OtaFailure` classifier — 1ed19672, c70cc220 | candidate | Verified on X3 2026-09-26 (`history/PROJECT_MEMORY-to-2026-10-13.md`) | `test/ota_failure` | Strip companion-app wording; stock OTA screen before/after |
| U-SYS-1 | Power-button interrupt latch (`HalGPIO::attachPowerButtonLatch`, `consumePowerHold`) — 6c065027 | candidate | — | none | Host test with fake GPIO/clock (bounce, held press, screenshot combo, X4Pro click window, 10 ms short-press threshold); device loop blocked 2 s still sleeps. Review debounce bypass and ISR IRAM safety first |
| U-SYS-2 | Crash reports for brownout/eFuse/glitch/watchdog, 4 rotated reports, RTC breadcrumb — 4ba46658 | candidate (R-6 fixed in fork) | Field task-watchdog report with breadcrumb (`history/PROJECT_MEMORY-to-2026-10-13.md`) | none | R-6 is fixed in the fork; extract with host tests for `isRebootFromCrash`, rotation, begin/clear order |
| U-SYS-3 | `getBaseSettingsList()` built once at boot | candidate | — | none | Heap and largest block during an upload plus settings GET |
| U-UI-1 | Home menu rect height `pageHeight - menuTop - hints` and fixed arrays instead of per-paint vectors (`HomeActivity.cpp:533`) — b3f28f98 | candidate | — | none | Split from the Pocket entry; frame diff |
| U-NET-4 | Release TIME_WAIT PCBs on the server (`src/pocket_daily/web/ServerTimeWait.*`) — 77953e61 | concept only | Eight status reads: 19,016 → 17,468 B without, 19,136–19,176 B with (`history/PROJECT_MEMORY-to-2026-10-13.md`) | `ServerTimeWaitTest` | Uses lwIP private headers; stock File Transfer polling heap trace |

Larger items that need an RFC with X3/X4 `readerPerf` data rather than a
direct PR:

- **Layout ahead/behind on the render task** (`ReaderLayoutAhead.*`; 0dcab16d,
  a38eca21, bc158e02). X3: unbuilt chapter up to 2,907 ms vs ~4 ms prebuilt;
  backward turns 7.8–9.6 s. Tests in `test/reader_layout`. Depends on
  `PocketDaily::ReaderPerf`, the AA yield and landing-cancel atomics, and
  overlaps upstream's background build and `idlePrewarm`.
- **Deferred progress save (1.5 s idle)** (0dcab16d, 41aea867). Save measured up
  to 419 ms per turn (`docs/reader-perf.md`). Restored by R-1 in the fork; device persistence/timing and stock extraction remain unverified.
- **XPointer numbering** (`text()[N]` counts non-whitespace runs only, as
  crengine does; 0bdea6f8, 07814f78). 430 golden positions resolve in the app.
  The reference is the app's reimplementation, so a PR needs a golden produced
  by real KOReader against upstream's resolver.

## R — fork regressions

| ID | Regression | Status (2026-10-01) | Test / proof |
|---|---|---|---|
| R-1 | Deferred progress save never ran: upstream's synchronous save in `renderBook()` updated `lastSaved*` before the fork's deferral compared against them | **Fixed**: synchronous block removed; idle `flushPendingProgress` and `onExit` write | `scripts/test_sync_routes.py` `test_page_turns_defer_the_progress_write` (fails on the old code). Device: turn pages, confirm `progress.bin` updates ~1.5 s after the last turn and on exit |
| R-2 | Line-break gap cache lost in the 1.6.5 merge | **Fixed** (U-EPUB-1 re-port). The re-port's `std::vector<int>` (PR #8) fragmented the heap on device (upstream review); replaced by a stack window with no allocation | Layout golden identical; allocation trace equals the pre-change baseline; −15 % host layout |
| R-3 | Long-press enum: Bilingual inserted at 3, shifting Dictionary/Reader Menu; stock files misread | **Fixed**: stock values 0–4 restored, Bilingual appended as 5; fork files without the `longPressMenuOrder` marker are remapped (`src/pocket_daily/SettingsMigration.h`); Reader Menu is listed on X3/X4 too because Bilingual follows it; home-key legacy table restored. Bilingual Toggle removed 2026-10-31 (stored 5 → Disabled); default is stock Disabled | `test/pocket_daily_settings` (stock, pre-fix fork, marked files) |
| R-4 | Wake-refresh inputs dropped; OK-held resume bypassed the boot-loop guard | **Fixed**: Home routes get `needsWakeRefresh`; reader resume (OK held, or waking from the book's Quick Resume page) uses stock's `readerActivityLoadCount` guard and `allowFastInitialReaderRefresh`; unused `rebootedFromPanic` removed | Device: Quick Resume sleep from a book, wake → same page; crash-loop book is not reopened |
| R-5 | Duplicate page-load retry counters | **Fixed**: upstream's `pageLoadRetryCount`/`MAX_PAGE_LOAD_RETRIES` only | Host build |
| R-6 | Crash report lost logs on brownout / no-marker watchdog | **Fixed**: `begin()` keeps diagnostics for every `isRebootFromCrash()` reset; message/stack cleared when no panic hook ran; retained strings terminated | Device only (reset reasons are not host-testable) |
| R-7 | Merge rolled back upstream's `drawHintLabel` wrap and screen-width button positions | **Fixed** (`6a9b8c8c`): themes rebuilt from `upstream/master`; two-line hint labels and panel-width button positions are upstream's again | `git diff upstream/master -- src/components` shows only the CJK font, `StatusBarTitle` and Home paging hunks. Device: hints on X3/X4, all four orientations |
| R-8 | Segmented inflate window no longer on the index path | Open | Confirm the X3 "Failed to index" case on hardware first |
| R-9 | Dead declarations and code | **Fixed**: `goToRecentBooks` removed, `renderBlankSleepScreen` defined again (stock Blank mode), `CssParser` identical to upstream; theme leftovers (`drawList`, `drawTabBar`, `drawKeyboardKey`, `TabInfo`, `MENUDBG`) removed with the theme restoration (`6a9b8c8c`) | `scripts/test_sync_routes.py` `test_stock_themes_carry_no_product_code` |
| R-10 | Two loop-stack macros | **Fixed** structurally (one `#if/#else`); 16 KB kept until `uxTaskGetStackHighWaterMark()` is measured on the companion, BLE and OTA paths | Build |

## Q — stock deviations

Decided 2026-10-01 (owner): Pocket Daily's first button reads **Home**; books
return to the shell that opened them; stock screens host no BLE window; UI
packs and live frame capture leave the firmware and the themes return to stock.

- **Developer USB bootstrap** (`main.cpp`, `ProductBoot`): `CMD:DEV_SYNC_STA`
  arms the verified existing saved-Wi-Fi return marker, then restarts. No new
  persistent preference or radio service; compiled out of release builds.
- **Actual X4 sleep trial** (`HalPowerManager`, `main.cpp`): developer-only
  timer return requires HAL-confirmed external USB power on X4; its ordinary
  battery-latch shutdown is preserved. The normal activity's Home/Brief frames
  and bounded PDLI inputs are saved before sleep; run/CRC-bound SD evidence is
  consumed only by the opted-in developer scenario. The forced Home cycle
  uses the saved book or shell return target across a developer restart.
  No production remote input
  path, second framebuffer or battery-only timer guarantee is added.
- **Serial log backpressure** (2026-10-18, working tree,
  `lib/Logging/Logging.cpp`): only write a complete diagnostic record when the
  serial TX buffer can admit it; a non-waiting atomic flag prevents competing
  logger writes from consuming the checked capacity. Skip serial output on
  congestion while retaining the RTC record. No driver/global SDK edits,
  allocation or timeout reduction. Generic robustness candidate, not an
  upstream submission; hardware evidence is in the sibling X4 acceptance doc.
- **Boot and wake routing** (`main.cpp`): CrossPoint is the Default Home on new installs.
  The `startupApp` setting also controls the explicit Go Home action.
  Back held opens CrossPoint Home once; OK held or waking from a book's Quick
  Resume page reopens the book with stock's boot-loop guard. Documented in
  `USER_GUIDE.md`.
- **Sleep screen** (`SleepActivity.cpp`): restored to stock for the default page
  (CrossPoint logo), Blank mode and the Home-with-open-book case (no forced
  cover). Default mode is Cover since 2026-11-01 (stock: Dark); in Cover mode a
  book without cover art shows its typeset title and author instead of the logo. Kept (product): the WAKE cue setting (`sleepWakeIndicator`) and the
  Pocket Daily Brief sleep frame.
- **Automatic reader font** (`SdCardFontSystem::ensureAutomaticReaderFontLoaded`):
  PocketSansWorld on the SD card replaces only the built-in reader fonts (and is
  used when chosen itself). **Done** 2026-10-31: a chosen SD family wins, as in
  stock, so Arabic, Thai or other faces from Manage Fonts take effect
  (`LibraryFontSystem.ChosenSdFamilyWinsOverAutomaticWorldFace`).
- **Network**: X3 manual File Transfer uses the `FILE_TRANSFER` profile (no
  WebDAV, UDP discovery or WebSocket upload); upload buffer 4 KiB → 1 KiB;
  KOSync TLS heap floor 55,000 B vs upstream 35,000 B; `HttpDownloader` drops
  upstream's `WifiPowerSaveGuard`; OPDS aborts past 128 entries or a 2 KiB field
  where upstream truncates. Open.
- **Stacks**: render task 8 → 12 KB (`ActivityManager.cpp:53`). Open (measure).
- **Themes**: **Done** 2026-10-01. UI packs (`ffe19edf`) and live frame
  capture (`ad38b5db`) are removed and the themes are rebuilt from
  `upstream/master` (`6a9b8c8c`). What remains in `src/components` (+184/−62
  against upstream): per-label `UiCjkFont::fontForText` (see H),
  `StatusBarTitle`, and minimal Home menu paging
  (`BaseTheme::drawMenuPageArrows`) so the Pocket Daily row cannot draw over
  the button hints. Pocket content cards and Articles rows are drawn outside
  the themes (`b5be8778`, `4485e457`).
- **Header input extraction** (2026-10-18, working tree): `BaseTheme` delegates
  header painting to generic `HeaderPainter` and can return the exact resolved
  inputs. No product include, device-frame cache or new theme setting lives in
  the component. The Pocket Sync presentation owns a maximum 192-byte receipt
  after display; the read-only PDLI endpoint uses it for matching generations.
  Stock/header host comparisons and receipt lifetime/fault tests cover the
  split. Reconcile upstream header behavior when merging; the product snapshot
  API is not an upstream candidate. Contract: `layout-inputs-v1.md`.
- **Home**: one Pocket Daily row with the stock `Recent` icon (Classic draws no
  menu icons, as in stock). Stock Home shows 4 rows (+OPDS); with ours, Classic
  fits 5 rows per page on X3/X4, so only an OPDS-configured Home pages (with
  page marks, on Classic and the Lyra themes).
  BLE windows were removed from Home, File Browser and Library.

## D — duplicates to delete

- OPDS field bounding (3d690840): upstream #2475 bounds fields and caps entries.
- `&apos;` entity, KOSync 2xx/204, strongest-AP join (#2655), MAC read (#2960),
  #2526, #2519, #3573, #3581, #3244: already upstream.
- `recent.bin` → JSON migration: upstream removed the binary file (#2464).
- `make_shared` pages (aef25c29): upstream reserves `unique_ptr` elements;
  `Page.cpp` now reserves twice.
- 192-word chunking (51191628): moot with upstream's WordStore;
  `LONG_BLOCK_WORDS`/`WORD_CAPACITY_STEP_LIMIT` are dead.
- ~~`UiCjkFont::fontForText` in themes~~: not a duplicate on X3/X4.
  Upstream's per-string UI fallback (`setupUiFallbacks`/`resolveTextFontId`)
  returns early without PSRAM (`SdCardFontSystem.cpp`), so Korean labels need
  `UiCjkFont`. Reclassified H 2026-10-01.

## H — device and fork patches (kept, never sent upstream)

- Section cache v136, 0xFF partial sentinel, 7/12-byte progress record
  (`lib/Epub/AGENTS.md`, `ReaderProgressCodec.h`); TXT cache v4.
- 12 KB build-suspend floor, X3 76-row render strips, ReaderPerf stages.
- BoundedUI font mode, kerning/ligature lookup hooks, page glyph pinning
  (93017b70, 4dbf8a72), `StatusBarTitle`.
- `UiCjkFont::fontForText` at theme text sites: upstream's
  `SdCardFontSystem::setupUiFallbacks` returns early when there is no PSRAM,
  so without it Korean menu, hint and title labels have no glyphs on X3/X4.
- Verified ESP-IDF TLS only (wolfSSL/SecureNet removed to fit the 6,553,600 B
  OTA slot), static 4 KiB flasher staging buffer, 8 s LAN timeout and 1 KiB RX
  buffer, SD font release before Wi-Fi.
- OTA channel `puritysb/pocket-daily-firmware`, `firmware.bin`, `pocket-v` tags.
- `sdUpdaterAlignmentCompat` shim, X3/X4-only `platformio.ini`, CI changes.

## P — product additions

Documented by their own contracts; the seam mechanics are in `docs/SEAM.md`.

| Feature | Contract | Inherited-file hooks |
|---|---|---|
| Pocket Daily shell, Articles, daily word | `docs/product-architecture.md`, `docs/articles-v1.md` | Home entry, `ActivityManager::goToPocketDaily/goToArticles`, boot routing |
| BLE Nearby Sync and Reading Sync windows | `docs/nearby-sync-v1.md`, `docs/reading-sync-ble-v1.md` | `main.cpp` sleep/wake, `ActivityManager` window arm/close, `allowsExchangeWindow()` |
| Reading-progress offer, exact positions | `docs/reading-progress-v1.md` | `EpubReaderActivity` offer and exit record |
| Companion reader-font management | `docs/reader-fonts-v1.md` | Stock font/settings handlers registered in the companion profile |
| Companion web routes, port-82 upload, private AP | `docs/webserver-endpoints.md`, `docs/transfer-control-v1.md`, `docs/SEAM.md` | Web server hooks E1–E5 |
| Live Studio (WebSocket status/prefs push; UI packs and frame capture removed 2026-10-01) | `docs/live-studio-v1.md` | `wireLiveStudioHost()` thunks in `CrossPointWebServer.cpp`; no theme or render-task hooks |
| Glance, profile, content cards | `docs/pocket-glance-v1.md`, `docs/pocket-profile-v1.md`, `docs/content-*.md` | Sync activity presentation thunks; its loop yields transfer feedback to queued navigation as well as deferred preparation (2026-10-18) |
| Staged firmware offer, dev remote flash | `docs/dev-update-return.md` | `main.cpp` boot, `SdFirmwareUpdateActivity` |
| Daily Brief sleep frame, WAKE cue | `docs/nearby-sync-v1.md` | `Activity::paintSleepFrame`, `SleepActivity` |

## Maintenance rules

- A change to an inherited file lands with a row here in the same commit.
- A U change is its own commit with no product hunks, so it can be
  re-ported onto current `upstream/develop` for a PR (`master` is the stable integration line).
- When upstream accepts a U change, the next sync takes upstream's version and
  the row moves to "merged upstream" with the PR number.
- Each upstream sync re-runs the reproduction commands at the top and updates
  the baseline line.

- 2026-10-17: `GfxRenderer` scales the automatic PocketSansWorld reading face
  from its installed bitmap size, including measurement/kerning/line metrics
  and grayscale/rotated/clipped raster writes. One scale-specific reader alias
  shares the existing font/glyph cache; native UI/card IDs remain unscaled.
  Section v135 invalidates old single-size layouts. Physical X4 typography
  acceptance is required; a saved preference alone is not rendering evidence.
