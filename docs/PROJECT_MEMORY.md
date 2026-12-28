# Pocket Daily Firmware Project Memory

2026-12-28. On [EPUB replacement](file-formats.md#sourcebin), keep the reader path and hide old text, progress and cover art before first open. Home and Sync inspect the existing identity record without deleting the cache. Legacy entries have no reliable identity.

2026-12-28. With `homeCoverFits: 1`, the [layout preview](layout-inputs-v1.md) reads the same cached size as ordinary Home. Render the saved profile to determine the box and match the panel descriptor and both CRCs. Keep Sync masks and sleep covers separate. The X4 starter run covers 14 groups and 42 cards, including the Japanese and Chinese everyday groups.

2026-12-27. Keep the complete 1–160 byte version token across scanner chunks and the companion validator. The [font settings route](reader-fonts-v1.md#routes-companion-profile) validates both indices before saving. Settings serialization walks the shared board filter without duplicating the menu. X3 `wd84e3c31` aborted in `getSettingsList` during `CrossPointSettings::toJson` (local `build/reader-app-20261227/X3-fault-pre4.decoded`). Check [explicit diagnostics](nearby-sync-v1.md#crash-diagnostics) even when Sync advertises no report.

2026-12-15. [Fitted covers](file-formats.md#fitted-covers) use independent panel and slot BMPs built from the source. Sync losslessly repacks legacy grayscale rows on SD before Wi-Fi starts and caches up to four final-size dithered masks per book and panel. [Presentation receipts](pocket-screen-present-v1.md) report the last cover’s file sizes and mask reuse. With `syncCoverMasks: 1`, the [layout preview](layout-inputs-v1.md) can read the same masks. Migrate on use and keep old thumbnails for fallback. Do not clear the book cache to update covers.

2026-12-15. [Reading tools](reader-tools-v1.md) extends private Sync to EPUB time logs, StarDict installation and passage questions. All seven models and the companion edit [Home widgets](pocket-profile-v1.md#home-widgets) through one profile. Two independent photo files survive a template reset. C3 uses shared RISC-V prologues to fit the unchanged OTA slot. Hardware acceptance pending.

2026-12-13. [Script fonts](reader-fonts-v1.md#script-fonts) use CrossPoint develop e204e686 OtShaper for Indic SD bitmaps, existing MiniBidi for Arabic and Thai mark placement. `scriptFonts: 1` gates app delivery. Section v141 reflowed old pages.

2026-12-13. Follow EPUB spine progression before script and language for touch page turns. Fork metadata cache v128 rebuilds older entries. See [multilingual checks](reader-fonts-v1.md#multilingual-checks).

[Korean EPUB defaults](reader-fonts-v1.md#reader-behavior) use an offline starter, size-specific SD fonts and language-based alignment. Keep [SD family names](../lib/EpdFont/scripts/sd-fonts.yaml) unique. Use the pinned regional fallbacks for sparse CJK coverage to stay within the reader’s 4,096 intervals per style. Preserve the font notices when rebuilding.

The 2026-12-12 [enrolled validation workflow](developer-pipeline.md#enrolled-reader-validation) is local only. Never distribute images containing enrollment data.

2026-12-12: Live and Sync Home share rendered book touch areas. The Sync
handoff uses a one-shot key on software restart. See the
[screen contract](pocket-screen-present-v1.md). Host tests and touch
simulators passed locally. Physical touch remains unverified.

Current source/release records override dated observations. Older device/release
baselines: `docs/history/PROJECT_MEMORY-before-rich-home-20261113.md`.
The November 19 production-device observations are recorded under Versions
and releases below. For earlier theme trials and integration results see the
[sibling app archive](../../pocket-daily/docs/history/HANDOFF-integration-and-themes-20261114.md).
Retain the original fixture evidence in `build/themes-20261113/public` and
`build/themes-clock-fix-20261113`. The tracked `scripts/storage_sdk.patch`
reproduces SDK changes. Inspect a dirty submodule before attributing its diff
to that patch. `scripts/a4_display_sdk.patch` (2026-12-23)
only adds the A4 refresh result read by the `/api/status` `panel` fields. On
panels that combine the base with the gray planes (A4), the EPUB renderer must
defer the base (`displayGrayscaleBase`) and mark book pages
(`setReaderRefresh`). Optical results on a physical A4 are not yet verified.

## Repositories and collaboration

- Firmware: this repository (`puritysb/pocket-daily-firmware`). App: sibling
  `pocket-daily` next to this clone (`puritysb/pocket-daily`). Resolve the
  sibling relative to this checkout; absolute `~/github/` paths are stale.
- Firmware owns device behavior/storage/memory/flashing; the app owns its client.
  Change and verify contracts on both sides together; record paired commits.
- `origin/main` is the product branch. Merge published CrossPoint release tags
  from master or develop after verifying the published tag. The [fork-sync procedure](../.claude/skills/fork-sync/SKILL.md)
  covers urgent backports and reconciliation at the next release.
- Agents share `AGENTS.md` and this memory. Scoped guides/skills are indexed
  there. Keep the shared root guide as the project instruction source.
- Upstream sync hazard (#3058, 2026-08-15): upstream made `AGENTS.md` real,
  `CLAUDE.md` a symlink, and moved skills to `.skills/`. On merge keep the fork's
  `AGENTS.md`, port rule changes into it or `docs/embedded-reference.md`, keep
  `CLAUDE.md` deleted and skills under `.claude/skills/`.
- The old combined `crosspoint-agentdeck` repository mixed firmware, AgentDeck
  and app memories; promote only verified firmware-relevant facts from it.

## Upstream base and fork delta

- 2026-12-23. Base (merged into `main` with the reader tools): CrossPoint
  2.1.0 `67cd59b8` (published stable tag on `upstream/develop`), FreeInk SDK
  `f588436f` (`scripts/storage_sdk.patch` context refreshed for `StartupError`).
  Keeps fork reader engine, settings, and web server; adopts 2.1.0 HAL/power-click
  disambiguation, `displayWindow`, `PluginDrainBudget` (live STA only), OPDS/library/
  theme/dictionary/XTC/cover fixes, and PR #4609 compact built-in font tables
  (`share_builtin_tables.py`, saving ~331 KB C3 flash; `default` 6,267,495 B,
  `gh_release` 6,188,739 B). Excludes `src/sync/*` (wolfSSL + Wi-Fi on sleep),
  `src/vocabulary/*`, `BookFontSystem`, and out-of-scope boards (`onepage`,
  `ws397`). Reconciled WebDAV backport #4263. `docs/upstream-integration-2.1.0.md`.
  Hardware acceptance pending on X3/X4.
  Dropped 2.1.0 fixes were ported later in fork-owned files (section cache v144,
  PR list in that document). The CrossPoint gate only checks that a reason exists,
  so write the PR numbers into `scripts/crosspoint.json`, not a general reason.
- Previous base (merged 2026-11-06, PRs #29/#31/#32): CrossPoint 2.0.0 `42d58daa`, FreeInk SDK `5e94fe74`. Established the fork engine/settings/web boundary, default-off `pluginsEnabled` migration, origin-bound OPDS 2.0,
  no wolfSSL/LCP, bold-italic fallback to bold (owner-confirmed 2026-11-06), and plugin distribution layers A/B/C (`distribution/crosspoint-plugin/`). `docs/upstream-integration-2.0.0.md`. [CrossPoint port checks](crosspoint-compatibility.md)
  now pin 2.1.0; `scripts/check_crosspoint.py` passes with 366/429 markers and
  0 findings. All seven native simulators compiled without warnings on 2026-12-26.
- Previous base: CrossPoint 1.6.5 (`93e98bb7`) on `main` at `ee188fe7` (PR #4);
  `docs/upstream-integration-1.6.5.md`. The 2026-10-28 develop audit and reader
  A/B pilots are archived in `docs/history/PROJECT_MEMORY-before-2.0.0-2026-11-06.md`.
- `docs/SEAM.md` is the source of truth for the Pocket/inherited boundary: hook inventory, exceptions, carried-patch register, include rules and the mirror obligations (status base fields, silent-reboot magic `0xC1EAB007`,
  reboot-target numbering, hidden-file rule, radio watch). Register any new Pocket touchpoint in an inherited file in the same change.
- `docs/fork-delta-register.md` classifies every modified inherited file
  (upstream candidate, device patch, product hook, duplicate, regression). A
  candidate is not submission-ready because code or a benchmark exists here.
- Upstream PR rules live in the `fork-sync` skill. Lessons from #3813/#3814 (2026-10-01): never argue heap safety without an allocation measurement, state "not verified on hardware" when true, and keep the AI-usage line
  accurate. #3813 merged; we closed #3814 on 2026-10-30 because `develop` rewrote the gap rules. U-EPUB-7 is next but its patch
  needs rework. U-ZIP-1 overlaps upstream #2614. The [register](fork-delta-register.md) distinguishes the local comment scan from that proposal.
- A book returns to the shell that opened it. CrossPoint Home, Library and File Browser host no BLE window. The CrossPoint launcher retains its Pocket Daily entry. [Model defaults](pocket-profile-v1.md#reading-interfaces-and-explicit-views-2026-11-13)
  apply only without a stored profile (2026-12-15). Display owns the Home clock style and header time. Empty photo slots draw a cat. Sleep defaults to a full-panel book cover. Library includes EPUBs under `/Articles`.
- 2026-12-13. The EPUB touch toolbar offers Go Home and Library above the scrubber. The list menu also offers both. Sticky retains its upward swipe from the bottom edge. A tap on a page with multiple links to open
  an unanchored chapter listed in the TOC saves the destination on exit. Explicit footnote navigation still saves the origin.
- 2026-12-12. Library defaults to a single centered cover. The reader and companion share the persisted `libraryView` preference (0 single, 1 list). Search uses a list. Back on button readers focuses Sort. Confirm cycles
  Recent, Title and Author there. On touch, tap the current order to cycle, a side cover to browse or the center to read. See [preferences](nearby-sync-v1.md).
- 2026-12-13. Short power press defaults to Sleep on X3/X4, Classic, Pro,
  Sticky and both A4s. Legacy Ignore is indistinguishable from the old default.
  Migrate it once, disabling the Pro light double-click delay in that case.
  The clickSleepDefaults marker preserves subsequent overrides.
- A4 and Lite WAKE centers moved to x=416, flush with y=0. X3 retains x=458
  and X4 y=168 in portrait pixels. Verify on hardware. Host previews use classic keys and touch revision to distinguish
  other 480×800 boards from X4.
- 2026-11-22: `homeInterfaces: 5` selects shared left-aligned template
  headers for Home and Pocket Daily sleep frames. Revision 6 adds solid weather
  icons and adaptive forecasts. Earlier revisions keep
  their original connected preview path. See `docs/pocket-profile-v1.md`.
- Owner decision 2026-12-12: Pocket Daily is the default Home after setup. Saved `startupApp` still selects cold boot and explicit Go Home. More opens settings, files, CrossPoint and any other configured sections.
  Touch Home uses revision 10, physical keys use revision 7. Both advertise homeNavigation 1. Back held during boot remains available. The 2026-10-31 Long-press Menu default remains Disabled. Saved
  settings keep their values. The bilingual view mode was removed the same day: translated books ship as one standard EPUB per language.
- Removed features (do not resurrect without a product decision): AgentDeck
  daemon and its settings/OTA paths (2026-09-25), games (2026-09-24), UI packs,
  live frame capture and saved screen preview (2026-10-01). The WebSocket
  status/prefs push and `liveStudio.mode`/`wsPort` remain.

## Versions and releases

- The first public release was 1.0.0. Firmware uses lineage 2. The retired
  `1.0.0-beta.*` versions belong to lineage 1. See
  [product versioning](product-versioning.md) for tag and version rules.
- On 2026-12-26 the latest stable release was [1.3.0](https://github.com/puritysb/pocket-daily-firmware/releases/tag/pocket-v1.3.0) for X3 and original X4.
  The three S3 development attachments were removed from 1.7.0-beta.1.
  Build future betas with `scripts/build_beta.py` and verify all five embedded versions before publishing. The [app](product-versioning.md#companion-update-checks) verifies the official tag, board and digest, rechecks the running version before upload and requires an ID, model and version match to confirm installation.
- 2026-12-10: the seven-reader release targets 1.7.0 on the app and
  firmware. The 1.4.0 candidate remains a hardware evidence baseline. Stable
  publication of 1.7.0 requires new CI images and exact-image acceptance.
- GitHub releases are the production OTA source. X3 and original X4 use `firmware.bin`. Classic, Pro and Sticky have [board-specific CI assets](release-checklist.md#x4-classic-x4-pro-and-reterminal-sticky-release-preparation)
  that require their own signed-off digest in the stable tag. A4 Frontlight and Lite share [one CI asset](release-checklist.md#eegoread-a4-release-preparation) and need physical sign-off on both variants for the same digest. X4 Pro
  CI run 47869826210 passed Wi-Fi staging and owner-confirmed installation. Its Home input and clock failed owner checks. A corrected local revision 8 image passed touch Exit, Sync re-entry and clock retention. The local
  frontlight build also passed lamp recovery in both Sync transitions and verified left-hold CrossPoint and right-hold Sync. Stable release also requires exact-artifact X3/X4 sign-off in `docs/release-checklist.md`. `firmware/LATEST_BUILD.txt` names the locally
  staged (ignored) artifact; take artifact identity from it.
- Dev images report `<version>-dev-<branch>-<sha>[-<env>]-w<fingerprint>`.
  Build after committing so the version matches the commit; verify an install
  by exact version on the same device identity.
- App Store timing is independent, but Nearby Sync v1 must be frozen and
  compatible before either side is presented as production-ready.

## Hardware constraints

- On 2026-11-21, X3 restored offline wake time from its external RTC after the Wi-Fi join code repaired an invalid clock. X4's reported two-minute offset did not recur in the short or 35-minute sleep trial. On 2026-11-22 a
  battery-only X4 woke with a power-on reset and zero system time, then restored its saved time. Home omitted roughly 42 minutes asleep. See the [wake-clock hardware results](release-checklist.md#x3-and-x4-wake-clock-hardware-results--2026-11-21).

- X3 and X4 are no-PSRAM ESP32-C3 readers. X3 panel 528x792. Host builds and
  tests never satisfy hardware sign-off.
- X3 GPIO13 is SD power in `BoardConfig`; on X4 it is the battery latch. Do not
  generalize the HAL comment into a claim that the X3 CPU loses power.
- X3 STA has no mDNS: find it by probing `/api/status` through the enrolled-reader discovery flow.
- Private AP (softAP + DHCP) costs ~53 KB and is weak-signal sensitive; every
  crash/disconnect in the 2026-09 transport work occurred on it. STA (Same
  Wi-Fi) is the primary path (100-240 KB/s historically); AP is a fallback.
- X3 cannot run its own HTTPS update check: TLS needs ~45 KiB with symmetric
  16 KiB records (`MBEDTLS_ERR_SSL_ALLOC_FAILED` at ~31 KiB free). Fix would need
  `custom_sdkconfig` for the framework; deferred. The app's Update reader is the
  primary route; the reader shows the memory reason and the app hint.
- Installed Arduino libs already disable Wi-Fi TX/RX IRAM optimization; do not
  credit SDK tuning with blanket heap gains. The extra 8 KiB main stack has a
  documented overflow rationale; do not shrink it blindly.

## Memory gates

- `docs/nearby-sync-v1.md` defines the mandatory runtime heap and
  responsiveness gates for both models. Do not lower an unmeasured safety budget
  to make something work; investigate resource lifetime first.
- Dedicated Sync profiles COMPANION (Same Wi-Fi) and POCKET_SYNC (BLE/private
  AP) are poll-only: no listener startup, optional SD diagnostics skipped.
  Content presentation requires 16 KiB free and a 4 KiB largest block.
- Sync purges this server's TIME_WAIT PCBs on ports 80/82 (`ServerTimeWait.*`);
  without it repeated status reads leaked ~256 B each for 120 s
  (`docs/sync-route-memory.md`). Dedicated Sync dispatches exact method/path
  pairs through one fallback instead of per-route Arduino handlers.
- BLE windows: 96/40 KiB start, 24/8 KiB ready/admission, 20/4 KiB running
  (free/largest block). Automatic admission may release rebuildable font caches
  under the render lock and re-sample; thresholds unchanged.
- Reader build: `BUILD_MIN_FREE_BLOCK` 12 KB suspends a section build to a
  partial; layout allocations are `new (std::nothrow)` and OOM abandons the
  build rather than committing a truncated cache. Word chunks are 192 words.
- `/api/status` `diagnosticsAffordable` hides preview/crash availability below
  10 KB free; those handlers answer 503 there.

## App–reader contracts (all v1 unless noted)

- Connected inputs: `docs/layout-inputs-v1.md`, capability1/2, PDLI≤8KiB with CRC/UTF-8 validation and same-reader active cards. Schema2 adds bounded current book cover chunks and asleep/WAKE labels for actual Home/Brief; schema1 keeps
  Sync placeholder/footer. Paint-time header receipt≤192B, no persistent scene or framebuffer. Actual UI uses canonical World12 Cached/fallback independently of the reading font; cards/legacy Sync use BoundedUI. Native ABI1 additive.
- BoundedUI font reads retain two HAL handles and a 2 KiB metadata cache while
  loaded (total owned read state ≤2,816 B, excluding HAL internals). Bitmaps
  bypass it; I/O faults latch invalid state. Cached mode is unchanged.
  `docs/bounded-ui-fonts.md` owns measurements and limits.
- Nearby Sync and preferences: `docs/nearby-sync-v1.md`. Preferences GET/POST validate the whole body and roll back every field on a failed save; absent keys mean unsupported and the app sends only keys GET reported. Fields include
  `sideButtonLayout` (0..2), `frontButtonFollowOrientation`, `sleepWakeIndicator`, orientation 0..3, line spacing 0..3, margins 5..40.
- Status: `/api/status` carries `deviceID` matching BLE, lineage/base, optional
  `totalHeap`, capability flags below, `readerPerf` and `lastBuildError`
  (`docs/reader-perf.md`, `docs/build-failure-log.md`).
- Upload stream `POCKET-PUT/1` on port 82: 4 KiB on C3 and up to 32 KiB on S3 when advertised, with ACK
  per SD-accepted block, `Resume: 1` → `RESUME <n>`; resume state is RAM-only.
  `publicationReceipt:1` is a bounded latest-only SD receipt with idempotent
  commit; a missing receipt stays unknown. Not general SD atomicity.
- `transferControl:1` (`docs/transfer-control-v1.md`), `readerFiles:4` (Nov9 ordinary-file moves/deletion, protected paths retained; `docs/reader-files.md`), `readingProgress:1` (`docs/reading-progress-v1.md`,
  app `docs/READING_PROGRESS.md`), BLE reading sync READ1 (`docs/reading-sync-ble-v1.md`), `pocketProfile:1` (`docs/pocket-profile-v1.md`), `pocketGlance:1` (`docs/pocket-glance-v1.md`), screen presentation (`docs/pocket-screen-present-v1.md`), articles
  (`docs/articles-v1.md`), live status push (`docs/live-studio-v1.md`).
- Reading lists advertise `offerVersion:2`; optional `readerSeq` binds an offer
  to the observed record. PDRO writes v2 and reads v1/v2; PDRP is v1.
- Positions are crengine-style XPointers. Section page records carry the text offset of their first character, so exits record exact positions and accepted offers map back exactly. Shared fixture
  `test/reading_progress/fixtures/firmware-xpointers.json` must resolve to the same text in the app's `testFirmwareXPointersResolveToTheSameText`.
- App content cards: PDCM manifest, PDCT cards (v2 adds ImageFirst/SideBySide),
  canonical PBM images, prepare/state/activate/read endpoints
  (`docs/content-*.md`, `docs/content-card-layout-v2.md`). Published revisions
  are immutable; activation uses two CRC/generation slots.
- Host renderer: `host/` builds `PocketUIHost` (C ABI) and an Apple XCFramework with provenance JSON; the app imports it under the approved binary exception (app `docs/HOST_RENDERER.md`). Re-import after renderer changes. Classic key
  placement is independent of geometry and revision. Home, recent books and sleep share a signed progress range of −1 (unknown) through 100. Run the app's `scripts/verify_simulated_readers.py` against `scripts/simulator/build.py`.
  The simulator mirrors A4's 40px lower corner radius and 6px status offset. The wake separator ends at width minus one. Both were caught by lifecycle checks. Simulators pack the built-in fonts like reader images and report the mapped
  upload port. Their build checks directory cleanup, read/write errors and concurrent serial events used by WAIT. Hardware USB logging stays nonblocking.
  S3 simulators and devices share the PSRAM and CFF flags. Each S3 simulator build uses its own FreeInkFont archive to render an OpenDyslexic CFF glyph. X3 and X4 retain the bitmap-only path.
  The [multilingual gallery](reader-fonts-v1.md) uses independent font clones where available. Use `--keep-bmp` for raw copies of verified PNGs.
- Developer-update return: the origin marker routes a reboot back to Sync or the
  matching chooser (`docs/dev-update-return.md`).

## BLE standby and app wake (developer `ble_standby` env)

- 2026-11-03: default-OFF Home app connection passed Mac/X3/X4. Resumable panel restoration, release-before-repaint and bounded actual-style SD title warming fixed the regression; X4 physical Back7172→1910ms (owner1–2s). On that date developer
  wdd553a3b ran on both: automatic Home X3 1006/X4 1071ms, original state and staging restored. Owner reports strong overall improvement; per-menu results remain unspecified. Keep phase-specific memory gates/shaping/pinned ownership.
  Lessons/evidence: `docs/menu-navigation-audit.md` (Lessons learned) and `build/home-connect-20261102/`. No extra wall-clock/battery claim.

- `scripts/pio_ble_standby.sh` builds env `ble_standby` (extends `default`, adds PM/tickless/BT modem sleep in an isolated SDK copy). It is SDK automatic light
  sleep. `default`/`gh_release` keep bounded BLE windows before terminal sleep. The 2026-11-02 opt-in extension admits original C3 X3/X4 via HAL; w02b1fbaf passed Mac/X3 and Mac/X4 bonded BLE→Same Wi-Fi plus settings restoration;
  short light-sleep samples only, no energy/overnight claim. Review: `docs/ble-standby-review.md`.
- 2026-11-21 Home BLE policy: default on for new preferences, idle Home only for production app connection. Auto-sleep ends Home BLE. Never sleep caps it at 30 minutes per local input period. A visible Home clock refreshes
  once per minute without extending the deadline. Terminal BLE standby remains an experimental build path. Battery impact needs measurement.
- In the terminal standby experiment, after the sleep frame is saved and the framebuffer released, a bonded X3 advertises `WAKE1` and accepts authenticated `START_WIFI <id>`, then restarts
  once into saved Wi-Fi. Buttons route to reading. Falls back to deep sleep for disabled sync, no bond, failed memory admission or low battery (>5% with confirmed charging, otherwise >10%); exit reason `low-battery` is distinct.
- App Connect checks LAN first, requests BLE wake only when needed, validates
  identity on LAN, and suspends periodic BLE/LAN exchange during idle tests.
- Fresh X3 without settings offers authenticated BLE setup once, with Read offline and a five-minute idle exit. First boot after stock CrossPoint (settings file without fork markers) opens Sync once on X3/X4: saved Wi-Fi
  joins, the app reconnects; Read offline or 5 min idle returns to reading. `lineHeight`/`NotoSerif` carry over. X4 stock 2.0 passed 2026-11-06 (`docs/stock-crosspoint-migration-test.md`); X3 not run. Never recommend Pocket Daily via CrossPoint's
  unlocker on locked units (see app `docs/READER_FIRST_USE.md`).
- Wake cue replaces the old refresh with no animation dwell; an active panel
  waveform cannot be cancelled; input during BUSY is not established.

## Reader engine facts

- 2026-12-26 · [Download catalog](reader-fonts-v1.md#download-catalog) checks representative glyph bitmaps in every size and style. NotoSansExtended advertises Latin, Greek and Cyrillic only. The app also filters the three obsolete tags on older manifests.

- Section cache v140 (`lib/Epub/Epub/Section.cpp`; 2026-12-13, bound justified Hangul spacing and keep the footer independent of reader scale); cache formats, version
  bytes and invalidation rules are in `lib/Epub/AGENTS.md`. Partials carry a
  format tag.
- `ReaderLayoutAhead` yields to input. EPUB manual turns keep up to eight pending
  directions in tap order across renders. Page changes hold the render lock (2026-11-21).
- On X3, chapter extraction below 32 KiB can use the full destination as the
  DEFLATE dictionary. On 2026-11-21 two fresh device walks crossed the 15,543-byte
  chapter that had failed at window initialization.
- The EPUB footer keeps the reader font resident while incremental layout runs.
  Forward turns at a partial chapter boundary carry into the next chapter if
  layout finds EOF. On 2026-11-21 X3 build `w3ea7480f` completed two cold
  115-page walks of the unchanged Korean EPUB (previously stalled at 35).
  Both reached spine 8, page 5, with identical final body pixels
  (`build/x3-whole115/{one,two}/original/report.json`). On X4 the same binary and
  EPUB completed both 115-page walks at 14 pt, reaching spine 7, page 9 with
  identical final body pixels (`build/x4-whole115/{first,second}/original/report.json`).
- The advance cache batches reads and pins page glyphs while drawing. For a
  selected SD reader face, missing CJK glyphs try PocketSansWorld first.
  As of 2026-11-21 World retries with bounded SD reads if cached loading fails.
  An unavailable World face can be reopened on the next EPUB render.
- Directory iteration must check the still-open parent's error state at EOF
  (SdFat clears the child); fixed 2026-10-09 with host regressions.
- OPDS streams ≤1 MiB to a temp file then parses with bounded fields/entries.

## Developer pipeline, flashing and recovery

- `scripts/dev_pipeline.py` (`docs/developer-pipeline.md`) enrolls one Same-Wi-Fi developer reader in ignored local config, runs gates (`--checks` = full host suite, every Python test, strict analysis, builds), freezes the candidate,
  optionally installs with `--flash`, and drives the sibling app's real Debug model through shared opt-in XCTest scenarios. Evidence stays in ignored `build/dev-pipeline-runs/<run>/report.json`. Pass `--app` explicitly.
- Stale addresses are recovered through the app's normal discovery with an
  enrolled-identity gate. Close normal companion instances before a run.
- Use `--flash` for a developer installation authorized in the active task. Developer routes (`dev/flash`, `dev/ble-cycle`, `dev/network-fault`, capture, reset) exist only with `ENABLE_DEV_REMOTE_FLASH`/dev flags; `gh_release`
  strings must contain none of them. Shipping installation always needs the reader's Confirm; staging is not installation.
- Developer reset archives settings, Wi-Fi and bonds and preserves book bytes;
  it is excluded from shipping builds and requires identity plus
  acknowledgement. Archives exist; do not reset blindly.
- Owner preferences: minimize SD card swaps, no speculative connection-mode or
  radio churn, keep the shared-network setup, no blind repeated uploads. If the
  reader goes offline, read its screen first (network menu = Wi-Fi abandon,
  Pocket shell = reboot, dark = power).
- Manual path: `./scripts/pio.sh run -e default` stages `firmware/update.bin`;
  `python3 scripts/pocket_put.py firmware/update.bin --target update.bin --host
  <ip>` with `--dev-flash` for developer images. `platformio.local.ini` is
  machine-local.

## Open limitations

- Not established: physical buttons beyond these suites, iPhone flows, measured current draw, overnight or battery-only standby, long-term leak absence, optical panel quality, input during the panel waveform,
  image-rich EPUBs, BLE-only exchange outside developer standby (book close, wake, pre-sleep windows), remote-frame playback.
- Unexplained: the historical app download timeout and the historical RF
  advertising delay; router reboot/DHCP changes are untested.
- Storage: aggregate SD quota, free-space admission/reservation and durable
  orphan/staging cleanup remain open (`docs/content-storage-admission.md`).
  Full-FAT free-cluster scans are unbounded; never put one on a radio path.
- Reader HTTPS OTA on X3 is memory-blocked (see Hardware constraints).

## Toolchain and host notes

- CI checks compiler warnings in both host and firmware builds. Run `scripts/ci_local.sh` with clang-format 21.1.8 and native cppcheck 2.11 (`build/native-cppcheck/cppcheck`, upstream `f156b1ec`). The adapter in
  `scripts/check_firmware.py` rejects missing include paths or board defines. A frontlight-free Home menu omits the light action without renumbering saved actions. Both starter fonts check Adler-32 over the full uncompressed stream.
- 2026-12-26 · The app and firmware accept up to 65,535 comment bytes in a single-disk EPUB ZIP. The reader scans backward in 1 KiB windows with 21 bytes of overlap. ZIP lookups, batch size queries and enumeration share bounded header reads.
  Page cache checks short reads and writes. The layouts remain book 128 and section 144.
- macOS Local Network privacy can block Python while curl works. A failed Python scan alone cannot establish reader absence.

Follow AGENTS for memory maintenance; working-tree evidence is not a committed baseline.
