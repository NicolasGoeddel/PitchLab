# Third-Party-Komponenten

Dieses Projekt steht insgesamt unter **AGPLv3** (siehe [`LICENSE`](LICENSE)); die
verwendeten Fremdkomponenten (ISC, MIT, BSD-3-Clause, WOL) sind mit dieser Lizenz
kompatibel. Die folgenden Komponenten werden verwendet oder als Quellcode
übernommen. Die jeweiligen Copyright- und Lizenzhinweise in den Quelldateien
bleiben unverändert.

## 1. Verwendete Komponenten (Lizenzübersicht)

| Komponente | Lizenz | Copyright-Inhaber | Quelle | Was übernommen / verwendet |
|---|---|---|---|---|
| DISTRHO Plugin Framework (DPF) | **ISC** | DISTRHO / falkTX | `third_party/DPF` (git-Submodul, Zweig `main`) | Host-Adapter für CLAP, LV2, VST3 und Standalone (`hosts/dpf`) inklusive Plugin-Beschreibung, Parametern, State und OpenGL-Fenster. Ersetzt den früheren JUCE-Wrapper vollständig. |
| Dear ImGui | **MIT** | Omar Cornut und Mitwirkende | `third_party/imgui` (git-Submodul) | Sofortmodus-GUI der DPF-Bedienoberfläche (`hosts/dpf`). Wird nur im Host-Adapter gebaut, nie im C11-Kern. |
| Spatial Audio Framework (`saf_utility_pitch`) Original | **ISC** | Leo McCormack | `third_party/Spatial_Audio_Framework` (git-Submodul), `framework/modules/saf_utilities/saf_utility_pitch.c` | Vorlage für die Pitch-Shift-Engine. Die im Projekt verwendete Fassung ist die gehärtete SPARTA-Kopie. SAF wird nur als Test-Referenz-Backend gebaut. |
| Bernsee / SMB Pitch-Shifting-Vorlage | **WOL** (Wide Open License) | Stephan M. Bernsee (1999–2015) | http://blogs.zynaptiq.com/bernsee/pitch-shifting-using-the-ft/ | Algorithmische Vorlage (`sparta_pitch_shift.c`). Der vollständige WOL-Block inkl. Zynaptiq-Link steht unverändert im Dateikopf. WOL verlangt Copyright *und* Lizenz in allen Quellkopien. |
| KissFFT | **BSD-3-Clause** | Mark Borgerding, KissFFT contributors | Kopiert aus `../SDKs/Spatial_Audio_Framework/framework/resources/kissFFT/` nach `third_party/kissfft/` (inkl. `COPYING.txt`) | FFT-Backend. Seit P2 **vendored** (`kiss_fft.c/.h`, `kiss_fftr.c/.h`, `_kiss_fft_guts.h`, `COPYING.txt`) und über den lokalen Adapter `src/dsp/pl_fft.c` eingebunden. Kein SAF-Link mehr. |
| md_malloc | **MIT** (siehe Hinweis unten) | Leo McCormack | Kopiert aus `../SDKs/Spatial_Audio_Framework/framework/resources/md_malloc/` nach `third_party/md_malloc/` (inkl. `LICENSE`) | `malloc1d`/`calloc2d`/`FLATTEN2D` für die Engine/den Codec. Seit P2 **vendored**; kein SAF-Link mehr. |
| SPARTA-Repository (Herkunftsprojekt) | **GPLv3** (Repo insgesamt) | Leo McCormack / SPARTA | `third_party/sparta_pitch_shifter/` (Vendorkopie der Test-Referenz) | Die beiden übernommenen DSP-Dateien tragen im Dateikopf **ISC** (siehe §2). Das Repo als Ganzes ist GPLv3; für die Kopien gilt der jeweilige Dateikopf. Es wurden keine weiteren SPARTA-GPL-Dateien (`PluginProcessorBase`, `ParameterManager`, `SPARTALookAndFeel`) übernommen. |

## 2. Vollständige Datei-Inventur der vendorten Quellen

Abgleich mit den tatsächlich im Repo liegenden Dateien (P7-Prüfung,
2026-11-03):

| Datei | Lizenz | Lizenzbeleg im Repo | Status |
|---|---|---|---|
| `third_party/kissfft/kiss_fft.c` | BSD-3-Clause | `third_party/kissfft/COPYING.txt` | vorhanden, Header unverändert |
| `third_party/kissfft/kiss_fft.h` | BSD-3-Clause | dito | vorhanden |
| `third_party/kissfft/kiss_fftr.c` | BSD-3-Clause | dito | vorhanden |
| `third_party/kissfft/kiss_fftr.h` | BSD-3-Clause | dito | vorhanden |
| `third_party/kissfft/_kiss_fft_guts.h` | BSD-3-Clause | dito | vorhanden |
| `third_party/kissfft/COPYING.txt` | BSD-3-Clause-Text | — | **vorhanden** (SPDX `BSD-3-Clause`) |
| `third_party/md_malloc/md_malloc.c` | MIT | `third_party/md_malloc/LICENSE` | vorhanden, Header unverändert |
| `third_party/md_malloc/md_malloc.h` | MIT | dito | vorhanden |
| `third_party/md_malloc/LICENSE` | MIT-Text | — | **vorhanden** (`MIT License`, Copyright 2019 Leo McCormack) |
| `src/dsp/sparta_pitch_shift.c/.h` | **ISC** (Leo McCormack, 2019) **+ WOL** (Bernsee) | Dateikopf | vollständige ISC- und WOL-Blöcke inkl. Zynaptiq-Link unverändert |
| `third_party/sparta_pitch_shifter/sparta_pitch_shift.c/.h` | **ISC** (Leo McCormack, 2019) **+ WOL** (Bernsee) | Dateikopf | byte-gleiche Vendorkopie der SPARTA-Originalquelle für den A/B-Null-Test (`ab_null`); keine Änderungen |
| `src/dsp/pitch_shifter_codec.c/.h` | **ISC** (Leo McCormack, 2020) | Dateikopf | vollständiger ISC-Block unverändert |
| `src/dsp/pl_compat.h` | ISC-Ableitung | Dateikopf/Herkunft SAF-Header (ISC) | Definitionen 1:1 aus SAF (ISC) übernommen |
| `src/dsp/pl_fft.c/.h` | Projekt-Code (AGPLv3) | — | dünner KissFFT-Adapter, kein Fremdcode |
| `src/analysis/*.c`, `src/midi/*.c`, `src/dsp/pl_voice_pool.c`, `src/dsp/pl_poly_engine.c` | Projekt-Code (AGPLv3) | — | Eigenentwicklung P3–P6 |

**Befund/Korrektur (P7):** `md_malloc` ist **MIT** lizenziert (nicht ISC, wie in
früheren Fassungen dieses Dokuments stand). Der Lizenztext
(`third_party/md_malloc/LICENSE`) und der Dateikopf von `md_malloc.c/.h` sind
eindeutig MIT. Die Angabe wurde hier korrigiert; die Lizenz ist mit AGPLv3
kompatibel (MIT ist permissiv), es ändert sich nichts an der Weitergabe.

## 3. Hinweise zur P2-Entkopplung

- Seit Meilenstein P2 wird **kein SAF-Modul** mehr gebaut oder gelinkt
  (weder `saf` noch `openblas`/`lapacke`). Die Engine/der Codec laufen gegen
  die vendorte KissFFT über `pl_fft.c`; die benötigten Typen/Makros liefert
  `src/dsp/pl_compat.h`.
- Die Definitionen in `pl_compat.h` sind 1:1 aus den SAF-Headern (ISC)
  übernommen, damit sich das numerische Verhalten nicht ändert.
- SAF wird **ausschließlich im Testtarget** (`tests/CMakeLists.txt`, nur bei
  `PL_BUILD_TESTS=ON`) als Referenz-Backend für den A/B-Null-Test
  (`saf_fft_*` vs. `pl_fft_*`) gebaut. Es gelangt nicht in die
  Produktionsartefakte.
- SAF liegt als git-Submodul unter `third_party/Spatial_Audio_Framework` und
  wird mit `git submodule update --init --recursive` geholt. Das Submodul
  bleibt unverändert.
- Die SPARTA-Referenzquelle für den A/B-Null-Test liegt als byte-gleiche
  Vendorkopie unter `third_party/sparta_pitch_shifter/`, damit der Test-Build
  ohne externes SPARTA-Checkout konfigurierbar ist.

## 4. Weitergabe von Binaries

Das Gesamtprojekt steht unter **AGPLv3** (vollständiger Text in
[`LICENSE`](LICENSE)). Bei Weitergabe von Binaries muss der vollständige
Corresponding Source verfügbar gemacht werden. Die Lizenzangabe ist im README
und in `docs/RELEASE.md` dokumentiert; die Plugin-Metadaten (LV2/VST3/CLAP)
nennen `AGPL-3.0-or-later`.
