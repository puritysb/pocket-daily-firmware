# Reader tools v1: quotes and Sticky questions

Firmware built with `POCKET_READER_TOOLS` (every release environment since
2026-12-13) lets a reader keep quotes and, on Sticky, ask a question. The
Pocket Daily app collects them only in the paired private Sync session
(`Profile::POCKET_SYNC`): the reader's temporary Wi-Fi network is protected by
the passkey agreed over Bluetooth pairing, so only the paired Apple device can
reach these routes. Shared-Wi-Fi sessions (`COMPANION`) and browser profiles do
not register them and do not report the status fields below.

Every route requires `deviceID` (the reader's 8-hex identity from
`/api/status`) and refuses work during a file transfer (409) or when heap is
low (503).

## Status

`GET /api/status` adds `"clippings": 1` on every model and `"stickyAi": 1` on
Sticky, in the private Sync profile only.

## Quotes

- Saved by selecting text in the EPUB reader. Stored as NDJSON in
  `/clippings/highlights.jsonl`, one object per line, at most 2,048 bytes:
  `id`, `book` (SD path), `digest`, `title`, `author`, `text`, `xpointer`,
  `spine`, `page`, `percent`, `createdAt` (UTC seconds or 0).
- `GET /api/pocket/v1/clippings?deviceID=` streams the file
  (`application/x-ndjson`); an absent file returns an empty 200.
- `POST /api/pocket/v1/clippings/delete?deviceID=&id=` removes one entry.
- The app keeps its own copy, matches books by `digest` then title, and never
  deletes quotes on the reader. A quote removed in the app is remembered by ID
  and not re-imported.

## Sticky questions

- The reader records voice (16-bit mono WAV at `/ai/voice.wav`) only after the
  person starts recording on the Sticky AI screen, until they stop it or the
  length limit is reached. In a book it adds
  title, author, progress, the selected text and an excerpt of the current page.
  One request is pending at a time in `/ai/pending.json`.
- `GET /api/pocket/v1/ai/pending?deviceID=`: 204 when nothing is pending,
  otherwise JSON `id`, `mode` (`general` or `book`), `prompt` (≤512 bytes),
  `hasAudio`, `audioBytes`, `bookPath`, `bookDigest`, `bookTitle`,
  `bookAuthor`, `xpointer`, `selectedText`, `pageExcerpt` (≤1,024 bytes),
  `spine`, `page`, `percent`, `createdAt`.
- `GET /api/pocket/v1/ai/audio?deviceID=` returns the WAV, 404 when absent.
- `POST /api/pocket/v1/ai/answer?deviceID=` with JSON `id`, `question`,
  `answer` (≤4,096 bytes), `model`, `answeredAt` saves `/ai/latest.json`,
  appends `/ai/history.jsonl` and clears the matching request and recording.

The app answers only after the person chooses how: BookAI after reviewing the
text and continuing with Apple (a recording is first transcribed on the Apple
device and is not uploaded), Apple Intelligence on the device, or, if they
turned it on, automatically with their own OpenAI key, which also sends the
recording to OpenAI for transcription. A dismissed
question is answered with a short notice so the reader stops waiting. See the
app's `Sources/AI/StickyAIAgent.swift` and `Services/BookAI/README.md`.
