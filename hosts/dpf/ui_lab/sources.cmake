# Default PitchLab Lab UI frontend (-DPL_DPF_UI=lab)

set(PL_DPF_UI_SOURCES
    ui_lab/PitchLabDpfUI.cpp
    DpfX11ResizeHelper.cpp
    ui_lab/PitchLabDpfUIControls.cpp
    ui_lab/PitchLabDpfUIChrome.cpp
    ui_lab/PitchLabDpfUIDeckCore.cpp
    ui_lab/PitchLabDpfUIDeckHarmony.cpp
    ui_lab/PitchLabDpfUIDeckHumanize.cpp
    ui_lab/PitchLabDpfUIDeckDetection.cpp
    ui_lab/PitchLabDpfUIDeckFreeze.cpp
    ui_lab/PitchLabDpfUIPresets.cpp
    ui_lab/PitchLabDpfUIHelp.cpp
    DpfPresets.cpp
    DpfUiStyle.cpp
    viz/DpfVizStage.cpp
    viz/DpfVizPitch.cpp
    viz/DpfVizSpectrum.cpp
    viz/DpfVizWaterfall.cpp
    viz/DpfVizXray.cpp
)

set(PL_DPF_UI_INCLUDE_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}/ui_lab"
)

set(PL_DPF_UI_NEEDS_IMGUI ON)
set(PL_DPF_UI_TYPE opengl3)
