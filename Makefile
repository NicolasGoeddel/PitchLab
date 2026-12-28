# PitchLab - Komfort-Wrapper um CMake (KEIN Ersatz fuer das CMakeLists.txt).
#
# PitchLab wird ausschliesslich als DPF-Plugin (CLAP/LV2/VST3/Standalone) mit
# C11-Kern gebaut.
#
# Ziele:
#   make / make build   Release-Build nach $(DPF_BUILD_DIR) (Default build-dpf)
#   make debug          Debug-Build nach build-dpf-debug
#   make test           Core- + DPF-Tests bauen, ctest -L core ausfuehren
#   make test-dpf       DPF-Tests (dpf_adapter/dpf_presets/dpf_viz) unter ASan/UBSan
#   make test-rtsan     Core-Tests unter Clang RealtimeSanitizer (RTSan)
#   make validate       CLAP + VST3 (Level 5 headless) validieren
#   make validate-strict CLAP fuzz + VST3 (Level 10 + Level 5 GUI) validieren
#   make install        CLAP/VST3/LV2/Standalone nach $(DESTDIR)$(INSTALL_*)
#   make uninstall      entfernt genau diese Artefakte
#   make clean          Build-Verzeichnisse entfernen (build-dg/ bleibt unberuehrt)
#   make distclean      wie clean
#   make help           diese Uebersicht
#
# NN=1 (Default) aktiviert das neuronale Formant-Mapping; NN=0 schaltet es ab:
#   make NN=0
#   make install NN=0
#   make test NN=0
# UI=lab (Default) waehlt das DPF-UI-Frontend unter hosts/dpf/ui_<UI>/:
#   make UI=minimal

SHELL := /bin/sh
.DEFAULT_GOAL := build

# --------------------------------------------------------------------------
# Konfigurierbare Variablen (oben anpassbar)
# --------------------------------------------------------------------------
CMAKE  ?= cmake
CTEST  ?= ctest
BUILD_TYPE     ?= Release
# WP-75: neuronales Formant-Mapping im DSP-Kern (Default aktiv).
#   NN=1: Modell eingebaut (PL_ENABLE_FORMANT_NN=ON).
#   NN=0: Bestand ohne Modell.
NN             ?= 1
UI             ?= lab
DPF_BUILD_DIR  ?= build-dpf
DPF_TEST_DIR   ?= build-dpf-test
CORE_TEST_DIR  ?= build-core
RTSAN_TEST_DIR ?= build-rtsan
DPF_PATH       ?= $(CURDIR)/third_party/DPF
IMGUI_PATH     ?= $(CURDIR)/third_party/imgui
# DPF-Tests laufen unter ASan/UBSan (Plan I.2 / Paket I Gate).
DPF_SAN_FLAGS  ?= -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1
DPF_ART_DIR    := $(DPF_BUILD_DIR)/bin
# Parallele ctest-Ausfuehrung (Default: alle CPU-Kerne; Override z. B. TEST_JOBS=4).
TEST_JOBS      ?= $(shell nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)

# Installationsziele. PREFIX (Default HOME) bestimmt die Basis; HOME- und
# PREFIX-Overrides sowie direkte INSTALL_*-Overrides werden beruecksichtigt.
PREFIX       ?= $(HOME)
INSTALL_CLAP ?= $(PREFIX)/.clap
INSTALL_VST3 ?= $(PREFIX)/.vst3
INSTALL_LV2  ?= $(PREFIX)/.lv2
INSTALL_BIN  ?= $(PREFIX)/.local/bin
# DESTDIR wird install/uninstall vorangestellt (z. B. fuer Paketbau/Tests).
DESTDIR      ?=

# --------------------------------------------------------------------------
# Standard-/Build-Ziele
# --------------------------------------------------------------------------
.PHONY: all build debug test install uninstall clean distclean help \
        dpf install-dpf test-dpf test-rtsan validate validate-strict _check_dpf_submodules \
        _check_artefacts _check_build_dir

all: build

build: DIR := $(DPF_BUILD_DIR)
build: _check_dpf_submodules _check_build_dir
	@echo ">> DPF Release-Build (BUILD_TYPE=$(BUILD_TYPE), NN=$(NN), UI=$(UI), DIR=$(DPF_BUILD_DIR))"
	$(CMAKE) -S "$(CURDIR)" -B "$(DPF_BUILD_DIR)" \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
		-DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=$(NN) -DPL_DPF_UI=$(UI) \
		-DDPF_PATH="$(DPF_PATH)" -DIMGUI_PATH="$(IMGUI_PATH)"
	$(CMAKE) --build "$(DPF_BUILD_DIR)" --parallel
	@$(MAKE) --no-print-directory _check_artefacts

# Debug-Build (eigenes Verzeichnis) ueber rekursiven Aufruf mit Overrides.
debug:
	@echo ">> DPF Debug-Build (BUILD_TYPE=Debug, NN=$(NN), DIR=build-dpf-debug)"
	@$(MAKE) --no-print-directory build \
		BUILD_TYPE=Debug DPF_BUILD_DIR=build-dpf-debug

# Test-Build (Core + DPF) und ctest-Lauf ueber alle Tests ohne Referenzquellen.
test: DIR := $(CORE_TEST_DIR)
test: _check_dpf_submodules _check_build_dir
	@echo ">> DPF Test-Build + ctest -L core (DIR=$(CORE_TEST_DIR), NN=$(NN), UI=$(UI))"
	$(CMAKE) -S "$(CURDIR)" -B "$(CORE_TEST_DIR)" \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
		-DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=$(NN) -DPL_DPF_UI=$(UI) \
		-DPL_BUILD_TESTS=ON \
		-DDPF_PATH="$(DPF_PATH)" -DIMGUI_PATH="$(IMGUI_PATH)"
	$(CMAKE) --build "$(CORE_TEST_DIR)" --parallel
	$(CTEST) --test-dir "$(CORE_TEST_DIR)" -L core --parallel $(TEST_JOBS) --output-on-failure

# Schutz gegen einen CMake-Cache aus einem anderen Quellbaum (z. B. nach
# Umbenennen/Verschieben/Kopieren des Repos). CMake bricht in diesem Fall mit
# einer wenig hilfreichen Meldung ab; hier wird die Ursache vorab konkret
# benannt. DIR setzt das aufrufende Ziel (build -> DPF_BUILD_DIR,
# test -> CORE_TEST_DIR).
_check_build_dir:
	@if [ -f "$(DIR)/CMakeCache.txt" ]; then \
		home=$$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$(DIR)/CMakeCache.txt"); \
		if [ -n "$$home" ] && [ "$$home" != "$(CURDIR)" ]; then \
			echo "FEHLER: $(DIR)/ enthaelt einen CMake-Cache aus einem anderen Quellbaum."; \
			echo "   Cache-Quellbaum:   $$home"; \
			echo "   Aktueller Baum:    $(CURDIR)"; \
			echo "Hint: Cache verwerfen, z. B. 'make clean' oder 'rm -rf $(DIR)'."; \
			exit 1; \
		fi; \
	fi

_check_dpf_submodules:
	@if [ ! -f "$(DPF_PATH)/CMakeLists.txt" ]; then \
		echo "FEHLER: DPF fehlt unter '$(DPF_PATH)'."; \
		echo "Hint: 'git submodule update --init --recursive' oder DPF_PATH=... setzen."; \
		exit 1; \
	fi
	@if [ ! -f "$(IMGUI_PATH)/imgui.h" ]; then \
		echo "FEHLER: Dear ImGui fehlt unter '$(IMGUI_PATH)'."; \
		echo "Hint: 'git submodule update --init --recursive' oder IMGUI_PATH=... setzen."; \
		exit 1; \
	fi

# Prueft die vier DPF-Artefakte und meldet klar, was fehlt.
_check_artefacts:
	@ok=1; \
	if [ ! -e "$(DPF_ART_DIR)/PitchLab.clap" ]; then echo "FEHLER: CLAP-Artefakt fehlt: $(DPF_ART_DIR)/PitchLab.clap"; ok=0; fi; \
	if [ ! -e "$(DPF_ART_DIR)/PitchLab.vst3" ]; then echo "FEHLER: VST3-Artefakt fehlt: $(DPF_ART_DIR)/PitchLab.vst3"; ok=0; fi; \
	if [ ! -e "$(DPF_ART_DIR)/PitchLab.lv2" ];  then echo "FEHLER: LV2-Artefakt fehlt:  $(DPF_ART_DIR)/PitchLab.lv2";  ok=0; fi; \
	if [ ! -e "$(DPF_ART_DIR)/PitchLab" ];       then echo "FEHLER: Standalone fehlt:     $(DPF_ART_DIR)/PitchLab";       ok=0; fi; \
	if [ "$$ok" -eq 0 ]; then \
		echo "Hint: Zuerst 'make' (Release) bauen."; \
		exit 1; \
	fi; \
	echo ">> Artefakte vorhanden: CLAP, VST3, LV2, Standalone"

# --------------------------------------------------------------------------
# Installation / Deinstallation (genau die kopierten Artefakte)
# --------------------------------------------------------------------------
install: build
	@echo ">> Installiere nach DESTDIR='$(DESTDIR)' (PREFIX=$(PREFIX))"
	@mkdir -p "$(DESTDIR)$(INSTALL_CLAP)" "$(DESTDIR)$(INSTALL_VST3)" \
	          "$(DESTDIR)$(INSTALL_LV2)" "$(DESTDIR)$(INSTALL_BIN)"
	@rm -rf "$(DESTDIR)$(INSTALL_CLAP)/PitchLab.clap" \
	        "$(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3" \
	        "$(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2" \
	        "$(DESTDIR)$(INSTALL_BIN)/PitchLab" \
	        "$(DESTDIR)$(INSTALL_BIN)/PitchLab-dpf"
	@cp -a "$(DPF_ART_DIR)/PitchLab.clap" "$(DESTDIR)$(INSTALL_CLAP)/"
	@cp -a "$(DPF_ART_DIR)/PitchLab.vst3" "$(DESTDIR)$(INSTALL_VST3)/"
	@cp -a "$(DPF_ART_DIR)/PitchLab.lv2"  "$(DESTDIR)$(INSTALL_LV2)/"
	@cp -a "$(DPF_ART_DIR)/PitchLab"      "$(DESTDIR)$(INSTALL_BIN)/PitchLab"
	@echo ">> Installiert:"
	@echo "   $(DESTDIR)$(INSTALL_CLAP)/PitchLab.clap"
	@echo "   $(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3"
	@echo "   $(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2"
	@echo "   $(DESTDIR)$(INSTALL_BIN)/PitchLab"

uninstall:
	@echo ">> Entferne installierte Artefakte aus DESTDIR='$(DESTDIR)'"
	@for p in \
		"$(DESTDIR)$(INSTALL_CLAP)/PitchLab.clap" \
		"$(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3" \
		"$(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2" \
		"$(DESTDIR)$(INSTALL_BIN)/PitchLab" \
		"$(DESTDIR)$(INSTALL_BIN)/PitchLab-dpf"; do \
		if [ -e "$$p" ]; then rm -rf "$$p"; echo "   entfernt: $$p"; \
		else echo "   nicht vorhanden: $$p"; fi; \
	done

# --------------------------------------------------------------------------
# DPF-Tests unter ASan/UBSan (dpf_adapter, dpf_presets, dpf_viz).
# Eigenes Build-Verzeichnis; die Core-Tests laufen ueber 'make test'.
# --------------------------------------------------------------------------
test-dpf: _check_dpf_submodules
	@echo ">> DPF-Test-Build + ctest unter ASan/UBSan (DIR=$(DPF_TEST_DIR), NN=$(NN))"
	$(CMAKE) -S "$(CURDIR)" -B "$(DPF_TEST_DIR)" \
		-DCMAKE_BUILD_TYPE=Debug \
		-DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=$(NN) \
		-DPL_BUILD_TESTS=ON \
		-DPL_RT_CHECK=OFF \
		-DCMAKE_C_FLAGS="$(DPF_SAN_FLAGS)" \
		-DCMAKE_CXX_FLAGS="$(DPF_SAN_FLAGS)" \
		-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
		-DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined" \
		-DCMAKE_MODULE_LINKER_FLAGS="-fsanitize=address,undefined" \
		-DDPF_PATH="$(DPF_PATH)" -DIMGUI_PATH="$(IMGUI_PATH)"
	$(CMAKE) --build "$(DPF_TEST_DIR)" --parallel \
		--target pl_dpf_adapter_test pl_dpf_presets_test pl_dpf_viz_test
	$(CTEST) --test-dir "$(DPF_TEST_DIR)" \
		-R "^(dpf_adapter|dpf_presets|dpf_viz)$$" --parallel $(TEST_JOBS) --output-on-failure

# --------------------------------------------------------------------------
# Opt-in Clang RealtimeSanitizer (RTSan) ueber die Core-Test-Suite.
# Benoetigt Clang >= 20 (oder AppleClang >= 17).
# --------------------------------------------------------------------------
test-rtsan: DIR := $(RTSAN_TEST_DIR)
test-rtsan: _check_dpf_submodules _check_build_dir
	@if ! command -v clang >/dev/null 2>&1 || ! command -v clang++ >/dev/null 2>&1; then \
		echo "FEHLER: clang/clang++ fehlen; 'make test-rtsan' benoetigt Clang >= 20."; \
		exit 1; \
	fi
	@echo ">> Clang RTSan Test-Build + ctest -L core (DIR=$(RTSAN_TEST_DIR), NN=$(NN), UI=$(UI))"
	CC=clang CXX=clang++ $(CMAKE) -S "$(CURDIR)" -B "$(RTSAN_TEST_DIR)" \
		-DCMAKE_BUILD_TYPE=RelWithDebInfo \
		-DPL_WITH_DPF=ON -DPL_DPF_FORMATS=jack \
		-DPL_ENABLE_FORMANT_NN=$(NN) -DPL_DPF_UI=$(UI) \
		-DPL_BUILD_TESTS=ON -DPL_ENABLE_RTSAN=ON -DPL_RT_CHECK=OFF \
		-DDPF_PATH="$(DPF_PATH)" -DIMGUI_PATH="$(IMGUI_PATH)"
	$(CMAKE) --build "$(RTSAN_TEST_DIR)" --parallel
	$(CTEST) --test-dir "$(RTSAN_TEST_DIR)" -L core --parallel $(TEST_JOBS) --output-on-failure

# Lokale Plugin-Validierung (CLAP via clap-validator, VST3 via pluginval).
validate: build
	./scripts/validate_plugins.sh --build-dir "$(DPF_BUILD_DIR)"

validate-strict: build
	./scripts/validate_plugins.sh --strict --build-dir "$(DPF_BUILD_DIR)"

# Alias: bisherige Aufrufe/Workflows bleiben gueltig.
dpf: build
install-dpf: install

# --------------------------------------------------------------------------
# Aufraeumen. ACHTUNG: build-dg/ (VocalSet-/ML-Daten) wird NIE angefasst.
# --------------------------------------------------------------------------
clean:
	@echo ">> Entferne Build-Verzeichnisse: $(DPF_BUILD_DIR) build-dpf-debug $(DPF_TEST_DIR) $(CORE_TEST_DIR) $(RTSAN_TEST_DIR)"
	@rm -rf "$(DPF_BUILD_DIR)" "build-dpf-debug" "$(DPF_TEST_DIR)" "$(CORE_TEST_DIR)" "$(RTSAN_TEST_DIR)"

distclean: clean
	@echo ">> distclean: Build-Verzeichnisse entfernt (keine weiteren Artefakte)."

# --------------------------------------------------------------------------
# Hilfe
# --------------------------------------------------------------------------
help:
	@echo "PitchLab Makefile - DPF-first (C11-Kern + DPF, ohne Fremd-Framework):"
	@echo "  make / make build   DPF Release-Build (CLAP, LV2, VST3, Standalone) -> $(DPF_BUILD_DIR)/"
	@echo "  make NN=0           wie build, aber ohne neuronales Formant-Mapping"
	@echo "  make UI=minimal     wie build, mit alternativem Frontend hosts/dpf/ui_<UI>/"
	@echo "  make debug          Debug-Build -> build-dpf-debug/"
	@echo "  make test           Core- + DPF-Tests bauen, ctest -L core"
	@echo "  make test-dpf       dpf_adapter, dpf_presets, dpf_viz unter ASan/UBSan"
	@echo "  make test-rtsan     Core-Tests unter Clang RealtimeSanitizer (RTSan)"
	@echo "  make validate       CLAP + VST3 (Level 5 headless) validieren"
	@echo "  make validate-strict CLAP fuzz + VST3 (Level 10 + Level 5 GUI) validieren"
	@echo "  make install        CLAP/VST3/LV2/Standalone nach \$$(DESTDIR)\$$(INSTALL_*)"
	@echo "  make uninstall      entfernt genau diese Artefakte"
	@echo "  make dpf            Alias fuer 'make build'"
	@echo "  make install-dpf    Alias fuer 'make install'"
	@echo "  make clean          Build-Verzeichnisse entfernen (build-dg/ bleibt)"
	@echo "  make distclean      wie clean"
	@echo "  make help           diese Uebersicht"
	@echo ""
	@echo "Variablen (Override, z. B. 'make NN=0 DPF_BUILD_DIR=build-dpf-nonn'):"
	@echo "  NN            = $(NN)   (1 = neuronales Formant-Mapping aktiv, 0 = aus)"
	@echo "  UI            = $(UI)   (DPF UI frontend under hosts/dpf/ui_<UI>/)"
	@echo "  BUILD_TYPE    = $(BUILD_TYPE)"
	@echo "  DPF_BUILD_DIR = $(DPF_BUILD_DIR)"
	@echo "  DPF_TEST_DIR  = $(DPF_TEST_DIR)"
	@echo "  CORE_TEST_DIR = $(CORE_TEST_DIR)"
	@echo "  TEST_JOBS     = $(TEST_JOBS)   (parallele ctest-Jobs)"
	@echo "  PREFIX        = $(PREFIX)"
	@echo "  INSTALL_CLAP  = $(INSTALL_CLAP)"
	@echo "  INSTALL_VST3  = $(INSTALL_VST3)"
	@echo "  INSTALL_LV2   = $(INSTALL_LV2)"
	@echo "  INSTALL_BIN   = $(INSTALL_BIN)"
	@echo "  DESTDIR       = $(DESTDIR)"
	@echo "  DPF_PATH      = $(DPF_PATH)"
	@echo "  IMGUI_PATH    = $(IMGUI_PATH)"
