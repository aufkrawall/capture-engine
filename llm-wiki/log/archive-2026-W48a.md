# llm-wiki Log — Archive 2026-W48a

### 2026-11-24 - FFmpeg 9.1 stable pin and release-gate robustness

- Upstream released FFmpeg 9.1 as annotated tag `n9.1` (`9d106a4c...`), peeling to commit
  `74e4393595cf2b5857f0da925c4e0dd74ea306e5` with tree `eed36c7cb77a542a4dcbda4805fafeec0ade05e7`.
  Both `git.ffmpeg.org` and `github.com/FFmpeg/FFmpeg` report the same tag object and peeled commit.
  The release source contains `AAC_CODER_NMR` and the `aac_nmr_speed` encoder option.
- Replaced the pre-release `fb306509...` pin with `n9.1`. All seven CE FFmpeg patches apply in order, the
  clean source build records commit `74e43935`, the bundled `avcodec-ce-63.dll` reports ProductVersion
  `n9.1` (file version `63.24.100`), and the full native/Python suite passes. Focused evidence:
  `AudioEncoderContractTest`, `AacNmrRuntimeTest`, and `AacNmrBudgetTest` (15/15).
- Release run `45309314055` failed at the final ratchet because three GPU-load test argument comments
  named the wrong parameters; its fatal lint exit also raced concurrent packaging and produced an
  interpreter-shutdown error. Commit `8be40e7b` fixed the labels, refreshed the full clang-tidy scope,
  and drains packaging before re-raising the lint exit. Run `45316494885` was cancelled when the
  FFmpeg-stable requirement landed; neither failed/cancelled run created a tag or GitHub release.
- Release run `45321475462` passed the source build, sanitizer, unit, flow, Python and lint gates but
  failed corresponding-source packaging because it compared checkout HEAD (`74e43935...`) to the tag
  string `n9.1`. `build_corresponding_source.py` now peels commit/tag refs to the expected commit before
  checking HEAD; the compatible manifest records both `n9.1` and `74e43935...`. Real staging of all
  11,105 files and all seven patches passed.
- Release run `45326642405` succeeded in 43m31s on commit `f507bf31` and published non-draft,
  non-prerelease `v0.1.7162` with all six assets. `gh attestation verify` passed every asset against
  `release-stable.yml`, `refs/heads/main`, and source commit `f507bf31`; the downloaded product's
  `avcodec-ce-63.dll` reports ProductVersion `n9.1`, and the corresponding-source manifest records
  `n9.1` plus commit `74e43935...`.
- The first post-release promotion exposed that `manage_changelog.py` flattened nested release bullets
  through its validation parser. Extraction now returns each section body verbatim (minus only the
  `Changes since` baseline line), with regression coverage for nested detail; the live changelog and
  GitHub release notes were regenerated from the preserved structure.
