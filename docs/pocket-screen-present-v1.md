# Home and Sleep presentation in Sync — contract v1

The firmware exposes this interface through `screenPresentation: 1`.
The companion also supports readers without the flag. Earlier local checks
and the original physical test plan are in the
[September hand-off](history/SCREEN_PRESENTATION_HANDOFF.md).

On 2026-12-28, the signed Mac companion 1.8.1 (48) read the saved Home
profile back on X3 and original X4. Auto-save left the presentation idle.
A separate preview request reached `rendered` for the same generation
on each reader. Both used `1.7.0-dev-main-e7d25f8f-waf4c1b04` on Same Wi-Fi.
The tests checked the receipt, then restored the original settings. They
did not measure optical refresh, physical buttons or a Direct connection.

## Why

The companion can save a profile while the reader stays in Sync.
A successful save confirms storage. The reader displays the new profile
when it next paints Pocket Daily. To see the result before leaving Sync,
the user can request a preview of Home or Daily Brief. Card presentation
uses the separate [content display protocol](content-display.md).

## Route

Registered on both Sync profiles next to content presentation, only when the
transfer activity registers the host callbacks. `/api/status` then reports
`screenPresentation: 1`; older firmware omits it, and the app must not call
the routes. Both routes check `deviceID` first (409 on mismatch), accept only
`surface=home` or `surface=brief` and a decimal `generation` (400 otherwise).

- `POST /api/pocket/v1/screen/present?deviceID=<8 upper hex>&surface=<home|brief>&generation=<n>`
  - `generation` is the stored profile generation the app just saved (or
    read); a different stored generation returns 409, and so does `brief`
    while `sleep.mode` is `reader` (there is no Daily Brief to draw).
  - Admission as for content (`admitContentOperation`): 409 while an upload
    owns the reader, 503 when memory is below the request floor or the slot
    cannot be queued. The handler copies surface and generation into the
    activity-owned request and answers 200 with the receipt (`phase: queued`).
    No SD read, font load or allocation happens in the HTTP callback.
- `GET /api/pocket/v1/screen/presentation?deviceID=<id>&surface=<home|brief>&generation=<n>`
  - Read-only receipt, answered without SD access or the render lock, so a
    lost POST response is resolved by reads only. 409 when that surface and
    generation are not the current request (for example, a newer card or
    screen request replaced it).
- Receipt (both routes, 200):
  `{"schema":1,"deviceID":"5B09AF70","surface":"home","generation":7,"phase":"queued","failure":"none","heap":0,"block":0}`
  with `phase` one of `queued`, `rendered`, `failed` and `failure` one of
  `none`, `memory`, `preparation`, `display`; `heap` and `block` are the
  deferred admission sample (0 before it).
  Optional `coverWidth` and `coverHeight` give the pixel dimensions of
  the last Sync cover in the rendered frame. `coverSourceBytes` reports
  its compressed grayscale file size and `coverMaskBytes` reports only
  the matching mask file size (zero if unsaved). Both include headers.
  `coverCacheHit` is true when Sync reused a verified mask. Before rendering
  or without a Sync cover, numbers are zero and the flag is false. Clients
  can ignore these fields and must tolerate their absence.

## Drawing

- One presentation slot shared with content presentation. Queued or drawing
  requests own the slot and reject another request with 503. Once completed
  (rendered or failed), a newer accepted request of either kind replaces it;
  only that latest request has a receipt. This preserves the existing content
  writer gate instead of interrupting a prepared frame or its fonts.
- Preparation runs after HTTP client cleanup on the main task under the
  activity's RenderLock, exactly where `ContentPresentation::service` runs, and
  samples the existing cold admission gates (16 KiB free, 4 KiB largest block)
  outside the request. The gates are not lowered for this feature.
- Inputs, all bounded and released after the paint (one per-paint bundle,
  never activity members):
  - the RAM profile (already resident, < 32 B), rechecked against the
    requested generation at preparation;
  - the stored app glance (`AppGlance::load`, ~788 B), rolled to today like
    the Pocket activity does;
  - the active My cards snapshot through `ContentViewState` (<= 2400 B, the
    same allocation content presentation uses); card images are drawn with the
    existing PBM path (no heap, <= 64 B row scratch);
  - the open book's title and author from `RECENT_BOOKS` and its percent from
    the 7-byte `progress.bin` read;
  - the daily word from the SD learning pack when it is the drawn page: one
    open, the pack header (shape and checksum, not the whole-pack SHA) and
    one record, freed before fonts load; the built-in list only when the pack
    is missing or unreadable, as on the device.
- Sync prepares [grayscale rows](file-formats.md#fitted-covers) before
  starting Wi-Fi. Home and Daily Brief fit those rows to the requested
  rectangle, then apply Atkinson dithering on the final pixel grid.
  The renderer reads each row once and keeps only row-sized buffers.
  When the source is unavailable, a shelf entry can use its existing BMP
  and the open book can use the title card.
- Fonts: text without Hangul, Kana or Han uses the built-in flash fonts. When
  any drawn string needs CJK, the `BoundedUI` PocketSansWorld family is loaded
  once and every drawn string, the header title and "…" are checked in regular
  and bold before the framebuffer is cleared; missing coverage is a
  `preparation` failure. The `Cached` UiCjkFont path is never used here.
- The frame is `PocketDaily::Home::renderHome` or `renderBrief` from
  `src/pocket_daily/home/`, with rows from the shared `homeRowSources`, so it
  uses the same layout engine as the companion's host preview. The device
  applies its own clock style and header time settings. It is painted in portrait (the
  orientation Pocket Daily uses) and the previous orientation is restored.
  The Daily Brief is drawn as a sleep frame without the wake cue; its bottom
  status line says it is a sleep-screen preview and that Back returns to Sync,
  so the panel never claims the reader is powered off while its radio is on.
- On a touch reader, tapping a displayed book on an idle, rendered Home
  preview ends Sync. The teardown restart carries a one-use path key.
  The reader resolves the selected local book and opens its saved position.
  A missing book returns to Home. A pending firmware offer takes priority.
  Taps during painting or transfer are ignored.
- The Home button on a Home preview ends Sync and opens live Pocket Daily
  Home. Back on a Daily Brief or card preview closes that preview and returns
  to the transfer view. A press during drawing waits for the paint to finish.
  RSSI updates do not redraw a preview.
- No new task, server, framebuffer, resident buffer, radio change, reboot or
  Wi-Fi reassociation. A failed paint emits a `failed` receipt, keeps the
  last good panel frame and does not retry.

`rendered` means the display driver call returned, not optical proof.

## Companion behaviour

- Saving an edit leaves screen presentation idle. **Preview on Reader**
  requests the saved Home or Daily Brief, when that is the selected sleep
  mode. The app checks the reader identity, surface and saved generation.
  After the first request it only reads the receipt. It reports success
  once that generation reaches `rendered`.
- Without `screenPresentation` the app says Home and Sleep show when the user
  leaves Sync. Card pages keep using content presentation.
- Button and reading preferences need no presentation: the reader applies
  them immediately (`docs/nearby-sync-v1.md`, companion preferences).

## Acceptance before the app relies on it

- Host tests: controller transitions, generation and identity checks, the
  shared slot with content presentation, fault injection for load, memory,
  font coverage and paint failures (no display call on failure, no retry,
  fonts and writer gate released).
- On X3 using Same Wi-Fi, three consecutive previews in one session must each reach
  `rendered` with the heap and block samples recorded. Back from Daily Brief
  returns to Sync and card presentation still works. From the Home preview,
  Home exits Sync. Measure a separate 30-minute idle period for lasting heap
  loss. Check X4 and direct connection separately.

## Clock readback

While a clock Home preview remains active in Sync, the reader checks for a
minute change and repaints when the server is idle. The companion can read
the receipt without submitting a new presentation. An enrolled QA build
advertises `readerLab: 1` in status and includes `sampledMinute` on a rendered
receipt. Values 0–1439 are minutes since midnight decoded from the four
portrait Flip digits in the framebuffer. Select Flip for that QA check. A missing clock gives −1 and
unrecognizable digits give −2. This check cannot detect panel ghosting.
Clients must accept receipts without that field.

## A4 panel acceptance

On UC8279C, the first Sync preview, a change between Home and Brief, a
new profile generation, and the first Pocket Daily overview paint use two
full refreshes. The first displays the inverse and the second restores the
requested black-and-white frame. A same-generation Home clock tick keeps
the fast refresh. The extra flash is intentional.

To check the physical panel, show Brief with mountain artwork and then
Home with the book and Seoul weather. Wait for both refreshes to finish.
Check the header, the white area around the book and the weather card for
remnants of the mountain or the previous text. A rendered receipt and a
clean framebuffer cannot establish optical acceptance.
