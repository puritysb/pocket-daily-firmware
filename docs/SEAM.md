# The Pocket Seam

This document defines the boundary between inherited upstream code
(crosspoint-reader) and the Pocket Daily product stack, so that routine
`git merge upstream/main` stays mechanical. Every Pocket modification to an
inherited file is either a **hook** (≤10 lines at its call site), a
**registered exception** (E1–E5 below), or a **carried patch** (product
behavior in an inherited file, listed in the register). Everything else lives
under `src/pocket_daily/`.

Ownership background: `docs/product-architecture.md`. Operational context:
`docs/PROJECT_MEMORY.md`.

## Why this shape

The fork's merge-base with upstream is `2754a5ff`. Before the seam sprint the
product stack was inlined into the inherited files — `CrossPointWebServer.cpp`
alone carried +1,696 Pocket lines — so every upstream merge re-litigated the
same large conflicts. The sprint (S1–S8) moved the product stack into modules
and reduced the inherited-file footprint to the hooks below. Upstream has no
paths under `src/pocket_daily/`, so module files themselves never conflict;
conflicts can only land at hook sites and carried patches.

The CrossPoint 2.0.0 merge (2026-11-06) kept the fork's `CrossPointWebServer`,
`WebDAVHandler`, settings and reader engine whole instead of re-hooking them
into upstream's rewrites; the only new inherited touchpoints are the plugin
identity fields marshalled in `statusInputs()` (E2), the plugin
event refresh/drain calls (web server activity, settings save, sleep path) and
the `pluginsEnabled` gate. See `docs/upstream-integration-2.0.0.md`.

## Module inventory (`src/pocket_daily/web/`, `src/pocket_daily/boot/`)

| Module | Owns |
|---|---|
| `web/Profile.h` | `Profile` enum (FULL / POCKET_SYNC / POCKET_NEARBY_SYNC gating) |
| `web/UploadStreamServer.{h,cpp}` | port-82 upload data plane, `StagedUpload` ledger, `publishHttpStaged()` |
| `web/PocketStatus.{h,cpp}` | `/api/status` JSON builder + `diagnosticsAffordable()` |
| `web/LiveStudioService.{h,cpp}` | WS status/prefs push listener, subscriptions, transfer focus |
| `web/PocketEndpoints.{h,cpp}` | every `/api/pocket/v1/*` route (registration + handlers) |
| `web/Host.h` / `RouteDeps` | plain-function-pointer host reach-in bundles |
| `web/PrivateApPolicy.{h,cpp}` | private-AP credentials, heap start gates, profile select, watchdog, `apBootLog` |
| `web/StaRadioWatch.{h,cpp}` | passive STA association tracking (`StaAction`) |
| `web/RadioHealthPolicy.h` | association grace/repaint policy (host-testable, header-only) |
| `boot/ProductBoot.{h,cpp}` | JP font install, silent restarts, NetHealth boot, Pocket profile load, dev-boot return |

Older Pocket modules (`nearby_sync/`, `upload_stream_protocol.*`,
`direct_session.h`, `live_studio/` event grammar and evidence tooling —
`LiveStudioEvents`, `DevTrace`, `HeapMap`, `NetHealth`, `StackReport`)
predate the sprint and were already seam-shaped.

## Hook inventory

### Enrolled reader and EPUB navigation

Only `POCKET_READER_LAB` builds run `boot/LabSession.cpp`. It checks the
recent list and resume state before opening the enrolled book through
ActivityManager. It uses RenderLock to sample the EPUB page, turns real
pages and returns to sync. See the five specific includes in
`scripts/check_seam.py`.

The EPUB toolbar adds Home and Library above the scrubber on touch boards.
Keep the original More menu and edge gesture. Both Home paths resolve the
configured shell. See [port checks](crosspoint-compatibility.md).

### Bounded UI font access (carried rendering patch)

`lib/EpdFont/SdCardFont.*` has an opt-in `BoundedUI` mode for a future live content
view. `EpdFontData`/`EpdFont` add nullable disk-backed kerning/ligature callbacks;
cached and built-in fonts keep their existing path. CPFONT v4 bytes are unchanged.
The live content presenter selects this mode. See `docs/bounded-ui-fonts.md` for the memory
bound, host/fixture verification and remaining integration. Preserve this mode
when merging font-loader changes from upstream; do not enable it globally for EPUB.

### Reader Hangul fallback (carried rendering patch)

`SdCardFontSystem` exposes the SD-card PocketSansWorld face to
`GfxRenderer` for Hangul missing from a selected reader font. The renderer
uses the same choice for measuring, page prewarm and drawing. The font layout
key includes both PocketSansWorld and PocketSymbols so cached sections can
be rebuilt when either installed family changes.

Line counts are the Pocket footprint inside each inherited file. Sites are
named by function, not line number — line numbers drift.

### `src/network/CrossPointWebServer.h` (~40 of 193 lines)

- `#include "pocket_daily/web/PocketWebServices.h"` — the umbrella header is
  the **only** Pocket include this file may carry.
- `using CrossPointWebServerProfile = PocketDaily::Web::Profile;` — keeps
  every existing call site compiling unchanged.
- Service members: `pocketStream`, `pocketHost`, `liveStudio`,
  `liveStudioHost`, `pocketRoutes`, `pocketTimeWait`, `clientActivityAt`.
- One-line decls: `wirePocketHost()` / `wireLiveStudioHost()` /
  `wirePocketRoutes()`, `shouldEndSession()`, `statusInputs()`,
  `repaintRequested`, `beginTransferFocus()` / `endTransferFocus()`.
- `UploadState` staging fields (part of exception E4).

### `src/network/CrossPointWebServer.cpp` (~150 of 2,172 lines)

Call-site hooks (each ≤10 lines):

- Includes: `direct_session.h`, `live_studio/DevTrace.h`,
  `upload_stream_protocol.h`; plus a 1-line `updateCrc32` shim into
  `PocketDaily::UploadStream`.
- `begin()`: profile route-gating `if` (E1); `wirePocketHost()` +
  `pocketStream.begin()`; `liveStudio.begin()`; `wirePocketRoutes()` +
  `PocketDaily::Web::registerPocketRoutes(*server, pocketRoutes)`.
  `hasBrowserRoutes` preserves FULL/FILE_TRANSFER; COMPANION omits browser
  route allocations and serves status at root. Profile selection uses the
  existing Pocket Sync launch mode; that mode also skips mDNS on X4.
- `stop()`: `pocketStream.stop()` (first — listener teardown precedes bye
  broadcast and `wsServer->close()`; keep the order).
- `handleClient()`: Sync-only `pocketTimeWait.service(...)` before the
  presentation-busy return (forced while admission is pending; see
  `sync-route-memory.md`); dev-trace heartbeat (`#ifdef`), stream-first service;
  skip HTTP while `pocketStream.receiving()` (HEADER/DATA), allow commit in
  REPLIED, and tick Live Studio even without a WS slot to finish its cooldown.
- `shouldEndSession()`: 1-line delegation to `PocketDaily::DirectSession`.
- `handleStatus()`: 1-line call to `PocketDaily::Web::buildStatusJson(statusInputs())`.

Thunk blocks (E3): `wirePocketHost()` (8 thunks), `wireLiveStudioHost()`
(5 thunks, includes the file-static `wsInstance` trampoline — the inherited
WS-upload grammar's event routing stays in this file), `wirePocketRoutes()`
(8 thunks, including the dev-only `timeWaitPurged` evidence counter).

### Wi-Fi initialization boundary (experimental build only)

The normal upload data plane also uses `SocketReceive.h` for allocation-free,
nonblocking descriptor reads into existing buffers. Its socket owner remains
NetworkClient; no buffered NetworkClient reads may be mixed into that path.

`src/pocket_daily/web/WifiInitBudget.cpp` supplies `__wrap_esp_wifi_init` only
when `POCKET_BOUNDED_WIFI_BUFFERS` is enabled. `sta_recovery` adds the linker
wrap flag; default and release retain the SDK path. The wrapper copies the
complete SDK configuration and changes only RX/TX buffer limits and the RX
block-ACK window, using no heap. Diagnostic buffers are separately gated by
`ENABLE_DEV_NETWORK_DIAGNOSTICS`, not by remote-flash availability.

### Explicit developer-provisioned production trial lease

`pocket_daily/boot/TrialLease` has an inactive consumer in normal firmware and
provision/status/clear handlers only inside `ENABLE_DEV_REMOTE_FLASH`.
`main.cpp` calls `onBoot()` before GPIO/SD initialization and routes a checked
one-shot trial/return to Same Wi-Fi. The 116-byte CRC-checked NVS record binds
the two actual fixed OTA slots, whole return-slot SHA and candidate-byte SHA.
An explicitly armed 30–180s timer restarts the trial; the next startup selects
the preserved slot. A repeated boot also returns before normal setup.
`main.cpp` calls `TrialLease::beforeSleep` before each terminal sleep; the HAL
`armRecoveryTimer` adds a 5s RTC return timer only during a lease,
on X3 or USB-powered X4; unsupported power conditions restart instead.
`FirmwareFlasher` and `OtaUpdater` protect the preserved slot during the trial.
No production HTTP trial/flash endpoint, bootloader change, shipping-app auto
installation, credential storage, new UI or ordinary-boot timer is added.
The existing 4KiB main-task staging buffer is reused for image hashes.
See [developer trial contract](developer-trial-lease.md) for activation, failures
and the remaining pre-framework/physical-power limits.

### `src/main.cpp` (~30 of 755 lines)

Developer-only serial `CMD:DEV_SYNC_STA` calls `Boot::requestDevSyncSta` to
verify the existing one-shot `S` marker before reboot. It bootstraps USB
acceptance without a menu press; absent from production builds.

- `#include "pocket_daily/boot/ProductBoot.h"`.
- Boot hooks after SD init: `PocketDaily::Boot::begin(renderer,
  deepSleepInProgress)` + `installJapaneseFont()`; `beginNetHealth()`;
  `loadPersistedState()` (loads the Pocket Daily profile).
- Quick-resume wake: `paintWakeCue(renderer)` replaces upstream's corner
  `LoadingIcon` draw (and its include) with a full-width wake band.
- Routing: `consumeDevBootReturn()` else-if; silent-reboot else-ifs keyed on
  `kRebootTargetPocketDaily` / `kRebootTargetPocketNearbySync`; the
  read-and-clear bound uses `kRebootTargetMax`.
- Staged firmware: a `landsOnShell` flag set by the Pocket Daily and silent
  Home branches, then `PocketDaily::StagedFirmware::consumeOffer(...)` (every
  boot) pushes a staged-mode `SdFirmwareUpdateActivity` for `/update.bin`.
- First boot after stock CrossPoint (`SETTINGS.loadedStockCrossPointFile`):
  one else-if after the X3 first-setup branch opens Sync as a first-use offer
  (saved Wi-Fi joins; X3 without it advertises Bluetooth; X4 shows the chooser).
- Consumed developer-update return calls `goToFileTransfer(true)`; its one-shot
  flag skips only network mode selection and reuses saved-network association
  with the existing interactive failure path. Normal launches keep the chooser.

### `src/activities/network/CrossPointWebServerActivity.{h,cpp}` (~180 lines)

- `firstSetup` first-use offer: Bluetooth unless a saved-network join was
  requested; a Same Wi-Fi offer returns to reading after five minutes without
  an app request; Back reads "Read offline".
- `POCKET_NEARBY_SYNC` branches in `onEnter` / `onExit` /
  `returnToLaunchOrigin()` (≤3 lines each; the plan's E-exception shrank to
  these). `startUpdateCheck()` replaces the idle Sync menu with
  `OtaUpdateActivity(Origin::PocketDaily)`; `updateCheckHandoff` is the one
  `onExit` exception to the Nearby restart (no radio has started).
- `NetworkModeSelectionActivity`: the Pocket variant's third item
  (`NetworkMode::CHECK_FOR_UPDATES`), guarded by `scripts/test_sync_routes.py`.
- Private-AP start path policy calls: `nearbyStartAllowed()`,
  `nearbyReadyAllowed()`, `webStartAllowed()`, `selectProfile()`,
  `armPrivateApWatchdog()`, `generatePrivateApCredentials()`,
  `kPrivateApMaxConnections`, `apBootLog()` markers.
- STA loop: passive `StaRadioWatch` (`staWatch.onCheck(...)` switch) and
  `staWatch.cleanAssociation()` in the Wi-Fi indicator. There are no gateway
  probes or forced reconnect actions; the driver owns association recovery.
- The NearbySync state-machine drive and render stay here by design (already
  exemplary in shape; extraction is not a merge problem).
- `setContentPresentation(...)` thunk block: enqueue/receipt/busy plus
  `describe` (resolved display inputs via `ContentPresentation::describe`).
  The live-frame capture thunk and its include were removed 2026-10-01.
- The loop clears transfer feedback for any busy presentation after its upload
  transport releases, including card navigation without deferred preparation.
  Otherwise a Saved banner can consume the only render request and leave HTTP
  excluded indefinitely. This is existing presentation ownership, not a new
  render task or a change to the transport admission budget (2026-10-18).

### Already-clean registrations

`Home` and `OtaUpdater` carry only registration-level Pocket lines
(member + one-line dispatch). In `ActivityManager`, the render task samples
a synchronous waiter before drawing so an in-flight Home repaint cannot
acknowledge the sleep-frame request. The `ReplaceForSleep` transition skips
input dispatch and enters the stock Sleep activity directly. `UITheme` is upstream's again
(2026-10-01): the pack metric layering and the render-task frame capture
hook in `ActivityManager` are gone.

## Registered exceptions (E1–E5)

Pocket regions in inherited files that cannot be ≤10 lines:

- **E1 `begin()` route gating** — the structural `if (profile !=
  CrossPointWebServerProfile::POCKET_SYNC)` block around inherited route
  registration. Splitting it would touch every inherited `server->on` line;
  the single `if` is the minimal diff.
- **E2 `statusInputs()` mirror** — marshals host state into the value snapshot
  `PocketStatus` builds from. A value snapshot per field is what keeps
  `PocketStatus` free of inherited includes; it must grow when the snapshot
  grows.
- **E3 thunk blocks** — `wirePocketHost()` / `wireLiveStudioHost()` /
  `wirePocketRoutes()`. Each thunk is ≤3 lines; the wrapping function is
  pocket-owned code whose home is the inherited TU (thunks need private
  member access).
- **E4 chunked-upload staging patch** — the `state.chunked` / `state.chunkStart`
  continuation logic plus 8 two-line `pocketStream.publishHttpStaged(...)`
  hooks inside the inherited `/upload` handler and `UploadState`. The staging
  ledger (`StagedUpload`) is pocket-owned; the inline patch is what lets the
  inherited chunked HTTP path and the port-82 stream publish into one ledger.
- **E5 NearbySync drive + private-AP start path in the Activity** — the
  state-machine body and start ladder (BLE → private AP → gate → server) are
  product features in an inherited file. The plan accepted them as resident
  ("already exemplary"); policy details live in `PrivateApPolicy`.

The original plan's "route table data" exception landed entirely pocket-side
(`PocketEndpoints.cpp`) and is no longer an inherited-file exception.

## Carried-patch register

Product changes to inherited files that are behavior, not seam plumbing. On an
upstream merge these need semantic reconciliation, not mechanical re-hooking.

The authoritative per-change classification (upstream candidate, device
patch, product, duplicate, regression, stock deviation) with evidence and
missing proof is `docs/fork-delta-register.md`; this section keeps the
merge-time summary.

Upstream-PR candidates (generic repairs; extracting them upstream is a
follow-up, never send product stack upstream):

- `src/activities/reader/EpubReaderActivity` (~+380) — reader robustness.
- `src/network/HttpDownloader.{h,cpp}` (~+460) — download robustness.
- `lib/Epub/` (`Section.*` ~+820, `ChapterHtmlSlimParser.*` ~+325,
  `Epub.cpp` +35) — parser fixes.
- `lib/GfxRenderer/`, `lib/EpdFont/`, `lib/OpdsParser/`,
  `lib/KOReaderSync/` — parser/renderer fixes.

- `lib/Logging/Logging.cpp` — best-effort serial records: a non-waiting atomic
  writer guard and whole-record TX-capacity admission keep an enumerated USB
  port with no reader from delaying card rendering/HTTP. The internal RTC log
  still records skipped output. No new allocation or driver patch; ROM output
  is unchanged. See the X4 app acceptance record and `bounded-ui-fonts.md`.

Fork-resident product patches (no upstream intent):

- `lib/hal/HalPowerManager` — developer timer admission also permits X4 only
  with HAL-confirmed external USB power, rechecked when arming. The existing
  battery-latch shutdown and terminal deep-sleep path are unchanged. Battery-only
  X4 remains unsupported for unattended timer return; see developer-pipeline.
- `src/main.cpp` — developer timer trials save actual Home and powered-off Brief
  input/capture evidence before framebuffer release. SD files only, bounded
  request allocations, no additional framebuffer or production control route.

- `src/components/themes/` — upstream's themes (restored 2026-10-01,
  `6a9b8c8c`) plus only: per-label `UiCjkFont::fontForText` at text sites
  (upstream's UI fallback is off without PSRAM), `StatusBarTitle` (CJK book
  titles in the reader status lane) and minimal Home menu paging
  (`BaseTheme::drawMenuPageArrows`). No Pocket product code lives there;
  Pocket screens draw their own content (`PocketDaily::Content::drawContentPage`,
  `ArticlesActivity` rows). `scripts/test_sync_routes.py`
  (`test_stock_themes_carry_no_product_code`) keeps `pocket_daily/` includes
  and the removed theme API out of `src/components`.
  Since 2026-10-18, `HeaderPainter` also factors the stock header painter into
  a platform-neutral helper. `BaseTheme::drawHeaderAndDescribe` returns the
  exact resolved inputs used by that paint, without owning Pocket state or
  including product code. `ScreenPresentation` owns the bounded receipt used
  by the read-only layout-input endpoint; see `layout-inputs-v1.md`. On a merge,
  take upstream's theme, re-apply the three UI additions, and reconcile the
  shared header helper against upstream's pixel behavior.
- `src/network/FirmwareFlasher.{h,cpp}` — shared staging buffer + image
  validation used by Pocket transfer/diagnostics; `validateImageFile` takes an
  optional chunk observer (the staged prompt reads the image version in the
  validation pass). (The AgentDeck OTA decode and pulled-image hashing that
  also borrowed the buffer were removed 2026-09-25.)
- `src/activities/settings/{SdFirmwareUpdateActivity,OtaUpdateActivity}` —
  staged mode (preset `/update.bin`, no picker, same-version skip) and
  `OtaUpdateActivity::Origin::PocketDaily` (exits silent-restart into Pocket
  Daily with Wi-Fi off).
- `src/network/OtaUpdater.cpp`, `src/network/WebDAVHandler.cpp` — OTA channel,
  WebDAV guards.
- `src/CrossPointSettings.{h,cpp}` — Pocket preference fields; stock
  CrossPoint file migration through `pocket_daily/SettingsMigration.h`
  (long-press order, stock 2.0 `lineHeight` and `NotoSerif`, and the
  non-persisted `loadedStockCrossPointFile` flag).
- `src/main.cpp` — `SET_LOOP_TASK_STACK_SIZE`; the shared RTC_NOINIT
  restart record (magic, target and live frontlight state); the `SilentRestart.h`
  declaration set (Pocket implementations attach from `ProductBoot.cpp` via
  free-function definitions — see include rules).
- `lib/hal/` (`HalSystem`, `HalPowerManager`, `HalGPIO`, `HalStorage`) —
  product HAL features (breadcrumbs, sleep, button semantics). The AgentDeck
  timed-wake cadence (`startTimedDeepSleep`, `WakeupReason::Timer`) and its
  `main.cpp` half (`enterTimedDeepSleep`, the `timedSleep*` RTC words,
  `PowerCycle.h`) were removed 2026-09-25; upstream's wake handling is back to
  its own four reasons.
- `src/CrossPointSettings.h` / `src/SettingsList.h` — the AgentDeck toggles
  (`agentDeckCompanionEnabled`, `agentPullSyncEnabled`) were removed
  2026-09-25. `settings.json` is keyed, so older files load unchanged and the
  keys drop out on the next save.
- `src/activities/reader/EpubReaderActivity.{h,cpp}` — reading-progress v1
  (docs/reading-progress-v1.md): `readingOfferPending` + `askReadingOffer()`
  (one line in `onEnter()`, a 5-line check in `loop()`, the ~25-line
  confirmation/jump method) and the `onExit()` capture → `section.reset()` →
  record sequence (keep it before the read-folder move). Logic lives in
  `src/pocket_daily/ReadingProgress{,Store,Reader}.*`. The generic parts —
  `Epub::readSpineItemToStream`, `Section::getParagraphRunForPage`,
  `ChapterXPathResolver::findXPathForParagraphProgress`,
  `ProgressMapper::locateInSpine` and the KOReader text-node/entity fixes — are
  upstream candidates.
- `src/RecentBooksStore.*`, `src/SdCardFontSystem.*`, themes/icons,
  `platformio.ini`, CI workflows, `README.md`/`USER_GUIDE.md` — product
  identity, build, and release config.

## Include rules (cycle prevention)

`pocket_daily/web/*` and `pocket_daily/boot/*` may include these inherited
`src/` headers and no others:

- `CrossPointSettings.h`
- `components/UITheme.h` (GUI global arrives via the theme chain)
- `network/FirmwareFlasher.h` (from pocket modules: full path
  `"network/FirmwareFlasher.h"`)
- `util/BookCacheUtils.h`

Forbidden: `network/CrossPointWebServer.h`, `activities/*`, `main.cpp`
internals, `SettingsList.h`. `wl_status_t` comes via `<WiFi.h>` —
`wl_defines.h` is not directly includable. Library HAL/Arduino headers
(`HalStorage.h`, `WebServer.h`, `<WiFi.h>`, …) are unrestricted.

`CrossPointWebServer.h` carries exactly one Pocket include:
`pocket_daily/web/PocketWebServices.h` (umbrella over the service modules).
Any new Pocket service joins the umbrella, not the inherited header.

Reverse attachment without includes: `ProductBoot.cpp` defines
`silentRestartToPocketDaily()` / `silentRestartToPocketNearbySync()` under
upstream `SilentRestart.h`'s existing declarations, so inherited call sites
compile with zero edits.

## Mirror obligations

Facts duplicated across the seam. When one side changes, the other must change
in the same commit:

1. **Status base fields.** `PocketStatus.cpp::buildStatusJson()` must emit
   every base field upstream's `handleStatus()` emits — currently nine:
   `version`, `firmwareFamily`, `pluginApi`, `ip`, `mode`, `rssi`,
   `freeHeap`, `uptime`, `device`. Deliberately not mirrored: `serial` (eFuse
   device identifier), the per-plugin `deviceId` (needs the removed
   DeviceSecret), and `pluginCapabilities` (on-device catalog only; ~330 B per
   heartbeat on a starved private AP). An
   upstream field addition must be mirrored here (this is why `/api/status`
   byte-comparison is part of the hardware verification bundle).
2. **Silent-reboot state.** The Pocket boot routes use `armSilentReboot()`
   in `main.cpp`, which saves the target and live frontlight state together.
3. **Reboot target values.** Upstream owns HOME=0 and READER=1; Pocket owns
   PocketDaily=2 and PocketNearbySync=3, with `kRebootTargetMax` as the
   read-and-clear bound. Renumbering breaks boot routing across the seam.
4. **StaRadioWatch association semantics.** Repaint is always assigned, once
   on observed loss/recovery. Only actual sustained disconnection (>5 minutes)
   can abandon the activity. Application-port timeouts cannot request a radio
   restart. Elapsed-time subtraction is uint32 wrap-safe across one wrap.

## Invariants

- Hooks at inherited call sites stay ≤10 lines; anything longer is a
  registered exception or moves under `src/pocket_daily/`.
- Host reach-ins are plain function pointers (`Host`, `RouteDeps`,
  `LiveHost`) — no heap, no vtable, `-fno-exceptions`-safe. Wire them with
  captureless lambdas. Dependencies pass by pointer; value snapshots
  (`StatusInputs`) pass by value.
- Heap neutrality: extracting code must not add members to inherited classes
  beyond the service bundles, and must not cache borrowed buffers — the 4 KiB
  staging buffer (`firmware_flash::sharedStagingBuffer()`) is acquired at use
  and released on every exit path.
- Upstream-owned symbols stay defined in inherited files (RTC words,
  `wsInstance`, the WS upload grammar). Pocket code attaches via pointer
  bundles or free-function definitions; it never moves upstream symbols.
- The `stop()` order is contract: `pocketStream.stop()` → bye broadcast →
  `wsServer->close()`.

## Merge routine

The [port checks](crosspoint-compatibility.md) cover the OTA budget,
button action IDs, reader events and image settings. Preserve the first-boot
font packer in the firmware and native simulator build hooks.

1. Verify the published CrossPoint release tag and run
   `./scripts/sync-upstream.sh --dry-run --ref <release-tag-or-commit>`.
   Then prepare the merge into Pocket Daily on a clean integration branch with
   `--branch <existing-branch> --ref <release-tag-or-commit>`.
2. Expect conflicts only at the hook sites and carried patches above.
   Resolution: take upstream's code, re-apply the named hooks verbatim.
   `src/pocket_daily/**` paths cannot conflict (upstream has none).
3. Verify every merge: `./scripts/pio.sh run -e default` **and**
   `-e gh_release` (the dev-endpoint `#ifdef` surfaces differ), plus host
   tests (`cmake --build build/host-tests && ctest --test-dir
   build/host-tests -j 4`; 157 tests at time of writing). Run
   `./scripts/pio.sh check` (strict cppcheck) at sprint closeouts.
4. If upstream changed `handleStatus()` fields, the silent-reboot constants,
   or the upload state machine, honor the mirror obligations above in the
   same merge.
5. Hardware-sensitive claims (status bytes, route matrices, transfers) need a
   device session — simulator/host results do not verify them.

The product boot cue also uses `util/PowerWakeCue.h` to open the same book tab
that the inherited sleep activity retains. This is a shared, allocation-free
rendering primitive; it does not give the base display layer a product dependency.

### Home BLE deadline and repaint

`main.cpp` uses `ExchangeWindowPolicy` to bound Home BLE by the current
inactivity deadline. `ActivityManager::hasLiveHomeClock()` passes the
current Pocket Daily render state to that policy. A Home slice that reaches
a minute boundary releases the radio before restoring and painting the only
framebuffer. `ENABLE_TERMINAL_BLE_STANDBY` keeps the post-sleep developer
experiment separate from the default and release Home listener.

### Home BLE input and Back profiling (2026-11-03)

`main.cpp` restores the lent framebuffer without terminal panel sleep or a
synchronous repaint ahead of physical release; `EpubReaderActivity::loop`
yields background layout/prewarm to button input. Developer-only hooks in
`main.cpp` and `ActivityManager` record ordered Back-to-PocketDaily boundaries
through `NearbySync::Window`. Fixed checksum-validated RTC records retain80B;
shipping builds omit the hooks/status. `GfxRenderer::prepareUiText` prepares
bounded actual-style SD title prefixes for Home width queries, preserving
existing kerning/ligatures and pinned/BoundedUI ownership.
