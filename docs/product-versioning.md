# Pocket Daily firmware versions

The first stable release was 1.0.0. The 0.x series was never published.

- Stable tags use `pocket-v<version>`. The release workflow publishes the
  approved production images from a successful main CI run. The app and
  reader use GitHub's latest stable release.
- Beta tags use `pocket-v<version>-beta.<number>`. The workflow builds all five
  images using the production profiles and verifies their exact embedded
  version, chip, board, slot and image digest. Only the app's beta channel
  offers prereleases. Run `python3 scripts/build_beta.py pocket-v1.7.0-beta.2`
  to exercise the build locally without publishing.
- Development builds carry a `-dev-` suffix. When a stable release has the
  same numeric version, the app and reader offer it over a suffixed beta,
  RC or development build.

Each published release gets a new version; one version is never reused for a
different image. Do not publish `1.0.0-beta.*`: the companion treats those
names as retired lineage-1 test releases and never offers them.

The current source baseline is CrossPoint **2.1.0**
(`67cd59b8ee37008f0d766fd36ee4be4cebf0fb50`). The pinned FreeInk SDK and
selected upstream ports are tracked independently in Git. Product versions
describe the Pocket Daily release and never claim to be a CrossPoint release
number. `/api/status` reports `firmwareLineage` and `crossPointBase: "2.1.0"`.
About shows the CrossPoint base.

## Display

Screens never show the raw embedded string. Settings and About use
`FirmwareIdentity::displayVersion`, marked as Pocket Daily so a version never
reads as a stock CrossPoint one:

| Image | Embedded version (`/api/status`, updater, tag check) | Shown |
| --- | --- | --- |
| Release | `1.0.0` | `Pocket 1.0.0` |
| Developer build | `1.0.0-dev-<branch>-<commit>[-w<worktree>]` | `Pocket 1.0.0 dev <commit>` |

## Lineage

Version numbers alone do not order the series, so the firmware reports a
lineage (`src/pocket_daily/FirmwareIdentity.h`):

| `firmwareLineage` | Images | Notes |
| --- | --- | --- |
| absent | `1.6.6`, `1.7.0-beta.1`–`.4` | old public test images, tags `v…` |
| 1 | `1.0.0-beta.1`, early `1.0.0-dev-*` | built before the series was reset |
| 2 | `1.0.0` and up, current developer builds | current series; numeric comparison applies |

A reader on lineage 2 compares `pocket-v<version>` tags numerically
(`FirmwareVersion::isNewerStable`): `1.0.0` sees `pocket-v1.0.1` and
`pocket-v1.1.0` as updates, and reports "no update"
when a successful HTTPS check finds its own version at `/releases/latest`.
This comparison does not establish TLS availability: X3's current native
HTTPS path is memory-limited; see the supported update scope below. Tags without the
`pocket-v` prefix (the historical `v1.6.6`) are never offered.

Readers on lineage 1 or without a lineage migrate once through the companion
(**Update reader**) or the documented manual staging path; their built-in
updater cannot be changed retroactively. `1.0.0` reports lineage 2, which keeps
it distinguishable from the lineage 1 `1.0.0-beta.*` builds.

## Tags

- `pocket-v<version>`: a release, marked latest. The embedded version omits
  `pocket-v` (`pocket-v1.0.0` embeds `1.0.0`). This is the only published tag
  shape for stable releases. The beta suffix is reserved for prereleases.
- Old `v1.6.6`, `v1.7.0-beta.1`–`.4` and `pocket-v1.0.0-beta.1` remain as
  historical test releases; their tag names and assets must not be reused.
  The companion ignores the retired `pocket-v1.0.0-beta.*` tags.

Local `firmware/LATEST_BUILD.txt` and versioned staging copies use the
embedded image version, including development suffixes
(`1.0.0-dev-<branch>-<sha>-w<fingerprint>`). Verify the manifest and SHA-256 of
`update.bin` before installing a local image.

## Companion update checks

As of 2026-12-26, X3 and original X4 have stable 1.3.0 and beta 1.7.0-beta.1.
The three S3 development images attached to beta.1 were withdrawn because
their embedded versions differed from the release tag.

For each supported board, supply exactly one asset with the expected name,
the matching GitHub tag download URL, a bounded positive size and a GitHub
`sha256:` digest. The companion validates the bytes, board and embedded version.
It distinguishes X3 and original X4 as targets even though they share one image.
Both A4 variants use one reported board. A missing optional image disables its
board. The companion never substitutes the C3 image for an S3 reader.

The app checks an offer when preparing it for a connected reader and again
against fresh status before uploading a prepared file. An unknown lineage or
unreadable version blocks the transfer. For current readers, beta numbers must
increase and a stable build can replace a prerelease of the same number.
The app applies the numbering reset only to the early lineage 1 builds above
and to unlabelled `1.6.6`, `1.7.0-beta.1` through `.4` and `1.7.0-dev-*`.

CrossPoint 1.3.0 or later uses a separate SD copy with explicit approval and
read-back verification. On either path the user confirms on the reader.
An SD receipt proves publication. To confirm installation automatically, the
app requires the same device ID, model and exact target version in a live
Pocket Daily status response. If the old firmware supplied no ID, check the
version on the original reader. See the companion's `docs/OOBE.md` and
`docs/TRANSFERS.md`.

## Supported update scope for 1.0.0

Both X3 and X4 use the companion to download and validate firmware, stage it
on SD over Same Wi-Fi or Direct, and request installation through the reader's
own confirmation. Download before Direct connection; verify installation by
the same reader identity and reported version after reconnecting. SD recovery
with a previous compatible image remains required.

X3 reader-native HTTPS checking/downloading is unsupported in the current 1.0.0
scope because its stock TLS buffers exceed available memory. Its memory-failure
message and companion guidance must be verified, and recorded separately from
the successful companion/SD path. X4's certificate-verified native HTTPS check
and installation remain required. Neither model may silently install after
staging. Model-specific error, cancellation, validation and recovery criteria
are in [the release checklist](release-checklist.md).

## What a release still requires

A release is offered to every reader on lineage 2 and to every companion
on the stable channel, so it is not a private test build. Before tagging:
CI green on `main` for the tagged commit, and the exact release image
installed and exercised on an X3 and an X4 as far as
[the release checklist](release-checklist.md) lists for a development release,
including pre-tag model-specific update/recovery gates. Candidate identity, app
build, tester/date and physical results remain required even for 1.0.0. Checks
that require the new official release endpoint remain pending until publication:
the released image must match the tested hash, app release discovery must work,
and X4 must pass native OTA and the same-version no-update check before final
release sign-off.

`1.0.0` requires the full checklist with both device rows signed off against
the commit and image SHA-256, within the supported update scope above. Record
X3 native-HTTPS failure and companion guidance, and verify its companion/SD
installation and recovery path. X4 native HTTPS remains required. A host build
or staging an image does not sign off a device.
