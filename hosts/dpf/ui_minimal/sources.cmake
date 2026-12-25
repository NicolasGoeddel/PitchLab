# Starter / verification frontend (-DPL_DPF_UI=minimal)

set(PL_DPF_UI_SOURCES
    ui_minimal/MinimalDpfUI.cpp
    DpfX11ResizeHelper.cpp
    DpfPresets.cpp
    DpfUiStyle.cpp
)

set(PL_DPF_UI_INCLUDE_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}/ui_minimal"
)

set(PL_DPF_UI_NEEDS_IMGUI ON)
set(PL_DPF_UI_TYPE opengl3)
