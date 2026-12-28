# Pocket Nearby Sync v1

Pocket Nearby Sync is the account-free link between the Pocket app and a
Xteink X3 or X4 running Crosspoint Pocket firmware. It is independent of AgentDeck and does not require
the phone and reader to be on the same infrastructure Wi-Fi network.

## Product contract

- The SD card is the source of truth for device content.
- The Apple app keeps a local mirror and can operate without a Pocket server.
- Bluetooth LE is a bounded control plane, not the bulk file transport.
- Pocket's verified HTTP commit API is the normal bulk path. Existing
  CrossPoint WebSocket, WebDAV, and direct SD-card formats remain compatible
  recovery paths.
- AgentDeck Dashboard is an optional provider and is not involved in pairing,
  content, learning state, or firmware updates.
- Deep sleep turns both radios off. Nearby Sync therefore starts only after the
  person wakes the device, opens Pocket Daily, and presses its `Sync` action.
  (Reading-place exchange windows with an already bonded phone are the one
  exception; see `reading-sync-ble-v1.md`.)
- Nearby Sync belongs to Pocket Daily and is not shown in CrossPoint's generic
  File Transfer mode selector. File Transfer remains the manual recovery path.

## Transport selection

2026-09-24 correction: the shared-network route selects COMPANION, not the
browser File Transfer profile (superseding the older extension paragraph).
COMPANION and private POCKET_SYNC now both stay poll-only, omit browser
management services, and decline automatic diagnostic/frame downloads. Both
retain verified stream/commit, preferences, content/theme and presentation
endpoints. These are implemented paths, not X3/X4 hardware sign-off. The app
now revokes a failed pre-lease BLE request without Wi-Fi changes; handed-off
leases retain their manual recovery/end-session controls.

The transport design has one reliable path and two optional shortcuts:

1. BLE performs discovery, authenticated status, and requests a temporary
   device hotspot.
2. The temporary hotspot carries files, fonts, content packs, screenshots, and
   firmware.
3. Existing LAN discovery through `_crosspoint._tcp` is an opportunistic fast
   path only; failure never prevents BLE/private-hotspot sync.
4. User-selected SD-card access on macOS is the offline and bootstrap path.

BLE and Wi-Fi are never kept active together on the no-PSRAM ESP32-C3. The
device sends the hotspot lease over the encrypted BLE connection, stops and
deinitializes BLE, and only then starts Wi-Fi AP mode.

## BLE service

Pocket advertises for pairing and hotspot handoff only after the Pocket Daily
`Sync` action opens its dedicated Nearby Sync screen. Exception (2026-09-29):
Pocket Reading Sync over BLE (`reading-sync-ble-v1.md`) advertises the same
service in short exchange windows (book closed, wake, before sleep) to phones
that are already bonded. A window never pairs, shows no passkey, refuses
`START_AP` with `ERR <id> NOT_IN_SYNC`, and ends before any other screen or
Wi-Fi mode starts.

| Item | Value |
| --- | --- |
| Local name | `Pocket-XXXX` (`XXXX` is a non-secret device-id suffix) |
| Service | `7b8d5001-8e5b-4a7e-9d9a-7e42d2c50001` |
| Status characteristic | `7b8d5002-8e5b-4a7e-9d9a-7e42d2c50001` |
| Command characteristic | `7b8d5003-8e5b-4a7e-9d9a-7e42d2c50001` |
| Event characteristic | `7b8d5004-8e5b-4a7e-9d9a-7e42d2c50001` |

All characteristic values are UTF-8 and at most 220 bytes in v1. Commands and
events are newline-free ASCII records so neither side needs a JSON allocator
on the BLE path.

### Status

Status is readable only on an encrypted, authenticated connection:

```text
V=1;MODEL=X3;ID=89ABCDEF;FW=1.4.1;CAP=AP,HTTP,SD,COMMIT1
```

Readers with Reading Sync add `READ1` to `CAP` and `WIN=0` on this screen
(`WIN=1` in an exchange window); the screen also serves `READ_LIST`, `OFFER`
and `W` (`reading-sync-ble-v1.md`).

`MODEL` is `X3` or `X4`; the app uses it to select the 528×792 X3 or 480×800
X4 surface and matching physical-control geometry. Unknown fields must be
ignored. `V`, `MODEL`, `ID`, and `CAP` are required.

### Commands

The command characteristic requires an encrypted, authenticated write.

```text
PING <request-id>
START_AP <request-id>
CANCEL <request-id>
```

`request-id` is eight uppercase hexadecimal digits chosen by the app. The
device never performs Wi-Fi or SD work in a BLE callback; callbacks only copy
the bounded record into a four-record queue that the owning loop drains.

### Events

The encrypted event characteristic supports notifications:

```text
OK <request-id>
ERR <request-id> <code>
AP <request-id> <ssid> <passphrase> <ipv4> <http-port> <legacy-ws-port> <lease-seconds>
```

Fields never contain spaces. The v1 hotspot passphrase is 12 uppercase
hexadecimal characters. The app must treat it as ephemeral and must not sync it
to cloud storage or diagnostics. `legacy-ws-port` is `0` for the verified HTTP
Pocket path; the field remains in v1 so older parsers retain record alignment.

The device sends `AP`, waits long enough for the notification to be delivered,
disconnects BLE, releases the Bluetooth controller memory, and starts the AP.
The app then joins the SSID with the platform hotspot configuration API and
verifies `GET /api/status` before transferring any data.

On iOS/iPadOS the app uses `NEHotspotConfiguration` with `joinOnce`. On macOS,
where that API is unavailable, Pocket uses the public CoreWLAN client API to
scan for the advertised SSID and associate with the one-time passphrase. Modern
macOS gates Wi-Fi scanning behind Location Services, so the first sync asks for
location permission once; Pocket does not request coordinates or persist SSID,
BSSID, or passphrase data. Manual SSID/password entry remains visible only when
automatic association fails.

## Pairing and authorization

- BLE Secure Connections, MITM protection, and bonding are required.
- Pocket acts as display-only and shows a random six-digit passkey.
- The app asks the person to enter the displayed passkey.
- Pressing `Sync` in Pocket Daily is the physical-presence authorization window. The
  device advertises for at most two minutes without a connection.
- A bonded client still cannot start a hotspot unless the Nearby Sync screen is
  currently open.
- `START_AP` is acknowledged only after the device has generated a new SSID,
  passphrase, and short lease.

## Hotspot and bulk transfer

Nearby Sync uses a versioned, interruption-safe bulk API:

- `GET /api/status` on port 80 verifies identity and mode.
- `/api/status` advertises `uploadStreamPort` (currently TCP port 82). The app
  opens that port once, sends `POCKET-PUT/1`, staging path, and byte length,
  then streams the file on the same connection. The reader returns the received
  length and CRC32 before the app is allowed to commit.
  Updated peers additionally negotiate `uploadStreamWindow:4096`: after
  `Resume: 1` / `Window: 4096` and `RESUME n`, each non-final 4 KiB block must
  receive `ACK <absolute offset>` before the next block is sent. The final
  block returns OK. This uses the existing SD staging buffer and is optional
  for legacy peers; see `live-studio-v1.md` for ownership and recovery details.
  ESP32-S3 readers also advertise `uploadStreamMaxWindow:32768`. The app may then
  send `Window: N`, any multiple of 4096 up to that value, and gets one ACK per
  window. ESP32-C3 readers accept 4096 only.
- `POST /api/pocket/v1/commit` supplies the staging path, final path, byte
  length, and CRC32. The reader checks all four against the completed upload,
  then publishes it. A disconnect cannot overwrite the previous final file.
- The private Pocket AP uses a minimal server profile: status, a compact
  `/api/pocket/v1/preferences` resource for the companion's settings (see
  "Companion preferences" below), upload, and verified commit only. It never constructs the full localized
  `/api/settings` registry at the X3's lowest-heap point and does not start captive DNS, mDNS,
  discovery UDP, WebDAV, or the legacy WebSocket listener. The generic File
  Transfer screen retains the complete browser/WebSocket/WebDAV profile.
- HTTP and font upload buffers are allocated only for the active transfer and
  released at completion, instead of permanently consuming 8 KiB of X3 heap.
- File uploads use a 1 KiB second-stage SD buffer. The HTTP layer already
  supplies roughly 1.4 KiB multipart pieces, while the previous 4 KiB
  allocation could fail on a fragmented no-PSRAM X3 before the first byte was
  accepted. If even the 1 KiB optimization cannot be allocated, the server
  writes those framework-owned pieces directly to SD instead of rejecting the
  transfer.
- The stream listener services one bounded slice per activity-loop pass, then
  returns to the global input loop, so a firmware upload uses one TCP socket
  without blocking physical buttons. Socket bytes are batched into a transient
  4 KiB buffer (allocated only for the active transfer; a 768-byte static
  buffer is the allocation-free fallback) so every SD flush is one
  sector-aligned multi-block write instead of a sub-sector read-modify-write,
  and the loop watchdog is suspended once per flush instead of once per
  768-byte read. The staging file is preallocated to its final size when the
  card can provide a contiguous span, which removes mid-transfer cluster
  allocation stalls and leaves `update.bin` contiguous for the flasher.
- The request header accepts an optional `Resume: 1` line. A disconnect or
  30-second idle timeout during payload keeps the hidden staging file and the
  verified prefix (path, size, flushed byte count, running CRC) in RAM for the
  rest of the AP session; protocol and SD failures still delete it. A resume
  request for the same path and size is answered with `RESUME <received>`
  before any payload is read, and the companion sends only the remainder while
  rebuilding the CRC over the retained prefix. `/api/status` advertises
  `uploadStreamResume` so older readers keep receiving the v1 header. Stale
  `.pocket-*.part` leftovers in the destination directory are removed when a
  new transfer begins; `.pocket-backup.part` is never touched. The previous
  published book or firmware remains intact in every case. Older firmware
  still falls back to its advertised HTTP upload capability.
- A `.bin` is always published as `/update.bin`; transport never flashes it.
  The Apple companion checks chip, target board, segment bounds, XOR checksum,
  any appended SHA-256 and both product markers. The shared X3/original X4
  image uses ESP32-C3. ESP32-S3 requires the matching board tag. Keep
  `PocketNearbySync` and the literal `CrossPoint version: ` prefix in the image.
  The SD confirmation scanner and app compare a complete NUL-terminated
  token of 1 to 160 ASCII bytes in `[A-Za-z0-9._+-]`. A prefix of a longer
  developer build name cannot identify the running image. Build and deployment
  tools also check the expected release or developer version format.
  Installation still requires on-device validation and user confirmation.
- A verified commit of `/update.bin` arms a one-shot 16-byte marker in
  RTC_NOINIT memory (size + CRC-32, magic and check word;
  `src/pocket_daily/staged_firmware.h`, `StagedFirmwareStore`). Every boot
  consumes it. When the boot is the session's own teardown restart (Nearby
  Sync returns to Pocket Daily, File Transfer to the Library) and the file is
  still present at the committed size, the reader pushes the SD updater's
  confirmation for `/update.bin` on top of that shell: no file picker, the same
  full image validation (header, segments, checksum, SHA-256) with the radio
  already off, then "Update firmware?" naming the image's `CrossPoint version:`.
  Cancel keeps the file and returns to the shell; flashing re-validates and
  still requires Confirm. The prompt is skipped silently when the staged
  version equals the running build (for example after a developer flash of the
  same file). A power-off, crash, recovery or developer-return boot discards
  the marker, and an `/update.bin` left from an earlier session never prompts;
  Settings → System → SD Card Firmware Update remains the manual path.

The product hotspot is WPA2 protected and permits one client. Its advertised
lease is an idle lease: each recognized companion HTTP request and each
upload-stream progress slice restarts the 300-second countdown. Pocket checks
status every 15 seconds while connected, so an open companion session remains
available; three consecutive failures clear the app's connected state. The AP
shuts down after 300 seconds without companion activity or immediately when the
person leaves the transfer screen. Manual `Create Hotspot` remains available
for compatibility, but the app-assisted path uses per-session credentials.

## Crash diagnostics

A panic, CPU lockup, watchdog, brownout, eFuse, or power-glitch reboot writes
`/crash_report.txt` automatically and rotates the three previous reports as
`crash_report.1.txt` through `crash_report.3.txt`. The latest report includes
the firmware version, hardware reset reason, panic reason when one exists,
retained log ring, stack memory, and an allocation-free RTC breadcrumb for BLE
initialization, connection, passkey, authentication, handoff, and shutdown
checkpoints.

Every HTTP profile exposes `GET /api/pocket/v1/crash-report?offset=N`.
Each read reuses at most 1 KiB of the staging buffer. The handler returns
404 for no file, 416 at or beyond EOF and 503 when memory is low.
Sync skips automatic SD diagnostics. With `diagnosticsAffordable: false`,
`crashReportAvailable: false` and a zero size do not rule out a report.
After a suspected crash, explicitly check this read-only endpoint. Compare
the reported version, file hash and history with the pre-test baseline.
An unchanged older report can survive a successful update.
Under the same gate, `/api/status` also reports the last failed EPUB chapter
build as `lastBuildError` (docs/build-failure-log.md) and the reader's recorded
page-turn timings as `readerPerf` (docs/reader-perf.md).
Pocket reassembles the report, stores it in Application Support under a content
hash so reconnects do not create duplicates, classifies common memory, stack,
watchdog, and invalid-access failures, and offers both the raw report and export.
The bounded response replaces the old single-request stream whose blocking
socket write could trip the X3 task watchdog. The app independently persists its
last 80 CoreBluetooth transitions so discovery and pairing failures remain
inspectable even when the reader reboots before the HTTP handoff.

## Memory and responsiveness gates

Nearby Sync is not ready for release until measurements on both X3 and X4 demonstrate:

- BLE mode enters with at least 20 KiB minimum-ever free heap.
- NimBLE retains its supported 4 KiB host-task stack, and a second post-init
  gate requires 20 KiB free heap plus an 8 KiB contiguous block before pairing.
- BLE deinitialization returns enough contiguous heap to start the existing AP
  and web server with the current measured safety margin.
- No reader fonts, parsed books, AgentDeck sockets, mDNS, or Wi-Fi clients are
  alive while BLE is active.
- NimBLE initialization runs in a bounded worker, leaving button input and
  e-ink status rendering on the activity loop.
- BLE callbacks contain no filesystem, rendering, Wi-Fi, or blocking work.
- Back acknowledges immediately during radio startup and exits after the
  in-flight NimBLE initialization has safely unwound.
- The private-AP loop is enrolled in the task watchdog. A non-returning network
  handler therefore reboots into the retained crash-report screen instead of
  leaving an unresponsive e-ink frame indefinitely; its last HTTP/idle
  checkpoint is stored as the crash breadcrumb.
- Before starting HTTP, the minimal Pocket and X3 browser File Transfer
  profiles require 18 KiB free and an 8 KiB largest block. X3 File Transfer
  retains browser HTTP upload/download and settings while omitting the legacy
  WebSocket, WebDAV, UDP, mDNS, and captive-DNS allocations. The full X4 profile
  requires 20 KiB free and a 10 KiB largest block; allocation failures return
  to the UI rather than aborting the firmware.

If those gates cannot be met, the shipping fallback is still serverless:
`Create Hotspot` plus a one-tap app connection, with BLE disabled at build time.

## Apple app behavior

The App Store app owns only local state. It may download signed public content
and firmware from static release storage, but it does not require an account or
a user-operated server.

- The first iPhone/iPad slice provides Nearby discovery, secure hotspot handoff,
  connection verification, and file transfer. Content browsing and a share
  extension build on that transport.
- The first macOS slice provides the same transfer functions with automatic
  CoreWLAN association and a manual Wi-Fi join fallback. SD-card library management later uses the system folder picker
  and security-scoped bookmarks.
- A user-started transfer may finish in background time; periodic background
  execution is never presented as guaranteed.

## Companion session extension (2026-09-09)

Pocket Sync now opens a two-route chooser: Join a Network (saved credentials,
STA) or Nearby Sync (existing authenticated BLE → private AP). The private BLE
wire grammar is unchanged. STA retains the existing File Transfer server profile and its verified transfer
path; private AP retains the lightweight POCKET_SYNC profile.

GET /api/status adds deviceID, the same uppercase eight-hex-digit chip ID as BLE,
and sessionEnd, true only for the private POCKET_SYNC AP. This ID is not a LAN
authentication mechanism. Existing clients ignore the extra fields.

When sessionEnd is true, POST /api/pocket/v1/session/end returns 200
{"ended":true}, or 409 while an HTTP/stream upload is active. The activity waits
at least 500 ms after replying before returning to Pocket Daily through its
existing low-memory restart path. No flashing is triggered. No endpoint is
registered for full/open AP or STA profiles. Status polling no longer renews the
private AP's idle lease; file/settings traffic still does.

The companion prepares files locally before switching networks, preserves staging
UUIDs for identified readers, and skips optional diagnostics during direct transfer.
Resume is bounded by the existing in-memory pocketResume state; after reader
restart, RESUME 0 safely restarts the file. No new persistent payload buffer is
allocated by this extension. A transient route menu replaces the regular chooser;
HTTP route registration and two small status fields add bounded server overhead.

Hardware sign-off still required: iPhone + X3 with no router/internet, AP pairing,
large firmware staging, content batch, lock/background interruption and retry,
explicit/end-of-batch shutdown, user Wi-Fi change, reader reboot and installation
version verification. Measure free heap/largest block and watchdog behavior.

## Companion preferences (updated 2026-12-23)

`GET`/`POST /api/pocket/v1/preferences` is registered only in the POCKET_SYNC
(private AP) and COMPANION (Pocket Sync → Join a Network) server profiles. GET
returns one bounded object (448-byte fallible temporary encoding buffer); `SETTINGS` values are sent as
integers:

```json
{"startupApp":0,"pocketDailySleepCover":1,"sleepTimeoutMinutes":10,"fontSize":1,
 "sideButtonLayout":0,"frontButtonFollowOrientation":0,"sleepWakeIndicator":1,
 "orientation":0,"lineSpacing":1,"screenMargin":5,"sleepScreen":1,"libraryView":0}
```

| Key | POST accepts | Meaning |
| --- | --- | --- |
| `startupApp` | integer 0..1 | 0 Home, 1 Pocket Daily |
| `pocketDailySleepCover` | boolean, or integer (non-zero = on) | Pocket Daily sleep cover |
| `sleepWakeIndicator` | boolean, or integer (non-zero = on) | show WAKE at the physical power switch on sleep screens; default on |
| `pocketAppConnection` | boolean or integer 0..1 only | optional on supported power-management developer images; default OFF; allow bonded BLE app connection while Pocket Daily Home is idle |
| `sleepTimeoutMinutes` | integer 1..31 | 31 means never |
| `fontSize` | integer 0..3 | legacy 12/14/16/18-point buckets; an unchanged bucket preserves a precise on-device size |
| `orientation` | integer 0..3 | portrait, landscape clockwise, inverted portrait, landscape counter-clockwise |
| `lineSpacing` | integer 0..3 | tight, normal, wide, extra wide |
| `screenMargin` | integer 5..40 | reading margin in pixels |
| `sleepScreen` | integer 0..7 | the reader's own Sleep Screen mode (stock `SLEEP_SCREEN_MODE`): 0 dark, 1 light, 2 custom picture, 3 book cover, 4 cover while reading else custom, 5 blank, 6 quick resume, 7 transparent custom. Used only when the Pocket profile hands sleep to the reader (`sleep.mode = "reader"`) or a book is open |
| `libraryView` | integer 0..1 | 0 shows one book with neighboring edges (default), 1 shows the text list. Saved on this reader. Omit the key on clients when GET does not report it. Search results always use a list. |
| `frontlightOn`, `frontlightBrightness`, `frontlightWarmth`, `frontlightRestoreOnWake`, `tiltPageTurn` | see [`reader-capabilities-v1.md`](reader-capabilities-v1.md) | light and tilt; reported only by a reader with the hardware |
| `sideButtonLayout` | integer 0..2 | 0 side Up = previous page, Down = next; 1 swapped; 2 side buttons do not turn pages |
| `frontButtonFollowOrientation` | boolean, or integer (non-zero = on) | when on, the front navigation axis flips while the screen renders inverted portrait or landscape counter-clockwise, so it matches the rotated hint labels |

POST takes any subset of these keys. The whole body is validated before any
setting changes: one invalid value (out of range, wrong JSON type, or a string)
returns `400 text/plain` with a short reason such as `Invalid sideButtonLayout`
and applies nothing. Unknown keys are ignored. Success saves `settings.json` only when values change and returns
`200 {"saved":true}`; changed values emit the Live Studio `prefs` event. A failed
save restores all previous values and returns 500. Orientation, line spacing
and margins were added on 2026-10-05; each key's GET presence is its capability.
Companions omit absent keys, since older readers ignore unknown keys. These
settings affect the next book render. Saving does not open a book or replace the
Sync screen. The app's reading preview is illustrative; screen presentation
continues to accept only `home` and `brief`.

`sleepScreen` (2026-11-19) lets the companion choose the reader's custom
sleep pictures: the app writes uncompressed BMP files (2-bit, palette 0/85/170/255,
panel-sized) into `/sleep/` through the normal verified transfer and then sets
`sleepScreen` 2 (custom) together with the profile's `sleep.mode = "reader"`.
Custom mode picks `/sleep.bmp` first, then a random valid BMP from `/.sleep/`,
then from `/sleep/`; PNG is read only by the transparent overlay mode. Without a
valid file it draws the stock default screen. Readers without the key in GET do
not support the write.

`pocketAppConnection` (2026-11-02) is advertised only when the image and HAL
support retained-screen BLE idle. Unsupported images/boards reject an explicit
write before changing any preferences. Omitting it preserves the device's opt-in;
the existing app's layout autosaves ignore this reader-only field and never
disable or enable it. This bounded route avoids constructing the full localized
settings registry merely to change the connection option. See
[`reading-sync-ble-v1.md`](reading-sync-ble-v1.md) for its memory/power lifetime.

`sideButtonLayout` and `frontButtonFollowOrientation` were added on
2026-09-26. Their presence in the GET response is the capability signal:
older firmware omits them, and the companion must not send either key to a
reader whose GET lacks it (an older reader would silently ignore it and report
success). Both take effect immediately — `MappedInputManager` reads `SETTINGS`
on every button query — so the reader does not need to leave Sync or restart.
They are the same values as Settings → Controls on the reader.

`sleepWakeIndicator` was added on 2026-09-30. Its GET presence is the capability
signal; omit it when talking to older firmware. It persists via the settings
registry and is also available in Settings → Display. Missing saved values keep
it enabled. The change takes effect on the next sleep frame, including Daily
Brief, covers, custom/transparent screens and Quick Resume. It does not change
how the power button works. The cue remains anchored in physical portrait at
X3's top switch or X4's upper-right switch regardless of reading orientation.
No new endpoint or automatic firmware installation is involved.

## Durable publication receipt and session completion — 2026-10-05

Both Sync profiles (`COMPANION` on the same Wi-Fi and private `POCKET_SYNC`)
advertise `publicationReceipt:1` and `sessionEnd:true`. Publication receipts
also accompany the existing commit route in File Transfer; `sessionEnd:true`
is limited to Sync profiles. `POST /api/pocket/v1/session/end` now works
in either Sync profile and rejects an active receiving stream, while allowing
the completed/replied stream to leave Sync. Ending a firmware transfer still
only leads to the reader's install confirmation; it never authorizes flashing.

`POST /api/pocket/v1/publication` is a read-only outcome lookup using the same
JSON as `/commit`: `staging`, `target`, `size`, and eight-digit hexadecimal
`crc32`. Both routes reject active writers, accept at most 1536 body bytes
and paths shorter than 512 bytes, and retain the existing commit path policy.
The app re-probes device identity before recovery; these local HTTP routes
do not provide cryptographic LAN authentication. Matching the
latest durable receipt returns the ordinary `{size,crc32}` receipt; an absent,
corrupt or different receipt returns 404 `{"state":"unknown"}`. A duplicate
commit matching that receipt returns success without republishing the file.

After publishing, firmware writes `/.crosspoint/pocket-publication.bin` via a
temporary file and verifies its bytes. `PDC1` stores little-endian size and CRC,
then NUL-terminated staging and target paths. Exact request comparison uses a
64-byte stack buffer; no persistent RAM receipt cache is added. Only the most
recent publication is remembered, bounding SD use. This is historical evidence
of that publication, not proof that the target has remained unchanged.

The app durably marks publication pending before commit. On a lost reply or
later explicit resume it re-probes the same device identity, verifies the
capability and queries the receipt; it never resends payload or commit to
resolve an uncertain outcome. A power loss between target publication and
receipt persistence still yields unknown. Receipt absence never proves the
previous target survived or makes blind retry safe; manual inspection/local
queue removal remains available. This is not a general SD power-loss transaction.

For an internet-free Direct connection, the app can download and validate an
official image first, keep it in the prepared queue, then explicitly send it
after connecting. After firmware publication the app ends capable LAN and AP
sessions so the reader can present its existing installation confirmation.

### First X3 installation

When X3 has no settings file and no open book on an ordinary boot, it saves the
initial settings and opens the existing authenticated BLE pairing surface.
The companion's Set Up Reader flow discovers it and sends Wi-Fi credentials via
the existing encrypted provisioning command. The reader needs no prior LAN IP
or reader-side password entry. Read offline cancels; five minutes without an
authenticated peer also returns to Pocket Daily. Subsequent boots, existing
settings, sleep resumes and developer/recovery returns do not repeat this offer.
This does not change pairing authentication, network validation, persistence or
shipping firmware installation confirmation. Older firmware uses Sync → Direct
connection explicitly. Physical first-install acceptance must include the OS
pairing prompt; a previously paired LAN trial is not equivalent.
