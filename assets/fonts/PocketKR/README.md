# Korean reading fonts

PocketHangul is the offline reader font. The firmware contains a raw DEFLATE
stream and the complete copyright and license notice in OFL.txt. First boot
unpacks the 12 pt 1-bit font into /.fonts/PocketHangul on a writable SD card.
The installer checks byte count and Adler-32 before renaming the temporary file.
Existing installations are preserved. The repertoire includes all 11,172 modern
Hangul syllables, punctuation, Jamo and common chapter numbers. This is not
a complete Hanja or historic Hangul font.

PocketGothic and PocketMyeongjo are 2-bit fonts for the app. Each 12, 14, 16
and 18 pt file is rasterized separately. Every file carries its own notice
after the bitmap payload. The app also includes the notices as text and checks
each file against a SHA-256 manifest before sending it to a reader.

The renamed fonts are derived from Noto Sans KR and Noto Serif KR at weight 500
under SIL OFL 1.1. The generator pins the Google Fonts revision and hashes for
both source fonts and licenses. Rebuild from the firmware root with freetype-py,
numpy and zopfli installed. Normal firmware builds use the checked-in stream.

```sh
python3 scripts/build_korean_fonts.py --app ../pocket-daily
python3 scripts/pack_starter_font.py
python3 -m unittest discover -s scripts -p test_pack_starter_font.py
```

The prior PocketSansKR UI-only family can still be produced with
`scripts/build-pocket-fonts.py`. It is separate from these reading fonts.
