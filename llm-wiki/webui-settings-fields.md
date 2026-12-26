# The fields of the settings pages (web UI)

Last verified: 2026-12-26 against the sources named here. `webui.md` carries the pages around them.

## Why

A user could not tell whether `125` or `125Mbps`, `16` or `16-bit` was right. The old text boxes showed the settings
file's spelling, and a wrong guess failed in silence:

- `Video.bitrate=125` means 125 **bits** per second (`ParseBitrateString`); `50M` and `12.5Mbps` make the encoder setup
  fail, although the replay estimate on the page accepted them.
- `Audio.bit_depth=16-bit` is logged and becomes 24-bit (`ResolveAudioBitDepth`); `sample_rate=48 kHz` becomes 48000
  without a word (`ParseSampleRateOr`).

## Rules

- A person never types a word the runtime reserves (`auto`, `default`, `off`) and never a unit. Fixed values are a
  `select`; "a word or a value" is a `choice` (the words plus **Custom**, whose field is there only while it is used).
- A number field shows its unit beside it and understands the unit typed behind the number; it is tidied on blur.
- Help says what a setting does, not how to spell it. The sentence under the row says what is wrong with a value.
- A row does not offer a word the codec it waits for cannot deliver: `Audio.bit_depth` leaves 32-bit out while ALAC is
  chosen (it records 24 whatever it is asked for), and a settings file that already holds `32` keeps its value with the
  sentence that says what is written instead. The layout states both under `depends_on.omit`
  (`frontend/webui/webui_layout.cpp`), so the sentence sits beside the word it explains rather than in a second place.
- The same for a word the encoder lacks: `Video.rate_control` states the modes of each encoder family in the layout's
  `encoder_values` (NVENC 4, AMF 8, Quick Sync 6). The engine refuses any other mode: with a named encoder the recording
  does not start, with `auto` the vendor encoder is passed over (`plan` in the probe trail) and WMF records instead.
  With `auto` and two vendors' cards only the modes both have are offered; without an encoder list all are. A family
  with an empty list (WMF, which has `[MediaFoundation] rate_control`) does not read the setting: its row is hidden, and
  a row that waits for it (`Video.max_bitrate`, which WMF does read) no longer does. A new mode in the engine needs the
  layout too; `EachEncoderIsOfferedTheRateControlsItHas` compares the lists with `BuildEncoderOptionPlan`.
- A row that would change nothing is hidden, not explained: `VideoScaling.quality` and `sharpness` need
  `VideoScaling.enabled` (the schema's `depends_on`) and a size other than `native` (the layout's, with `except`, because
  a size can be any WxH). Both conditions have to hold, and values compare the way the loader reads them
  (`holds` in `js/row_binding.js`), so `enabled=on` in a file shows the rows too.
- The file's spelling does not change: the page still writes `125Mbps` (`12500kbps` for 12.5, because the encoder takes
  whole numbers only). A bare `125` in the file keeps its meaning and is flagged.

## Where it lives

- `js/value_formats.js` (no DOM) owns every spelling: `toField`/`toStored` for numbers, `wordFor` for words,
  `omittedWords`/`omitNote` for a word a codec has no mode for, `check` for the sentence, `describe` for the review.
  Each rule names the runtime parser it follows; change them together.
- `layout/settings_layout.json` picks per row: `format` (list in `webui_layout.cpp`), `unit`, `min`/`max`/`step`,
  `start` (where Custom begins), a `depends_on` of its own for keys the schema describes under another section
  (`Audio.bit_depth` is `SystemAudio.bit_depth` there), whose `omit` withholds a word from the list and carries the
  sentence a file that already holds it gets, `encoder_values` (rules in `js/encoder_rows.js`), and `value_labels` as a
  name from the document's `value_sets`.
- `load_note` in a row: what the setting costs the graphics card, shown in amber under the row while its value is known and
  none of the note's `off`. For NVENC, multi-pass, temporal AQ, lookahead and B-frames have one, each saying what was measured
  beside a game that fills the GPU (`nvenc-encoding.md`, "A game that fills the GPU"). Spatial AQ has none: CE computes it
  and it costs no frames. AMD's `spatial_aq` has none: without pre-analysis it is the
  encoder's own (VBAQ/CAQ). A default must never carry its own note (`OptionsThatLoadTheGpuSaySoWhileTheyAreOn`).
- `Video.max_bitrate` is a basic row and hidden for the rate controls that ignore it (CBR, CQP, HQCBR, ICQ).
- `js/pending_changes.js` `problems()` keeps an edit that `check` rejects from being applied, in every scope; the apply
  bar names it, because it may sit on another page.

## Traps

- `check(row, text, entry, edited)`: a text already in the file is read like the loader reads it (empty is the default,
  `on` is Automatic, 0 below the minimum is Off); an edit is literal, so a cleared Custom field is not "Automatic".
  A value that is wrong in the file is flagged but never blocks other edits.
- A script object lists index-like keys first, so `{"default":..,"16":..}` would show Automatic last: use `wordsOf`.
- While the Custom field has the focus it stays open, even when the text passes through a word ("0" on the way to "0.5").
- `.choice` is the Games page's card class; this widget's is `.own-value`. The stylesheets share one namespace.

## Tests

`tests/test_webui_settings_fields.cpp` (layout rules against the schema, the encoder reads what the page writes),
`tools/tests/test_webui_value_formats.py` (the rules under node over the shipped layout; the gate's `webui_rules` step), and
`test_8n`/`test_8p`/`test_8p3` in `tools/tests/webui_settings_steps.py` (a real browser).

## Open

Not yet used in an installed build. On the Overlay page the control column takes 360 px beside the preview, which leaves
67 px for the words at a window width of 1280 px; that is older than these fields.
