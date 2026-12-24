# Reader capabilities v1

What a Pocket Daily reader tells the companion about its own hardware, so one app
can use each model fully. Added 2026-12-23. The app side is in
`pocket-daily/docs/READER_CAPABILITIES.md`.

## Rules

- A key's presence is the capability. A companion never infers a control from the
  model name, and never sends a preference key that GET did not return.
- `/api/status` carries facts about the unit. `/api/pocket/v1/preferences` carries
  settings. Both are limited to the Sync profiles (`COMPANION`, `POCKET_SYNC`).
- Older firmware omits every key below. Older companions ignore them.

## Status facts

| Key | Boards | Meaning |
| --- | --- | --- |
| `batteryPercent` | all | 0–100. Omitted when the gauge does not answer; never a false 0 |
| `externalPower` | all | 1 while USB power is detected |
| `frontlight` | ESP32-S3 only | 0 none, 1 brightness, 2 brightness and warmth. Probed at boot |
| `vectorFonts` | ESP32-S3 only, `COMPANION` | 1: reads `.ttf`/`.otf` families from `/.fonts/<family>/` |
| `uploadStreamMaxWindow` | ESP32-S3 only | largest `Window` the port-82 stream accepts, in bytes (32768) |

`eego_a4` with `frontlight: 0` is an A4 Lite. The A4 Frontlight and A4 Lite share
one image and one device name, so updates still use `eego_a4`.

`/api/fonts` reports `sizes: [0]` for a vector family: every size is available. A
family folder that holds any `.cpfont` file ignores its vector files.

## Preference keys

| Key | Range | Present when |
| --- | --- | --- |
| `frontlightOn` | 0..1 | a light was found |
| `frontlightBrightness` | 0..100 | a light was found |
| `frontlightWarmth` | 0 cool .. 100 warm | the light has two colours |
| `frontlightRestoreOnWake` | 0..1 | a light was found |
| `tiltPageTurn` | 0 off, 1 normal, 2 inverted | a motion sensor was found |

GET reports the live light state. A successful POST changes the light at once. If
saving fails, nothing changes. A key for absent hardware is ignored like an unknown
key. The light is often changed on the reader itself, so a companion should send only
the light keys that its user changed.

## Boards

| Board | Models | External RAM | Upload window | Bluetooth wake |
| --- | --- | --- | --- | --- |
| `x4` (ESP32-C3) | X3, X4 | no | 4 KiB, paced by the app | yes |
| `x4c`, `x4pro`, `sticky`, `eego_a4` (ESP32-S3) | X4 Classic, X4 Pro, Sticky, A4 Frontlight, A4 Lite | 8 MB | up to 32 KiB | no |

The larger window needs no extra memory: the receiver still writes 4 KiB blocks from
its one staging buffer and acknowledges once per window.

## Evidence

Host tests cover parsing, limits and windows. Simulators cover the endpoints on every
model. The light, tilt, battery and 32 KiB window have not been measured on physical
readers; there is no X4 Classic or A4 Lite unit to test.
