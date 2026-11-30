# PitchLab - Komfort-Wrapper um CMake (KEIN Ersatz fuer das CMakeLists.txt).
#
# Unterstuetzte Ziele:
#   make / make build   Release-Build (VST3, LV2, Standalone) nach build/
#   make debug          Debug-Build nach build-debug/
#   make test           Build mit PL_BUILD_TESTS=ON + ctest
#   make install        VST3 -> $(DESTDIR)$(INSTALL_VST3), LV2 -> .., Standalone -> ..
#   make uninstall      entfernt genau die zuvor installierten Artefakte
#   make clean          entfernt die Build-Verzeichnisse dieses Makefiles
#   make distclean      wie clean (keine weiteren generierten Dateien vorhanden)
#   make help           diese Uebersicht
#
# Kein CLAP: JUCE 8.0.12 erzeugt kein CLAP-Format; `install-clap` gibt es bewusst
# nicht. Siehe `make help` fuer den Hinweis.

SHELL := /bin/sh
.DEFAULT_GOAL := all

# --------------------------------------------------------------------------
# Konfigurierbare Variablen (oben anpassbar)
# --------------------------------------------------------------------------
CMAKE          ?= cmake
CTEST          ?= ctest
BUILD_TYPE     ?= Release
BUILD_DIR      ?= build
DEBUG_DIR      ?= build-debug
TEST_DIR       ?= build-test
# JUCE-Pfad (Default: eingebundenes git-Submodul unter third_party/JUCE).
JUCE_PATH      ?= $(CURDIR)/third_party/JUCE
# Paket I: DPF-Adapter (eigene Build-Verzeichnisse, eigener Submodul-Pfad).
DPF_BUILD_DIR  ?= build-dpf
DPF_TEST_DIR   ?= build-dpf-test
DPF_PATH       ?= $(CURDIR)/third_party/DPF
IMGUI_PATH     ?= $(CURDIR)/third_party/imgui
# DPF-Tests laufen unter ASan/UBSan (Plan I.2 / Paket I Gate).
DPF_SAN_FLAGS  ?= -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1
INSTALL_CLAP   ?= $(PREFIX)/.clap
DPF_ART_DIR    := $(DPF_BUILD_DIR)/bin

# WP-75: neuronales Formant-Mapping im DSP-Kern.
#   NN=0 (Default): Bestand, bit-identisch, Modell nicht eingebaut.
#   NN=1          : Modell aktiv (PL_ENABLE_FORMANT_NN=ON).
# Bequem: 'make buildnn' bzw. 'make installnn'.
NN ?= 0

# Installationsziele. PREFIX (Default HOME) bestimmt die Basis; HOME- und
# PREFIX-Overrides sowie direkte INSTALL_*-Overrides werden beruecksichtigt.
PREFIX       ?= $(HOME)
INSTALL_VST3 ?= $(PREFIX)/.vst3
INSTALL_LV2  ?= $(PREFIX)/.lv2
INSTALL_BIN  ?= $(PREFIX)/.local/bin
# DESTDIR wird install/uninstall vorangestellt (z. B. fuer Paketbau/Tests).
DESTDIR      ?=

# --------------------------------------------------------------------------
# Abgeleitete Artefakt-Pfade (JUCE-Layout)
# --------------------------------------------------------------------------
ARTEFACT_DIR := $(BUILD_DIR)/pitchlab_artefacts/$(BUILD_TYPE)
VST3_ART     := $(ARTEFACT_DIR)/VST3/PitchLab.vst3
LV2_ART      := $(ARTEFACT_DIR)/LV2/PitchLab.lv2
BIN_ART      := $(ARTEFACT_DIR)/Standalone/PitchLab

CMAKE_CONFIGURE = $(CMAKE) -S "$(CURDIR)" -B "$(BUILD_DIR)" \
                  -DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" -DJUCE_PATH="$(JUCE_PATH)" \
                  -DPL_ENABLE_FORMANT_NN=$(NN)

# --------------------------------------------------------------------------
# Standard-/Build-Ziele
# --------------------------------------------------------------------------
.PHONY: all build debug test install uninstall clean distclean help \
        buildnn installnn testnn \
        dpf install-dpf test-dpf _check_dpf_submodules \
        _build_generic _check_artefacts _check_build_dir

all: build

build: DIR := $(BUILD_DIR)
build: _check_build_dir
	@echo ">> Release-Build (BUILD_TYPE=$(BUILD_TYPE), BUILD_DIR=$(BUILD_DIR))"
	$(CMAKE_CONFIGURE)
	$(CMAKE) --build "$(BUILD_DIR)" --parallel
	@$(MAKE) --no-print-directory _check_artefacts \
		BUILD_DIR="$(BUILD_DIR)" BUILD_TYPE="$(BUILD_TYPE)"

# WP-75: Builds mit aktivem neuronalen Formant-Mapping.
# 'make installnn' baut UND installiert (VST3/LV2/Standalone) mit NN.
buildnn:
	@$(MAKE) --no-print-directory build NN=1

installnn:
	@$(MAKE) --no-print-directory install NN=1

testnn:
	@$(MAKE) --no-print-directory test NN=1

# Debug-Build (eigenes Verzeichnis) ueber rekursiven Aufruf mit Overrides.
debug:
	@echo ">> Debug-Build (BUILD_TYPE=Debug, BUILD_DIR=$(DEBUG_DIR))"
	@$(MAKE) --no-print-directory build \
		BUILD_DIR="$(DEBUG_DIR)" BUILD_TYPE=Debug

# Test-Build + vollstaendiger ctest-Lauf.
test: DIR := $(TEST_DIR)
test: _check_build_dir
	@echo ">> Test-Build + ctest (TEST_DIR=$(TEST_DIR))"
	$(CMAKE) -S "$(CURDIR)" -B "$(TEST_DIR)" \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" -DJUCE_PATH="$(JUCE_PATH)" \
		-DPL_BUILD_TESTS=ON -DPL_ENABLE_FORMANT_NN=$(NN)
	$(CMAKE) --build "$(TEST_DIR)" --parallel
	$(CTEST) --test-dir "$(TEST_DIR)" --output-on-failure

# Schutz gegen einen CMake-Cache aus einem anderen Quellbaum (z. B. nach
# Umbenennen/Verschieben/Kopieren des Repos). CMake bricht in diesem Fall mit
# einer wenig hilfreichen Meldung ab; hier wird die Ursache vorab konkret
# benannt. DIR setzt das aufrufende Ziel (build -> BUILD_DIR, test -> TEST_DIR).
_check_build_dir:
	@if [ -f "$(DIR)/CMakeCache.txt" ]; then \
		home=$$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$(DIR)/CMakeCache.txt"); \
		if [ -n "$$home" ] && [ "$$home" != "$(CURDIR)" ]; then \
			echo "FEHLER: $(DIR)/ enthaelt einen CMake-Cache aus einem anderen Quellbaum."; \
			echo "   Cache-Quellbaum:   $$home"; \
			echo "   Aktueller Baum:    $(CURDIR)"; \
			echo "   JUCE_PATH (Cache): $$(sed -n 's/^JUCE_PATH:PATH=//p' "$(DIR)/CMakeCache.txt")"; \
			echo "Hint: Cache verwerfen, z. B. 'make clean' oder 'rm -rf $(DIR)'."; \
			exit 1; \
		fi; \
	fi

# Prueft die drei Plugin-Artefakte und meldet klar, was fehlt.
_check_artefacts:
	@ok=1; \
	if [ ! -e "$(VST3_ART)" ]; then echo "FEHLER: VST3-Artefakt fehlt: $(VST3_ART)"; ok=0; fi; \
	if [ ! -e "$(LV2_ART)" ];  then echo "FEHLER: LV2-Artefakt fehlt:  $(LV2_ART)";  ok=0; fi; \
	if [ ! -e "$(BIN_ART)" ];  then echo "FEHLER: Standalone fehlt:     $(BIN_ART)";  ok=0; fi; \
	if [ "$$ok" -eq 0 ]; then \
		echo "Hint: Zuerst 'make' (Release) bzw. 'make debug' bauen."; \
		exit 1; \
	fi; \
	echo ">> Artefakte vorhanden: VST3, LV2, Standalone"

# --------------------------------------------------------------------------
# Installation / Deinstallation (genau die kopierten Artefakte)
# --------------------------------------------------------------------------
install: build
	@echo ">> Installiere nach DESTDIR='$(DESTDIR)' (PREFIX=$(PREFIX))"
	@mkdir -p "$(DESTDIR)$(INSTALL_VST3)" "$(DESTDIR)$(INSTALL_LV2)" "$(DESTDIR)$(INSTALL_BIN)"
	@rm -rf "$(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3" "$(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2"
	@cp -a "$(VST3_ART)" "$(DESTDIR)$(INSTALL_VST3)/"
	@cp -a "$(LV2_ART)"  "$(DESTDIR)$(INSTALL_LV2)/"
	@cp -a "$(BIN_ART)"  "$(DESTDIR)$(INSTALL_BIN)/PitchLab"
	@echo ">> Installiert:"
	@echo "   $(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3"
	@echo "   $(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2"
	@echo "   $(DESTDIR)$(INSTALL_BIN)/PitchLab"

uninstall:
	@echo ">> Entferne installierte Artefakte aus DESTDIR='$(DESTDIR)'"
	@for p in \
		"$(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3" \
		"$(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2" \
		"$(DESTDIR)$(INSTALL_BIN)/PitchLab"; do \
		if [ -e "$$p" ]; then rm -rf "$$p"; echo "   entfernt: $$p"; \
		else echo "   nicht vorhanden: $$p"; fi; \
	done

# --------------------------------------------------------------------------
# Paket I: DPF-Adapter (CLAP/LV2/VST3/Standalone) ohne JUCE.
# Eigene Build-Verzeichnisse; die bestehenden Ziele (build/test/...) bleiben
# unveraendert.
# --------------------------------------------------------------------------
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

dpf: _check_dpf_submodules
	@echo ">> DPF-Build (BUILD_DIR=$(DPF_BUILD_DIR), ohne JUCE)"
	$(CMAKE) -S "$(CURDIR)" -B "$(DPF_BUILD_DIR)" \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
		-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON \
		-DDPF_PATH="$(DPF_PATH)" -DIMGUI_PATH="$(IMGUI_PATH)"
	$(CMAKE) --build "$(DPF_BUILD_DIR)" --parallel

test-dpf: _check_dpf_submodules
	@echo ">> DPF-Test-Build + ctest unter ASan/UBSan (TEST_DIR=$(DPF_TEST_DIR))"
	$(CMAKE) -S "$(CURDIR)" -B "$(DPF_TEST_DIR)" \
		-DCMAKE_BUILD_TYPE=Debug \
		-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON \
		-DPL_BUILD_TESTS=ON \
		-DPL_RT_CHECK=OFF \
		-DCMAKE_C_FLAGS="$(DPF_SAN_FLAGS)" \
		-DCMAKE_CXX_FLAGS="$(DPF_SAN_FLAGS)" \
		-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
		-DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined" \
		-DCMAKE_MODULE_LINKER_FLAGS="-fsanitize=address,undefined" \
		-DDPF_PATH="$(DPF_PATH)" -DIMGUI_PATH="$(IMGUI_PATH)"
	$(CMAKE) --build "$(DPF_TEST_DIR)" --target pl_dpf_adapter_test --parallel
	$(CTEST) --test-dir "$(DPF_TEST_DIR)" -R "^dpf_adapter$$" --output-on-failure

# Installiert die DPF-Artefakte mit Standardnamen. ACHTUNG: VST3/LV2/Standalone
# teilen sich die Namen mit dem JUCE-Build und ersetzen diesen, wenn er zuvor
# installiert wurde. CLAP gibt es nur im DPF-Build.
install-dpf: dpf
	@echo ">> Installiere DPF-Artefakte nach DESTDIR='$(DESTDIR)' (PREFIX=$(PREFIX))"
	@mkdir -p "$(DESTDIR)$(INSTALL_CLAP)" "$(DESTDIR)$(INSTALL_VST3)" \
	          "$(DESTDIR)$(INSTALL_LV2)" "$(DESTDIR)$(INSTALL_BIN)"
	@rm -rf "$(DESTDIR)$(INSTALL_CLAP)/PitchLab.clap" \
	        "$(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3" \
	        "$(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2" \
	        "$(DESTDIR)$(INSTALL_BIN)/PitchLab-dpf"
	@if [ -e "$(DPF_ART_DIR)/PitchLab.clap" ]; then cp -a "$(DPF_ART_DIR)/PitchLab.clap" "$(DESTDIR)$(INSTALL_CLAP)/"; fi
	@if [ -e "$(DPF_ART_DIR)/PitchLab.vst3" ]; then cp -a "$(DPF_ART_DIR)/PitchLab.vst3" "$(DESTDIR)$(INSTALL_VST3)/"; fi
	@if [ -e "$(DPF_ART_DIR)/PitchLab.lv2" ];  then cp -a "$(DPF_ART_DIR)/PitchLab.lv2"  "$(DESTDIR)$(INSTALL_LV2)/";  fi
	@if [ -e "$(DPF_ART_DIR)/PitchLab" ];       then cp -a "$(DPF_ART_DIR)/PitchLab"       "$(DESTDIR)$(INSTALL_BIN)/PitchLab-dpf"; fi
	@echo ">> Installiert (sofern gebaut):"
	@echo "   $(DESTDIR)$(INSTALL_CLAP)/PitchLab.clap"
	@echo "   $(DESTDIR)$(INSTALL_VST3)/PitchLab.vst3"
	@echo "   $(DESTDIR)$(INSTALL_LV2)/PitchLab.lv2"
	@echo "   $(DESTDIR)$(INSTALL_BIN)/PitchLab-dpf"

# --------------------------------------------------------------------------
# Aufraeumen
# --------------------------------------------------------------------------
clean:
	@echo ">> Entferne Build-Verzeichnisse: $(BUILD_DIR) $(DEBUG_DIR) $(TEST_DIR) $(DPF_BUILD_DIR) $(DPF_TEST_DIR)"
	@rm -rf "$(BUILD_DIR)" "$(DEBUG_DIR)" "$(TEST_DIR)" "$(DPF_BUILD_DIR)" "$(DPF_TEST_DIR)"

distclean: clean
	@echo ">> distclean: Build-Verzeichnisse entfernt (keine weiteren Artefakte)."

# --------------------------------------------------------------------------
# Hilfe
# --------------------------------------------------------------------------
help:
	@echo "PitchLab Makefile - Ziele:"
	@echo "  make / make build   Release-Build (VST3, LV2, Standalone) -> $(BUILD_DIR)/"
	@echo "  make buildnn        wie build, aber mit PL_ENABLE_FORMANT_NN=ON"
	@echo "  make debug          Debug-Build -> $(DEBUG_DIR)/"
	@echo "  make test           Build mit PL_BUILD_TESTS=ON + ctest"
	@echo "  make testnn         wie test, aber mit PL_ENABLE_FORMANT_NN=ON"
	@echo "  make dpf            DPF-Adapter (CLAP/LV2/VST3/Standalone) ohne JUCE -> $(DPF_BUILD_DIR)/"
	@echo "  make test-dpf       DPF-Adapter-Test (DPF1..DPF6) unter ASan/UBSan"
	@echo "  make install-dpf    DPF-Artefakte nach \$$(DESTDIR)\$$(INSTALL_CLAP/VST3/LV2/BIN)"
	@echo "  make install        VST3/LV2/Standalone nach \$$(DESTDIR)\$$(INSTALL_*)"
	@echo "  make installnn      wie install, aber mit PL_ENABLE_FORMANT_NN=ON"
	@echo "  make uninstall      entfernt genau diese Artefakte"
	@echo "  make clean          Build-Verzeichnisse entfernen"
	@echo "  make distclean      wie clean"
	@echo "  make help           diese Uebersicht"
	@echo ""
	@echo "Variablen (Override, z. B. 'make JUCE_PATH=/pfad/zu/JUCE'):"
	@echo "  JUCE_PATH     = $(JUCE_PATH)"
	@echo "  NN            = $(NN)   (1 = neuronales Formant-Mapping aktiv)"
	@echo "  BUILD_TYPE    = $(BUILD_TYPE)"
	@echo "  PREFIX        = $(PREFIX)"
	@echo "  INSTALL_VST3  = $(INSTALL_VST3)"
	@echo "  INSTALL_LV2   = $(INSTALL_LV2)"
	@echo "  INSTALL_BIN   = $(INSTALL_BIN)"
	@echo "  DESTDIR       = $(DESTDIR)"
	@echo ""
	@echo "Hinweis: CLAP wird aktuell NICHT erzeugt (JUCE 8.0.12 kann kein CLAP)."
	@echo "         Es gibt daher bewusst kein 'install-clap'."
