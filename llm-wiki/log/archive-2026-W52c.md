# llm-wiki Log Archive: 2026-12-25

### 2026-12-25 - Tests pass or fail the same on a busy computer and in a deeper folder

- Three release runs failed on tests alone; the fourth published v0.1.7169. First, three tests whose names were part of their temporary folder passed MAX_PATH in the runner's workspace
  (`tests/running_test_folder.h`, `UNIT_TEST_TEMP_LENGTH`). Then a stress test of another project took every core, and six FG flow scenarios ran into 300 s
  of wall time. Last, four logger tests read a log before its writer thread had written the end of it (`tests/test_logger_role.cpp`).
- Flow scenarios are now judged by processor time (`tools/process_progress.py`): hung after 330 s with less than 1 s of work, looping after 900 s of work.
- Waits for something that has to happen share one hang limit (`tests/hang_limit.h`, `tools/tests/hang_limit.py`) in place of 3 to 30 s each. Waits that
  are meant to expire keep their own number.
- `tools/run_under_load.py` runs a command with two busy processes per logical processor.

### 2026-12-25 - Everything on current releases: MSYS2 with LLVM 23, FFmpeg's dependencies, Streamline, FidelityFX, CI

- 218 MSYS2 packages updated (LLVM 22.1.8 -> 23.1.8, mingw-w64 r302 -> r777, gtest 1.18, Vulkan headers 1.4.370); dependency closure and FFmpeg rebuilt from source.
- Three things broke, all with an upstream answer: libvpl's `wcscpy_s` macro and the split `libc++-runtime` package (`build.py.md`, dependency closure), and
  FFmpeg's use of `VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME` (FFmpeg patch 0012, from the 9.1 branch).
- libc++ 23 includes less of itself: `std::abs`, `std::clamp`, `std::system_error`, `std::array` and `std::back_inserter` now need their own header.
- clang 23 found a real bug: `RunElevatedSetupRole` gave ShellExecute an `lpDirectory` that pointed into a destroyed temporary path.
- The FG SDK step kept old headers and DLLs whatever the pin said; `staged_sdks.json` fixes that. Streamline 2.11.1 -> 2.14.16, FidelityFX 2.2 -> 2.4 (the
  signed DLLs come out of the source archive, there is no prebuilt package any more). The test apps compile against both; no hardware run yet.
- Lint: 154 accepted findings reduced to what is wrong or deliberate (`tools/clang_tidy_baseline.json`). The compiler now checks the hook's log format strings;
  that found a crash in the DirectDraw presentation summary (`regression-testing-and-logging.md`).
- Deliberately older: libvpl 2.17.0 (no MSYS2 source package for 2.18.0 yet), FidelityFX 1.1.4 for Vulkan (another API since), the shader headers in
  `external/fidelityfx` (licence), nv-codec-headers (the encoder API equals the 13.1.15.0 release; later commits only add NVML and CUDA functions).

### 2026-12-25 - The hotspot of GeForce RTX 50 cards, through PawnIO's NVIDIA module

- "NVIDIA dropped the hotspot on RTX 50" was only true for NVAPI. The registers are still there; HWMonitor, HWiNFO and AIDA64 read them since summer 2026.
- Read on the RTX 5070 (driver 621.47, PawnIO 2.2.0) with a stand-alone probe first, then built into the bridge. Mechanism, channels and numbers:
  `overlay-rendering.md`, "GPU hotspot and memory temperature".
- Open: a reading under load, the elevation service path of an installed build, several NVIDIA GPUs.
