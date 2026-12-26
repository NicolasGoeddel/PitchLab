# ---------------------------------------------------------------------------
# PitchLab - DPF adapter (Package I, Step 1; multi-frontend WP-121)
#
# Builds CLAP / LV2 / VST3 / JACK(Standalone) from the pure-C11 core. This
# directory is only added when -DPL_WITH_DPF=ON; it has zero JUCE dependency.
# Select the UI frontend via -DPL_DPF_UI=<name> (hosts/dpf/ui_<name>/).
# ---------------------------------------------------------------------------

# DPF's DGL/pugl uses GNU extensions (typeof). Targets created in this
# directory are therefore built with gnu++17; the pattern is restored below.
set(_pl_prev_cxx_extensions "${CMAKE_CXX_EXTENSIONS}")
set(CMAKE_CXX_EXTENSIONS ON)

# Validate and load the selected UI frontend descriptor.
set(_pl_ui_cmake "${CMAKE_CURRENT_SOURCE_DIR}/ui_${PL_DPF_UI}/sources.cmake")
if(NOT EXISTS "${_pl_ui_cmake}")
    file(GLOB _pl_ui_candidates RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui_*/sources.cmake")
    set(_pl_ui_names "")
    foreach(_pl_cand IN LISTS _pl_ui_candidates)
        string(REGEX REPLACE "^ui_([^/]+)/sources\\.cmake$" "\\1" _pl_name "${_pl_cand}")
        list(APPEND _pl_ui_names "${_pl_name}")
    endforeach()
    list(SORT _pl_ui_names)
    string(JOIN ", " _pl_ui_names_str ${_pl_ui_names})
    message(FATAL_ERROR
        "Unknown PL_DPF_UI='${PL_DPF_UI}'. Available frontends: ${_pl_ui_names_str}")
endif()

# Defaults before including frontend descriptor.
set(PL_DPF_UI_SOURCES "")
set(PL_DPF_UI_INCLUDE_DIRS "")
set(PL_DPF_UI_NEEDS_IMGUI ON)
set(PL_DPF_UI_TYPE opengl3)

include("${_pl_ui_cmake}")
message(STATUS "PitchLab DPF UI frontend: ${PL_DPF_UI}")

# Dear ImGui (core + OpenGL3 backend glue). Built unconditionally when
# PL_WITH_DPF=ON so headless visualizer tests (dpf_viz_test) always link it.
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
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# DPF plugin: one target per requested format.
# MONOLITHIC: LV2 DSP+UI as one module so the UI can use DPF's in-process
# direct access (getPluginInstancePointer) without cross-library symbols.
dpf_add_plugin(PitchLab
    TARGETS ${PL_DPF_FORMATS}
    UI_TYPE ${PL_DPF_UI_TYPE}
    MONOLITHIC
    FILES_DSP
        PitchLabDpfPlugin.cpp
    FILES_UI
        ${PL_DPF_UI_SOURCES}
)

# WP-87a CLAP Note Expression bridge: swap ONLY the CLAP target's DPF main
# translation unit (which exports `clap_entry`) for our proxy, without touching
# third_party/DPF. LV2, VST3 and JACK/Standalone stay completely untouched.
if(TARGET PitchLab-clap)
    get_target_property(_pl_clap_srcs PitchLab-clap SOURCES)
    list(FILTER _pl_clap_srcs EXCLUDE REGEX "DistrhoPluginMain\\.cpp$")
    set_target_properties(PitchLab-clap PROPERTIES SOURCES "${_pl_clap_srcs}")
    target_sources(PitchLab-clap PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/DpfClapNoteExprBridge.cpp"
    )
    target_include_directories(PitchLab-clap PRIVATE
        "${DPF_PATH}/distrho"
        "${DPF_PATH}/distrho/src"
    )
endif()

target_include_directories(PitchLab
PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/viz"
    ${PL_DPF_UI_INCLUDE_DIRS}
    "${PL_BUILDINFO_DIR}"
)

# B6: -Wall -Wextra fuer alle eigenen DPF-Adapter- und Frontend-Quellen.
set(_pl_dpf_warn_files "${CMAKE_CURRENT_SOURCE_DIR}/PitchLabDpfPlugin.cpp")
foreach(_pl_ui_src IN LISTS PL_DPF_UI_SOURCES)
    list(APPEND _pl_dpf_warn_files "${CMAKE_CURRENT_SOURCE_DIR}/${_pl_ui_src}")
endforeach()
set_source_files_properties(
    ${_pl_dpf_warn_files}
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# The full host-neutral core (pl_instance + pl_dsp + pl_analysis + pl_midi +
# pl_params + pl_fft + harmony/chord detection). Propagates include dirs.
target_link_libraries(PitchLab PUBLIC pl_core)

# Dear ImGui is linked to the UI target only when requested by the frontend.
if(PL_DPF_UI_NEEDS_IMGUI)
    target_link_libraries(PitchLab-ui PUBLIC pl_imgui)
endif()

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
        PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
    )
    target_link_libraries(pl_dpf_glx_wrap PRIVATE OpenGL::GL)
    target_sources(PitchLab-ui INTERFACE $<TARGET_OBJECTS:pl_dpf_glx_wrap>)
    target_link_options(PitchLab-ui INTERFACE
        "-Wl,--wrap=glXMakeCurrent"
        "-Wl,--wrap=glXDestroyContext"
    )
endif()

set(CMAKE_CXX_EXTENSIONS "${_pl_prev_cxx_extensions}")
