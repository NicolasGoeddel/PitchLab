# Release Guide & Notes Template

PitchLab uses **Semantic Versioning** (`MAJOR.MINOR.PATCH`) with [`VERSION`](../VERSION) at the repository root as the **single source of truth**.

- `CMakeLists.txt` reads `VERSION` directly and propagates `PL_BUILD_VERSION`, `PL_BUILD_VERSION_MAJOR`, `PL_BUILD_VERSION_MINOR`, and `PL_BUILD_VERSION_PATCH` to CLAP, LV2, VST3, Standalone, and the UI header.
- Each component must be an integer in `0..255` (required by DPF's `d_version(uint8_t, uint8_t, uint8_t)`).

## Release Checklist

1. **Choose the next version** (`MAJOR.MINOR.PATCH`):
   - `PATCH` (`1.0.x`): bug fixes, crash/glitch fixes, doc updates.
   - `MINOR` (`1.x.0`): new user-facing features, backwards-compatible parameter/state additions.
   - `MAJOR` (`x.0.0`): breaking state/parameter changes or major architectural milestones.
2. **Bump `VERSION`:**
   ```sh
   python3 scripts/bump_version.py <X.Y.Z>
   ```
3. **Generate release notes from Git history:**
   ```sh
   git log <previous-tag>..HEAD --oneline
   ```
   Summarize the user-facing impact into [`CHANGELOG.md`](../CHANGELOG.md) under `## [X.Y.Z] - YYYY-MM-DD` using the template below (group related commits; skip internal refactor noise unless it affects users or contributors).
4. **Verify build & tests:**
   ```sh
   make && make test && make test-dpf
   ./scripts/ci.sh --fast
   ```
   If the UI layout or controls changed significantly, refresh screenshots under `docs/images/` using `./tools/screenshots/generate.sh`.
5. **Commit & tag (only push after explicit approval):**
   ```sh
   git commit -m "release: v<X.Y.Z>"
   git tag -a v<X.Y.Z> -m "PitchLab v<X.Y.Z>"
   ```

---

## GitHub Release / `CHANGELOG.md` Template (for AI & Contributors)

Copy and fill in the sections that apply (omit empty sections). Lead each bullet with **audible or practical user impact**, not internal symbol names:

```markdown
## [X.Y.Z] - YYYY-MM-DD

Short 1–2 sentence highlight of what this release brings for musicians and producers.

### Added
- **Feature Name:** Plain-language description of what you can now do and where to find it.

### Changed
- **Improved Area:** What behaves or sounds differently compared to the previous release.

### Fixed
- **Fixed Issue:** Concrete symptom that is now resolved (e.g. click, tracking glitch, UI overlap).

### Known Limitations
- *(Optional — include only if there is an important caveat users should know.)*
```
