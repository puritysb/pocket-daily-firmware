#ifndef POCKET_UI_HOST_H
#define POCKET_UI_HOST_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#define PDUI_NOEXCEPT noexcept
#else
#define PDUI_NOEXCEPT
#endif

typedef struct pdui_context pdui_context;
enum {
  PDUI_OK = 0,
  PDUI_INVALID_ARGUMENT = 1,
  PDUI_INVALID_FONT = 2,
  PDUI_INVALID_CARD = 3,
  PDUI_INVALID_IMAGE = 4,
  PDUI_RENDER_FAILED = 5,
  PDUI_NO_FRAME = 6,
  PDUI_BUFFER_TOO_SMALL = 7,
  PDUI_OUT_OF_MEMORY = 8,
  PDUI_INTERNAL_ERROR = 9
};
// Version 1 content-page API. Physical width must be byte-aligned, dimensions
// 1..2048; orientation: 0 portrait, 1 clockwise, 2 inverted, 3 counterclockwise.
// Font bytes (1..64MiB cpfont v4) are copied on create. Contexts are independent;
// serialize ALL calls (including destroy) on a single context. No OS/network I/O.
// Concurrent calls on different contexts are allowed, but rasterization is
// internally serialized because the production bidi engine shares scratch.
uint32_t pdui_abi_version(void) PDUI_NOEXCEPT;
int32_t pdui_create(uint32_t physical_width, uint32_t physical_height, uint32_t orientation, const uint8_t* font,
                    size_t font_size, pdui_context** output) PDUI_NOEXCEPT;
void pdui_destroy(pdui_context* context) PDUI_NOEXCEPT;

// Fixed-size, NUL-terminated UTF-8 chrome strings supplied by the app's locale.
// No controls or malformed UTF-8. Zero-initialize this structure before filling.
typedef struct {
  int32_t side_padding, top_padding, spacing;
  char empty_title[64];
  char empty_message[192];
  char labels[4][64];
} pdui_content_options;
// card=NULL,size=0 renders the empty state; otherwise the exact512-byte PDCT
// document is validated by the production decoder. Image bytes are the PBM
// referenced by that one card (max32784 bytes); no path is opened. Arguments
// are borrowed only for this synchronous call. Every attempt invalidates the
// previous frame, including invalid arguments; only full success exposes pixels.
int32_t pdui_render_content(pdui_context* context, const uint8_t* card, size_t card_size, const uint8_t* image,
                            size_t image_size, const pdui_content_options* options) PDUI_NOEXCEPT;

// Native physical framebuffer: top-to-bottom rows, MSB-first bits, 0 black and
// 1 white. Orientation describes logical-to-physical mapping, not BMP metadata.
typedef struct {
  uint32_t physical_width, physical_height, row_bytes, byte_count;
  uint32_t logical_width, logical_height, orientation;
} pdui_frame_info;
int32_t pdui_get_frame_info(const pdui_context* context, pdui_frame_info* output) PDUI_NOEXCEPT;
// Copies a successful frame into caller-owned memory. Errors leave it unchanged.
int32_t pdui_copy_frame(const pdui_context* context, uint8_t* output, size_t capacity) PDUI_NOEXCEPT;

// Version 1 additive: Pocket Daily Home and Daily Brief layout previews
// (docs/pocket-profile-v1.md P1-3). The device and this host run the same
// painters; the host supplies representative sample content, English strings,
// a plain header and a hatched cover, so the preview shows the profile's
// placement and order rather than the reader's own data.
// * provider and monitor were retired with the AgentDeck daemon: a profile may
//   still name them, and they never produce a Home page.
typedef struct {
  uint8_t home_items[4];  // 1 reading, 2 my cards, 3 provider*, 4 monitor*, 5 daily word, 6–8 desk clock variants
  // 9 compact clock, 10 landscape clock, 11 shelf, 12 list, 13 calendar, 14 reading dashboard.
  uint8_t home_count;         // 1..4, distinct
  uint8_t daily_word;         // bit 0: daily word; bits 1..5: daily message code
  uint8_t weather;            // 0 bottom, 1 top, 2 off
  uint8_t next_event;         // 0/1
  uint8_t sleep_mode;         // 0 Daily Brief, 1 reader's sleep screen
  uint8_t sleep_sections[4];  // 1..9 sections, 10+ artwork ID when count is one
  uint8_t sleep_count;        // 1..4, distinct
} pdui_profile;
enum {
  PDUI_SAMPLE_BOOK = 1u,
  PDUI_SAMPLE_STUDY = 2u,
  PDUI_SAMPLE_PROVIDER = 4u,  // retired with the AgentDeck daemon: accepted, draws nothing
  PDUI_SAMPLE_WEATHER = 8u,
  PDUI_SAMPLE_EVENTS = 16u,
  PDUI_SAMPLE_USAGE = 32u,  // retired with the AgentDeck daemon: accepted, draws nothing
  PDUI_SAMPLE_ALL = 63u
};
// Home face with the item at `selected` (clamped) in the main panel.
int32_t pdui_render_home(pdui_context* context, const pdui_profile* profile, uint32_t samples,
                         uint32_t selected) PDUI_NOEXCEPT;
// Daily Brief (powered-off sleep frame) sections in profile order.
int32_t pdui_render_brief(pdui_context* context, const pdui_profile* profile, uint32_t samples) PDUI_NOEXCEPT;

// A single sleep section PDUI_SLEEP_ARTWORK_BASE + id previews a catalog
// image. The reader profile endpoint separately stores the full selection.
enum { PDUI_SLEEP_ARTWORK_BASE = 10 };
// Version 1 additive: sleep preferences. Existing render_brief keeps its old
// cover-on, cue-off behavior. options: bit 0 WAKE cue, bit 1 book cover.
// The cue uses the same portrait-anchored painter as the physical reader.
enum {
  PDUI_SLEEP_WAKE_INDICATOR = 1u,
  PDUI_SLEEP_BOOK_COVER = 2u,
  PDUI_SLEEP_ALL = 3u,
  PDUI_SLEEP_FULL_SCREEN_COVER = 4u,
  PDUI_COVER_FILL_AND_BATTERY = 8u,
  // Readers advertising fullScreenSleepCover 3 draw panel-fitted artwork whole. Add to the flag above.
  PDUI_COVER_WHOLE = 16u
};
int32_t pdui_render_sleep_brief(pdui_context* context, const pdui_profile* profile, uint32_t samples,
                                uint32_t options) PDUI_NOEXCEPT;

// Version 1 additive: the companion's own cards ("My cards") for the Home and
// Daily Brief previews. Each entry is one PDCT card (docs/content-card-v1.md)
// and, when the card names an image, its PBM bytes. They replace the sample
// study card until the next call; count 0 clears them. Bytes are copied and
// validated like pdui_render_content; on failure the previous set stays.
typedef struct {
  const uint8_t* card;
  size_t card_size;
  const uint8_t* image;  // NULL when the card has no image
  size_t image_size;
} pdui_card_input;
int32_t pdui_set_cards(pdui_context* context, const pdui_card_input* cards, uint32_t count) PDUI_NOEXCEPT;

// Version 1 additive: the reader's glyph-fallback font (PocketSymbols, see the
// firmware's assets/fonts/PocketSymbols). Glyphs the preview font lacks are
// borrowed from it, as on the reader's normal Home/Sleep screens; the preview
// font then loads in Cached mode like those screens. Bytes (1..64MiB cpfont)
// are copied. font=NULL,size=0 removes it and restores the bounded UI mode.
// A rejected font leaves the previous state unchanged. Invalidates the frame.
int32_t pdui_set_fallback_font(pdui_context* context, const uint8_t* font, size_t size) PDUI_NOEXCEPT;
// Version 1 additive: exact point-in-time canonical Sync Home/Brief preview.
// See docs/layout-inputs-v1.md. All bytes borrowed only for this call. get_info
// leaves output unchanged on failure; render failure invalidates frame readback.
// Fetch verified active reader cards with pdui_set_cards; cards_revision must
// match snapshot metadata. No unsent local draft. Portrait, BoundedUI only.
typedef struct {
  char device_id[9];
  char content_revision[65];
  uint32_t physical_width, physical_height, card_count, sleep_cover;
  uint32_t profile_generation, content_generation, font_point_size;
  char font_family[32];
} pdui_layout_inputs_info;
int32_t pdui_get_layout_inputs_info(const uint8_t* snapshot, size_t snapshot_size,
                                    pdui_layout_inputs_info* output) PDUI_NOEXCEPT;
int32_t pdui_render_reader_home(pdui_context* context, const pdui_profile* profile, const uint8_t* snapshot,
                                size_t snapshot_size, const char* cards_revision) PDUI_NOEXCEPT;
// Pass PDUI_SLEEP_FULL_SCREEN_COVER when the reader advertises that layout,
// independently of the user's PDUI_SLEEP_BOOK_COVER preference. Only those two
// bits are valid. Sync keeps its preview status and never paints a wake cue.
int32_t pdui_render_reader_brief(pdui_context* context, const pdui_profile* profile, const uint8_t* snapshot,
                                 size_t snapshot_size, const char* cards_revision, uint32_t options) PDUI_NOEXCEPT;
// Schema2 immutable existing book cover; no paths exposed. CRC is over BMP bytes.
typedef struct {
  uint32_t schema, key, size, crc;
} pdui_layout_asset_info;
int32_t pdui_get_layout_asset_info(const uint8_t* snapshot, size_t size, pdui_layout_asset_info* output) PDUI_NOEXCEPT;
// Schema5 recent-book assets. Indices 0..3 correspond to the snapshot's bounded
// recent list. Setter copies at most 128KiB; null/0 clears. Rendering verifies
// every supplied size/CRC against the snapshot, rejecting stale or swapped art.
int32_t pdui_get_recent_cover_info(const uint8_t* snapshot, size_t size, uint32_t index,
                                   pdui_layout_asset_info* output) PDUI_NOEXCEPT;
int32_t pdui_set_recent_cover(pdui_context* context, uint32_t index, const uint8_t* bytes, size_t size) PDUI_NOEXCEPT;
// A Sync cover is the 16-byte source header followed by a 16-byte mask header
// and its packed rows. Return the total size for a header or a complete verified
// record, zero on error. The optional records are only used for matching Sync
// layouts. Pass null/null/0 to discard all masks before a new snapshot.
size_t pdui_sync_cover_size(const uint8_t* bytes, size_t size) PDUI_NOEXCEPT;
int32_t pdui_add_sync_cover(pdui_context* context, const pdui_layout_asset_info* asset, const uint8_t* bytes,
                            size_t size) PDUI_NOEXCEPT;
// After an ordinary reader Home render, query its drawable box for the open
// book (slot 0) or shelf (1..4). Zero dimensions mean no image was requested.
// Set a verified 28-byte Home header plus BMP for that slot, or null/0 to clear.
// Sync and sleep never use these images. A different asset or box falls back.
int32_t pdui_get_home_cover_box(const pdui_context* context, uint32_t slot, uint32_t* width,
                                uint32_t* height) PDUI_NOEXCEPT;
int32_t pdui_set_home_cover(pdui_context* context, uint32_t slot, const uint8_t* bytes, size_t size) PDUI_NOEXCEPT;
// Connected snapshot header layout advertised by homeInterfaces >= 5.
int32_t pdui_set_template_headers(pdui_context* context, uint32_t enabled) PDUI_NOEXCEPT;
// Select the presentation advertised by a connected reader. Offline samples use the current layout.
// Physical readers advertise homeNavigation separately to keep revision 7 button geometry.
int32_t pdui_set_more_key(pdui_context* context, uint32_t enabled) PDUI_NOEXCEPT;
// X4 Classic shares X4 geometry and revision, but has two front rockers.
int32_t pdui_set_classic_keys(pdui_context* context, uint32_t enabled) PDUI_NOEXCEPT;
int32_t pdui_set_interface_revision(pdui_context* context, uint32_t revision) PDUI_NOEXCEPT;
// Row in the expanded Home carousel, and YYYYMMDD (0 uses today). Local preview only.
int32_t pdui_set_home_selection(pdui_context* context, uint32_t row, uint32_t date) PDUI_NOEXCEPT;
// Version 1 additive: optional custom Home widget stack (0..4 distinct HomeWidget IDs 1..12).
// Count 0 clears custom widgets and restores the standard Home layout.
int32_t pdui_set_home_widgets(pdui_context* context, const uint8_t* widgets, uint32_t count) PDUI_NOEXCEPT;
// Actual Home (surface0) or powered-off Brief (surface1), includes real cover,
// localized asleep/wake labels and requested wake cue. Pass PDUI_SLEEP_FULL_SCREEN_COVER only for readers advertising
// it.
int32_t pdui_render_reader_device(pdui_context* context, const pdui_profile* profile, const uint8_t* snapshot,
                                  size_t size, const char* revision, uint32_t surface, uint32_t options,
                                  const uint8_t* cover, size_t cover_size) PDUI_NOEXCEPT;
#ifdef __cplusplus
}
#endif
#undef PDUI_NOEXCEPT
#endif
