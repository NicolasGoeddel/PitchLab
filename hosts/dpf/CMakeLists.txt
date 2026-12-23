# ---------------------------------------------------------------------------
# PitchLab - DPF adapter (Package I, Step 1)
#
# Builds CLAP / LV2 / VST3 / JACK(Standalone) from the pure-C11 core. This
# directory is only added when -DPL_WITH_DPF=ON; it has zero JUCE dependency.
# ---------------------------------------------------------------------------

# DPF's DGL/pugl uses GNU extensions (typeof). Targets created in this
# directory are therefore built with gnu++17; the pattern is restored below.
set(_pl_prev_cxx_extensions "${CMAKE_CXX_EXTENSIONS}")
set(CMAKE_CXX_EXTENSIONS ON)

# Dear ImGui (core + OpenGL3 backend glue). Kept as its own static library so
# both the plugin UI and future Step-2 widgets share one instance.
find_package(OpenGL REQUIRED)

set(PL_IMGUI_DIR "${IMGUI_PATH}")

add_library(pl_imgui STATIC
    "${PL_IMGUI_DIR}/imgui.cpp"
    "${PL_IMGUI_DIR}/imgui_draw.cpp"
    "${PL_IMGUI_DIR}/imgui_tables.cpp"
    "${PL_IMGUI_DIR}/imgui_widgets.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfImguiBackend.cpp"
)

target_include_directories(pl_imgui
PUBLIC
    "${PL_IMGUI_DIR}"
    "${PL_IMGUI_DIR}/backends"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_compile_definitions(pl_imgui PRIVATE IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
target_link_libraries(pl_imgui PUBLIC OpenGL::GL)

# B6: -Wall -Wextra nur fuer eigene Quellen, nicht fuer third_party/imgui.
set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfImguiBackend.cpp"
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# DPF plugin: one target per requested format. UI_TYPE opengl3 gives us a real
# GL 3.2 core context for Dear ImGui.
# MONOLITHIC: LV2 DSP+UI as one module so the UI can use DPF's in-process
# direct access (getPluginInstancePointer) without cross-library symbols.
dpf_add_plugin(PitchLab
    TARGETS ${PL_DPF_FORMATS}
    UI_TYPE opengl3
    MONOLITHIC
    FILES_DSP
        PitchLabDpfPlugin.cpp
    FILES_UI
        PitchLabDpfUI.cpp
        PitchLabDpfUIControls.cpp
        PitchLabDpfUIChrome.cpp
        PitchLabDpfUIDeckCore.cpp
        PitchLabDpfUIDeckHarmony.cpp
        PitchLabDpfUIDeckHumanize.cpp
        PitchLabDpfUIDeckDetection.cpp
        PitchLabDpfUIDeckFreeze.cpp
        PitchLabDpfUIPresets.cpp
        PitchLabDpfUIHelp.cpp
        DpfPresets.cpp
        DpfUiStyle.cpp
        DpfVizStage.cpp
        DpfVizPitch.cpp
        DpfVizSpectrum.cpp
        DpfVizWaterfall.cpp
        DpfVizXray.cpp
)

target_include_directories(PitchLab
PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PL_BUILDINFO_DIR}"
)

# B6: -Wall -Wextra fuer alle eigenen DPF-Adapter-Quellen (nicht third_party).
set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfPlugin.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUI.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIControls.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIChrome.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIDeckCore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIDeckHarmony.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIDeckHumanize.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIDeckDetection.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIDeckFreeze.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIPresets.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfUIHelp.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfPresets.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfUiStyle.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfVizStage.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfVizPitch.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfVizSpectrum.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfVizWaterfall.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DpfVizXray.cpp"
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# The full host-neutral core (pl_instance + pl_dsp + pl_analysis + pl_midi +
# pl_params + pl_fft + harmony/chord detection). Propagates include dirs.
target_link_libraries(PitchLab PUBLIC pl_core)

# MinGW-w64 (MSYS2 UCRT64): statically link libgcc, libstdc++ and
# winpthread so the Windows plugin bundles have no external MSYS2 DLL
# dependencies. PUBLIC so every format target (VST3, CLAP, Standalone)
# inherits the options.
if(MINGW)
    target_link_options(PitchLab PUBLIC
        -static-libgcc
        -static-libstdc++
        -Wl,-Bstatic
        -lwinpthread
        -Wl,-Bdynamic
    )
endif()

# Dear ImGui is only needed by the UI target.
target_link_libraries(PitchLab-ui PUBLIC pl_imgui)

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
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/DpfGlxKeepCurrent.c"
        PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
    )
    target_link_libraries(pl_dpf_glx_wrap PRIVATE OpenGL::GL)
    target_sources(PitchLab-ui INTERFACE $<TARGET_OBJECTS:pl_dpf_glx_wrap>)
    target_link_options(PitchLab-ui INTERFACE
        "-Wl,--wrap=glXMakeCurrent"
        "-Wl,--wrap=glXDestroyContext"
    )
endif()

set(CMAKE_CXX_EXTENSIONS "${_pl_prev_cxx_extensions}")
