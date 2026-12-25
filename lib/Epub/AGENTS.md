# lib/Epub — cache formats and invalidation

The reader's speed comes from an aggressive SD-side cache. Its correctness rests entirely on
the version byte in each file header: get that wrong and the reader silently deserialises a
stale layout instead of failing loudly.

## Cache structure on SD

**Location**: `.crosspoint/` at the SD card root.

**Layout**: `.crosspoint/epub_<hash>/{book.bin, progress.bin, cover.bmp, html/*.html, sections/*.bin}`

**Hash**: `std::hash<std::string>{}(filepath)` — so a renamed book looks up a different cache directory. The finished-book move
in `EpubReaderActivity.cpp` also attempts to move the cache to preserve progress.

## File format versioning

**Source**: `lib/Epub/Epub/Section.cpp`, `lib/Epub/Epub/BookMetadataCache.cpp`

| File | Version |
|---|---|
| `book.bin` | `BOOK_CACHE_VERSION` in `BookMetadataCache.cpp` (currently **128**, fork-private) |
| `section.bin` — incremental upstream baseline | **44** (CrossPoint 1.6.5) |
| `section.bin` — **this fork** | **144** |

The fork's section format differs from upstream's (incremental trailer, page text offsets); it numbers itself in the **reserved 128–255
range** rather than `upstream + 1`. Upstream keeps incrementing 27→28→…; a
same-numbered-but-different-layout header would defeat the `version != SECTION_FILE_VERSION`
check and feed stale caches to the reader. See the `SECTION_FILE_VERSION` comment in
`Section.cpp`.

v130 adds incremental layout generation. A build writes to `sections/<index>.bin.part`,
commits completed sections atomically, and persists an interrupted build as a fork-private
partial section (version `0xFF`) with its parse watermark. Inflated chapter HTML is retained
under `html/` so reopening or repagination does not repeat ZIP inflation.

**Rules**:
1. **ALWAYS increment the version BEFORE changing binary structure.** Not after, not in the
   same commit as an afterthought — the mismatch is the only thing protecting the reader.
2. Version mismatch → cache auto-invalidated and regenerated. That is the intended mechanism.
3. Document format changes in `docs/file-formats.md`.
4. **Fork rule**: keep the fork's `SECTION_FILE_VERSION` in the **128+ range** (bump within
   it), never onto upstream's line. Upstream-contribution branches use `upstream + 1`
   instead. See the `fork-sync` skill.

v131 keeps the v130 byte layout but changes measurement: invisible codepoints are zero
width, emoji clusters measure once, uncovered glyphs come from the glyph-fallback font or a
missing-glyph mark, and the header's font field is `fontId ^ GfxRenderer::glyphLayoutKey()`
so installing or removing `/.fonts/PocketSymbols` re-lays out cached sections.

v132 lays long paragraphs out in 192-word chunks (bounded word buffers).

v133 starts every page record with a `u32` chapter text offset (`Page::textOffset`, the
page's first character; see docs/reading-progress-v1.md), read by
`Section::getPageTextOffset`/`findPageForTextOffset` straight from the record.

v134 integrates CrossPoint 1.6.5 layout: packed text/link records, character and word
spacing, and a separate visible-text-offset LUT. The raw DOM offset prefix remains
for app sync. Its partial trailer follows the visible-offset LUT and carries tag134.

v135 preserves the v134 byte layout but scales automatic reader-font raster and
metrics to the requested point size. A scale-specific font alias changes the
layout key across sizes; old single-size caches are invalidated.

v136 keeps the bytes unchanged but rebuilds completed and partial layouts that may
contain an ALT fallback from small-entry ZIP inflater allocation failure. Only section
caches are invalidated; metadata, retained HTML and reading-progress files remain.

v137 drops the bilingual view-mode header byte.

v138 keeps the bytes unchanged: built-in reader fonts no longer ship a bold-italic face
(bold-italic falls back to bold, freeing flash for the CrossPoint 2.0 base), so bold-italic
runs measure differently and every section cache is rebuilt.

v139 rebuilds layouts whose reader font was evicted while drawing a chapter title.

v141 rebuilds complex-script line breaks and advances. Record bytes are unchanged.

v142 rebuilds layouts for the CrossPoint 2.1.0 layout fixes: unhyphenated headings (#4442),
closing punctuation kept after dashes and guillemets (#4732), TrueType advances truncated
to 12.4 (#4431) and the status bar added to the bottom margin (#4444). Record bytes are
unchanged.

v143 rebuilds layouts because words are split after dashes (#3883), CSS `text-transform` is
applied to the stored words (#4712), and page offsets count composed accents and dropped
U+FEFF characters. No record fields changed. `CssParser::CSS_CACHE_VERSION` moved from 12 to
the fork-private 128 for the added `text-transform` byte.

v144 rebuilds layouts because `█` and `■` that no installed font covers are drawn as solid
boxes, and `ʻ` (U+02BB) uses the `‘` glyph (#3882, #3891). Record bytes are unchanged.

The next fork-specific finalized format must use `145`, not an upstream version number or
the `0xFF` partial sentinel.

## What else invalidates a cache

1. **Format version changes** (above)
2. **Render settings change** — `SETTINGS.fontFamily`, `fontSize`, `lineSpacing`,
   `extraParagraphSpacing`, `screenMargin`
3. **Viewport dimensions change** — orientation or display resolution
4. **Book path change** — a changed path selects a new directory. Editing bytes in place keeps the same path hash.

## Testing cache invalidation

Exercise the format mismatch with an older cache and verify regeneration before
clearing any files. For a clean layout test, use a test-owned book and remove
only its generated sections if needed. The per-book directory also contains
reading progress, and the wider `.crosspoint/` tree contains reader state.
Preserve existing user data and record which cache the test actually used.
