# Implementation Plan — Package I.2 GLX Context Fix (VirtualGL-EGL / NVIDIA 620.x Kernel-CPU Storm)

- **Target branch:** `feat/package-i2-dpf-lab-ui` (continue directly from `5437c69`; do **not** create a new branch, do **not** push).
- **Scope:** Strictly build & UI glue under `hosts/dpf/` (`hosts/dpf/DpfGlxKeepCurrent.c`, `hosts/dpf/CMakeLists.txt`).
- **Hard constraints (`AGENTS.md`):**
  - **Zero changes** to `third_party/DPF/` (keep git submodule clean!), `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`, parameters, or golden files.
  - **Measure before editing (Step 0):** Reproduce and record baseline `vglrun -d egl` numbers (`utime`/`stime`, `strace -c`, `/dev/nvidia*` open counts) in `tmp/i2_glx_before/` before modifying any source file.
  - **Do not commit** anything from `tmp/` or `build*/`.
  - Keep `make dpf`, `make test-dpf` (ASan/UBSan), and `make install-dpf` (only if explicitly requested, otherwise verify built artifacts in `build-dpf/bin/`) clean.

---

## Background & Proven Root Cause

On Linux with **VirtualGL 3.1.5 (`vglrun -d egl`) + NVIDIA driver 620.73.04**:
1. DPF's Pugl X11/OpenGL backend (`third_party/DPF/dgl/src/pugl-upstream/src/x11_gl.c:113-126`) calls `glXMakeCurrent(display, win, ctx)` on frame enter (`puglX11GlEnter`) and **`glXMakeCurrent(display, None, NULL)`** at the end of **every single frame** (`puglX11GlLeave`).
2. VirtualGL 3.1.5 calls `eglReleaseThread()` inside `glXMakeCurrent(dpy, None, NULL)` (upstream `VirtualGL/virtualgl#272`).
3. On NVIDIA 620.73.04, `eglReleaseThread()` forces a complete teardown & cold re-initialization of `/dev/nvidiactl`, `/dev/nvidia0`, and `/dev/nvidia-modeset` (~354 `ioctl`s = **~39–48 ms of pure kernel `stime` per frame** → ~73 % kernel CPU, ~80 % total UI thread CPU).
4. Empirical A/B proof on this exact RTX 3080 Ti system:
   - With per-frame `glXMakeCurrent(dpy, None, NULL)`: ~39–42 ms/frame, ~20 `/dev/nvidia*` opens/frame.
   - Without per-frame `glXMakeCurrent(dpy, None, NULL)`: **0.28 ms/frame (140× faster)**, **0** `/dev/nvidia*` opens/frame after startup.

---

## Step 0 — Baseline Measurements under `vglrun -d egl` (MANDATORY BEFORE ANY CODE EDIT)

1. Ensure `build-dpf/bin/PitchLab` (Standalone) and `build-dpf/bin/PitchLab.lv2` are built from `HEAD` (`5437c69`).
2. Start a temporary `Xvfb` display (e.g. `:96`, `1440x900x24`, shut down cleanly afterwards; never touch any existing user displays or processes!).
3. Launch `vglrun -d egl build-dpf/bin/PitchLab` (Standalone — uses the exact same `puglX11GlEnter`/`puglX11GlLeave` path as `PitchLab.lv2`) for a 5-second measurement window after the UI has finished startup (wait ~2 s first):
   - Record `/proc/<pid>/task/<main_tid>/stat` `utime` & `stime` delta over 5 s (in % of 1 core).
   - Run `strace -f` or `strace -c -p <main_tid>` (note: `strace` attaches freely to a child process launched by the same script, e.g. `strace -c -o tmp/i2_glx_before/strace_summary.txt vglrun -d egl build-dpf/bin/PitchLab` or trace `openat` after startup) and count `/dev/nvidia*` opens per second and `ioctl` time/count.
   - Save baseline report in `tmp/i2_glx_before/glx_before.txt`.
   - *(Optional if `carla-single` works headless under `Xvfb` + `vglrun -d egl`: also record `PitchLab.lv2` via `carla-single`; if `carla-single` is awkward headless, Standalone + symbol verification on `PitchLab.lv2/PitchLab.so` is sufficient and deterministic.)*

---

## Step 1 — Implement Private GLX Context Wrapper (`hosts/dpf/DpfGlxKeepCurrent.c`)

Create a small, Linux/X11-only C source file `hosts/dpf/DpfGlxKeepCurrent.c` (~50 lines, pure C11) that keeps `third_party/DPF` 100 % unmodified while eliminating the per-frame `glXMakeCurrent(dpy, None, NULL)` detach:

```c
/*
 * PitchLab - Linux/X11 GLX context-retention wrapper for DPF/Pugl.
 *
 * Pugl's x11_gl.c calls glXMakeCurrent(dpy, None, NULL) after every single
 * frame. Under VirtualGL 3.1.5 EGL (-d egl, VirtualGL#272) + NVIDIA 620.x,
 * detaching invokes eglReleaseThread(), tearing down and cold-reopening
 * /dev/nvidia* on every frame (~40 ms kernel stime/frame).
 *
 * Keeping the thread-local GLX context bound across frames is valid per GLX
 * 1.4: other contexts on the same UI thread atomically switch via their own
 * glXMakeCurrent(), and we still detach cleanly once inside glXDestroyContext.
 *
 * Symbols are hidden so the wrapper stays strictly private to PitchLab's own
 * plugin/standalone binaries and never leaks into the host process.
 */
#if defined(__linux__)

#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stddef.h>
#include <stdlib.h>

extern Bool __real_glXMakeCurrent(Display* dpy, GLXDrawable drawable,
                                  GLXContext ctx);
extern void __real_glXDestroyContext(Display* dpy, GLXContext ctx);

static int pl_dpf_glx_wrap_disabled(void)
{
    static int disabled = -1;
    if (disabled < 0)
    {
        const char* env = getenv("PL_DPF_DISABLE_GLX_WRAP");
        disabled = (env != NULL && env[0] == '1') ? 1 : 0;
    }
    return disabled;
}

__attribute__((visibility("hidden")))
Bool __wrap_glXMakeCurrent(Display* dpy, GLXDrawable drawable, GLXContext ctx)
{
    if (pl_dpf_glx_wrap_disabled())
        return __real_glXMakeCurrent(dpy, drawable, ctx);

    /* Skip per-frame detach (puglX11GlLeave); teardown detaches in Destroy. */
    if (drawable == None && ctx == NULL)
        return True;

    /* Skip redundant re-bind only when display, drawable AND context match.
     * Multi-UI-safe: if another plugin bound a different context on the UI
     * thread in between, glXGetCurrentContext() != ctx triggers a real bind. */
    if (glXGetCurrentContext() == ctx
        && glXGetCurrentDrawable() == drawable
        && glXGetCurrentDisplay() == dpy)
        return True;

    return __real_glXMakeCurrent(dpy, drawable, ctx);
}

__attribute__((visibility("hidden")))
void __wrap_glXDestroyContext(Display* dpy, GLXContext ctx)
{
    if (!pl_dpf_glx_wrap_disabled()
        && ctx != NULL
        && glXGetCurrentContext() == ctx)
    {
        (void)__real_glXMakeCurrent(dpy, None, NULL);
    }
    __real_glXDestroyContext(dpy, ctx);
}

#endif /* __linux__ */
```

### Critical Correctness Details
1. **Multi-UI safety (multiple plugin windows on one UI thread):**
   - Checking `glXGetCurrentContext() == ctx && glXGetCurrentDrawable() == drawable && glXGetCurrentDisplay() == dpy` ensures no stale boolean cache can ever confuse two plugin instances or two `Display*` connections on the same UI thread.
   - If another plugin bound `ctxB`, PitchLab sees `ctxB != ctxA` and calls `__real_glXMakeCurrent(dpy, winA, ctxA)`, which atomically switches contexts per GLX 1.4.
2. **Clean teardown:**
   - `__wrap_glXDestroyContext` checks `glXGetCurrentContext() == ctx` before calling `__real_glXMakeCurrent(dpy, None, NULL)`, so destroying PitchLab's UI cleanly releases its own context without dangling references AND never accidentally unbinds another plugin's active context.
3. **Private symbol visibility:**
   - `__attribute__((visibility("hidden")))` keeps `__wrap_glXMakeCurrent` and `__wrap_glXDestroyContext` strictly internal to each PitchLab binary (zero leakage into host/other plugins).
4. **VirtualGL compatibility:**
   - `__real_glXMakeCurrent` and `__real_glXDestroyContext` resolve through the normal dynamic PLT imports (`libGLX.so.0`), so `LD_PRELOAD=libvglfaker.so` still intercepts every real GLX call transparently.
5. **Runtime A/B switch:**
   - Setting `PL_DPF_DISABLE_GLX_WRAP=1` restores original Pugl behavior on the exact same binary for instant A/B verification.

---

## Step 2 — Wire into `hosts/dpf/CMakeLists.txt` (Linux-only, Order-Independent)

In `hosts/dpf/CMakeLists.txt` (right after `target_link_libraries(PitchLab-ui PUBLIC pl_imgui)`):

```cmake
# Linux/X11: avoid Pugl's per-frame glXMakeCurrent(dpy, None, NULL) detach,
# which triggers VirtualGL EGL eglReleaseThread() (~40 ms/frame NVIDIA re-init).
# Compiled as an OBJECT library so GNU ld always includes the __wrap_* symbols
# regardless of static-archive ordering relative to dgl-opengl3.
if(UNIX AND NOT APPLE)
    add_library(pl_dpf_glx_wrap OBJECT
        "${CMAKE_CURRENT_SOURCE_DIR}/DpfGlxKeepCurrent.c"
    )
    set_target_properties(pl_dpf_glx_wrap PROPERTIES
        POSITION_INDEPENDENT_CODE ON
    )
    target_link_libraries(pl_dpf_glx_wrap PRIVATE OpenGL::GL)
    target_sources(PitchLab-ui INTERFACE $<TARGET_OBJECTS:pl_dpf_glx_wrap>)
    target_link_options(PitchLab-ui INTERFACE
        "-Wl,--wrap=glXMakeCurrent"
        "-Wl,--wrap=glXDestroyContext"
    )
endif()
```

### Verify Linkage on ALL 4 DPF Targets
After `make dpf`, verify on **all four** built artifacts (`PitchLab.lv2/PitchLab.so`, `PitchLab.clap`, `PitchLab.vst3/.../PitchLab.so`, `PitchLab` Standalone):
1. `nm -D <bin> | grep __wrap_glX` → **empty** (not exported!).
2. `nm <bin> | grep __wrap_glX` (or `objdump -t` if not stripped) / `nm -u <bin> | grep -E "glXMakeCurrent|glXDestroyContext|glXGetCurrent"` → shows normal undefined dynamic symbols `glXMakeCurrent`, `glXDestroyContext`, `glXGetCurrentContext`, `glXGetCurrentDrawable`, `glXGetCurrentDisplay` (so VirtualGL `LD_PRELOAD` binds cleanly!).
3. Verify `git -C third_party/DPF status` is **100 % clean** (zero submodule modifications!).

---

## Step 3 — Verification Gate (After-Measurements & Tests)

1. **Build & tests:**
   - `make dpf` (CLAP, LV2, VST3, Standalone all build cleanly with zero new warnings).
   - `make test-dpf` (ASan/UBSan `DPF1..DPF4` PASS).
2. **After-measurements (same `Xvfb` + `vglrun -d egl` method as Step 0, saved to `tmp/i2_glx_after/glx_after.txt`):**
   - Measure **both** default (wrapper ON) and `PL_DPF_DISABLE_GLX_WRAP=1` (wrapper OFF) on the exact same newly built binary!
   - Confirm:
     - **Wrapper ON:** `0` repeated `openat("/dev/nvidia*")` during steady-state rendering (after initial startup); `stime` drops dramatically (target `< 5 %`, total UI thread CPU comparable to native GLX `~10–15 %` instead of `~75–85 %`); `ioctl` count/time drops by > 90 %.
     - **Wrapper OFF (`PL_DPF_DISABLE_GLX_WRAP=1`):** Reproduces the old high `stime` + `/dev/nvidia*` open storm (direct A/B proof that the wrapper is active and effective!).
   - Verify clean window close (exit code `0`, no X11/GLX errors or segfaults on teardown, and repeated open/close or clean exit under `vglrun -d egl` AND normal `vglrun -d :0`).
   - Capture one quick screenshot under `vglrun -d egl` (`tmp/i2_glx_after/01_egl_check.png`) to visually confirm rendering is 100 % intact.
3. **Local commit:**
   - Commit ONLY `hosts/dpf/DpfGlxKeepCurrent.c` and `hosts/dpf/CMakeLists.txt` (leave `docs/PLAN_PACKAGE_I2_GLX_CONTEXT_FIX.md` untracked or check if user wants plans committed separately; never commit `tmp/` or `build*/`, never run `git push`).
   - Do **not** run `make install-dpf` unless asked (or mention clearly in the report whether the user should run `make install-dpf` to update `~/.lv2`/`~/.clap`/`~/.vst3` for WebRig!).
