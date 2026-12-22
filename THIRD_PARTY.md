# Third-Party Components

PitchLab as a whole is licensed under **AGPLv3** (see [`LICENSE`](LICENSE)). All bundled and submodule third-party components use AGPLv3-compatible licenses (ISC, MIT, BSD-3-Clause, WOL). Copyright and license headers in source files remain intact.

## 1. Component Overview

| Component | License | Copyright Holder | Location / Source | Usage |
|---|---|---|---|---|
| DISTRHO Plugin Framework (DPF) | **ISC** | DISTRHO / falkTX | `third_party/DPF` (git submodule) | Host adapter for CLAP, LV2, VST3, and Standalone (`hosts/dpf`), including plugin metadata, parameters, state, and OpenGL windowing. |
| Dear ImGui | **MIT** | Omar Cornut and contributors | `third_party/imgui` (git submodule) | Immediate-mode GUI for the DPF plugin interface (`hosts/dpf`). Compiled only into the host adapter, never into the C11 core. |
| Bernsee / SMB Pitch Shifting template | **WOL** (Wide Open License) | Stephan M. Bernsee (1999–2015) | http://blogs.zynaptiq.com/bernsee/pitch-shifting-using-the-ft/ | Algorithmic template for `src/dsp/sparta_pitch_shift.c`. Full WOL notice and link are preserved verbatim in the file header. |
| KissFFT | **BSD-3-Clause** | Mark Borgerding, KissFFT contributors | `third_party/kissfft/` (vendored from SAF's `framework/resources/kissFFT/`, includes `COPYING.txt`) | Production FFT backend, wrapped by `src/dsp/pl_fft.c`. Zero SAF link dependency. |
| md_malloc | **MIT** | Leo McCormack | `third_party/md_malloc/` (vendored from SAF's `framework/resources/md_malloc/`, includes `LICENSE`) | `malloc1d`/`calloc2d`/`FLATTEN2D` helpers used by the engine/codec. Zero SAF link dependency. |

## 2. Vendored File Inventory

Verified against `third_party/`:

| File | License | License Evidence | Notes |
|---|---|---|---|
| `third_party/kissfft/kiss_fft.c` | BSD-3-Clause | `third_party/kissfft/COPYING.txt` | Header preserved verbatim |
| `third_party/kissfft/kiss_fft.h` | BSD-3-Clause | ditto | Header preserved verbatim |
| `third_party/kissfft/kiss_fftr.c` | BSD-3-Clause | ditto | Header preserved verbatim |
| `third_party/kissfft/kiss_fftr.h` | BSD-3-Clause | ditto | Header preserved verbatim |
| `third_party/kissfft/_kiss_fft_guts.h` | BSD-3-Clause | ditto | Header preserved verbatim |
| `third_party/kissfft/COPYING.txt` | BSD-3-Clause text | — | SPDX `BSD-3-Clause` |
| `third_party/md_malloc/md_malloc.c` | MIT | `third_party/md_malloc/LICENSE` | Header preserved verbatim |
| `third_party/md_malloc/md_malloc.h` | MIT | ditto | Header preserved verbatim |
| `third_party/md_malloc/LICENSE` | MIT text | — | Copyright 2019 Leo McCormack |
| `src/dsp/sparta_pitch_shift.c/.h` | ISC (Leo McCormack, 2019) + WOL (Bernsee) | File header | Full ISC and WOL notices preserved |
| `src/dsp/pitch_shifter_codec.c/.h` | ISC (Leo McCormack, 2020) | File header | Full ISC notice preserved |
| `src/dsp/pl_compat.h` | ISC derivative | Header / derived from SAF (ISC) | Type/macro compatibility layer |
| `src/dsp/pl_fft.c/.h` | AGPLv3 (project code) | — | Thin KissFFT adapter |

> Note: `md_malloc` is **MIT**-licensed (as stated in `third_party/md_malloc/LICENSE` and the file headers), not ISC. MIT is permissive and fully compatible with AGPLv3.

## 3. Decoupling from SAF

- PitchLab has **no** dependency on SAF, OpenBLAS, or LAPACKE. The engine uses vendored KissFFT via `src/dsp/pl_fft.c` and compatibility definitions from `src/dsp/pl_compat.h`.
- Only the two permissively licensed vendored helper directories (`third_party/kissfft/`, `third_party/md_malloc/`) and the ISC/WOL-licensed DSP sources (`src/dsp/sparta_pitch_shift.{c,h}`, `src/dsp/pitch_shifter_codec.{c,h}`, `src/dsp/pl_compat.h`) remain in the repository. No other SPARTA GPL files (`PluginProcessorBase`, `ParameterManager`, `SPARTALookAndFeel`) are included.

## 4. Binary Distribution

PitchLab as a whole is distributed under **AGPLv3** (see [`LICENSE`](LICENSE)). If you distribute binaries, you must make the full corresponding source code available. Plugin metadata (LV2/VST3/CLAP) declares `AGPL-3.0-or-later`.
