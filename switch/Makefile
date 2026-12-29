# SPDX-License-Identifier: GPL-2.0-or-later
# Tony Hawk's Underground for Switch.
#
# Targets:
#   make game           ../build/switch/thug-nx.nro: runtime, generated units (../out/generated), renderer
#   make game TEST=1    thug-nx-test.nro, which reads env.txt (docs/STATUS.md)
#   make gen-check      compile the generated game units only (no link)
#   make clean
#
# Environment:
#   DEVKITPRO       devkitPro root (default /opt/devkitpro)
#   CLANG_BIN       Clang executable for AOT objects (default clang-18)
#   SWITCH_CLANG    wrapper script (default ../tools/switch-clang)
#   HOST_CLANG      host C++ compiler for test-host (default clang++)

DEVKITPRO ?= /opt/devkitpro
DEVKITA64 := $(DEVKITPRO)/devkitA64
TOOLS     := $(DEVKITPRO)/tools/bin

TARGET := fepor-nx-shell
BUILD     := ../build/switch

ARCH    := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -ftls-model=local-exec
COMMON  := -g -O2 -Wall -Wextra -Wno-unused-parameter -ffunction-sections -fdata-sections -MMD -MP \
           -D__SWITCH__ -isystem $(DEVKITPRO)/libnx/include -Iinclude
CXX      := $(DEVKITA64)/bin/aarch64-none-elf-g++
CXXFLAGS := $(COMMON) $(ARCH) -std=c++20 -fexceptions
LDFLAGS  := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH)
LIBS     := -ldeko3d$(DEKO_DEBUG) -lnx
# newlib keeps its position-independent libraries here. devkitA64's GCC looked there
# by itself up to 16.1; without them the link fails with "dynamic relocations".
PIC_LIBDIR := $(DEVKITPRO)/devkitA64/aarch64-none-elf/lib/pic
LIBDIRS  := -L$(DEVKITPRO)/libnx/lib -L$(PIC_LIBDIR)

SWITCH_CLANG ?= ../tools/switch-clang
CLANG_BIN    ?= clang
GEN_DIR      := ../out/generated
PYTHON       ?= python3
export CLANG_BIN
export DEVKITPRO

# ---- LTO and PGO ----
# LTO=1 (default): every Clang object is ThinLTO bitcode; the GNU ld link loads
# the LLVM 18 gold plugin (package llvm-18-linker-tools; set LLVMGOLD if it is
# not at the default path). LTO=0 builds plain objects without the plugin.
# PGO_PROFILE: merged Clang profile (out/pgo/fepor.profdata from
# tools/pgo_train.sh). If the file exists, Clang objects compile with
# -fprofile-use (profiles come from a host run and match the AArch64 objects);
# PGO=0 forces it off.
LTO         ?= 1
PGO_PROFILE ?= ../out/pgo/thug.profdata
PGO         ?= $(if $(wildcard $(PGO_PROFILE)),1,0)
LLVMGOLD    ?= /usr/lib/LLVMgold.so
ifeq ($(LTO),1)
LTO_FLAGS := -flto=thin
LTO_LINK  := -Wl,-plugin,$(LLVMGOLD) -Wl,-plugin-opt=thinlto -Wl,-plugin-opt=O3 -Wl,-plugin-opt=mcpu=cortex-a57
# The hot code of the game is 200 functions in 50 MB. The parts of a function that the profile never saw go elsewhere
# (HOT=1), and the functions that a console log shows running lie side by side (tools/hot_order.py).
HOT ?= 1
ifeq ($(HOT),1)
LTO_LINK += -Wl,-plugin-opt=-enable-split-machine-functions -Wl,-plugin-opt=-mfs-psi-cutoff=0 -Wl,--section-ordering-file,hot_functions.ld
endif
endif
ifeq ($(PGO),1)
ifeq ($(wildcard $(PGO_PROFILE)),)
$(error PGO=1 but profile $(PGO_PROFILE) is missing; run tools/pgo_train.sh or set PGO=0)
endif
PGO_FLAGS := -fprofile-use=$(PGO_PROFILE) -Wprofile-instr-out-of-date -Wno-profile-instr-missing -Wno-profile-instr-unprofiled \
             -mllvm -static-func-full-module-prefix=false
endif
# Profile file as a build dependency: the flag stamps below record its mtime and
# size, so a new profile rebuilds the objects that were compiled with the old one.
PGO_DEP := $(if $(filter 1,$(PGO)),$(PGO_PROFILE))

SHELL_SRC  := source/main.cpp
SHELL_OBJS := $(BUILD)/main.o $(BUILD)/log.o

# Generated game code needs these flags too: -fwrapv and -fno-strict-aliasing
# are the ones the MKDD-NX notes use for recompiled code.
AOT_FLAGS := -O3 -fno-unroll-loops -fomit-frame-pointer -ffp-contract=off -fno-math-errno -fexceptions -ffunction-sections -fdata-sections -MMD -MP \
             -fwrapv -fno-strict-aliasing -Iinclude -Ithird_party/fepor
AOT_SRC   := aot/probe.cpp aot/probe_stubs.cpp third_party/fepor/fp.cpp third_party/fepor/guest_shim.cpp
AOT_OBJS  := $(addprefix $(BUILD)/aot/,$(notdir $(AOT_SRC:.cpp=.o)))
# Generated game units: the probe objects stay plain AOT_FLAGS; the game units
# add LTO/PGO so the profile can inline and lay out the recompiled code.
GEN_FLAGS := $(AOT_FLAGS) $(LTO_FLAGS) $(PGO_FLAGS)

.PHONY: all aot test-host gen-check clean

all: $(TARGET).nro
aot: $(TARGET)-aotprobe.nro

$(BUILD) $(BUILD)/aot:
	mkdir -p $@

$(BUILD)/main.o: $(SHELL_SRC) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/main_aot.o: $(SHELL_SRC) | $(BUILD)
	$(CXX) $(CXXFLAGS) -DFEPOR_AOT_PROBE -c $< -o $@

$(BUILD)/log.o: source/log.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Clang AOT objects: the same language subset as generated game code.
$(BUILD)/aot/%.o: aot/%.cpp | $(BUILD)/aot
	$(SWITCH_CLANG) $(AOT_FLAGS) -c $< -o $@

$(BUILD)/aot/%.o: third_party/fepor/%.cpp | $(BUILD)/aot
	$(SWITCH_CLANG) $(AOT_FLAGS) -c $< -o $@

$(TARGET).elf: $(SHELL_OBJS)
	$(CXX) $(LDFLAGS) -Wl,-Map,$(BUILD)/$(TARGET).map $^ $(LIBDIRS) $(LIBS) -o $@

$(TARGET)-aotprobe.elf: $(BUILD)/main_aot.o $(BUILD)/log.o $(AOT_OBJS)
	$(CXX) $(LDFLAGS) -Wl,-Map,$(BUILD)/$(TARGET)-aotprobe.map $^ $(LIBDIRS) $(LIBS) -o $@

$(TARGET).nacp: | $(BUILD)
	$(TOOLS)/nacptool --create "FEPoR-Switch" "fepor-switch" "0.0.1" $@

$(TARGET)-aotprobe.nacp: | $(BUILD)
	$(TOOLS)/nacptool --create "FEPoR-Switch AOT probe" "fepor-switch" "0.0.1" $@

$(TARGET).nro: $(TARGET).elf $(TARGET).nacp
	$(TOOLS)/elf2nro $< $@ --nacp=$(TARGET).nacp

$(TARGET)-aotprobe.nro: $(TARGET)-aotprobe.elf $(TARGET)-aotprobe.nacp
	$(TOOLS)/elf2nro $< $@ --nacp=$(TARGET)-aotprobe.nacp

# Host-side check of the same probe: proves the semantics without a console.
HOST_CLANG ?= clang++
HOST_SRC := aot/probe.cpp aot/probe_stubs.cpp third_party/fepor/fp.cpp third_party/fepor/guest_shim.cpp aot/host_main.cpp

test-host: | $(BUILD)
	mkdir -p $(BUILD)/host
	$(HOST_CLANG) -std=c++20 -O2 -fexceptions -Wall -Wextra -Wno-unused-parameter \
		-Iinclude -Ithird_party/fepor $(HOST_SRC) -o $(BUILD)/host/aot_probe
	$(BUILD)/host/aot_probe

# Compile every generated game unit for AArch64 with Clang. Linking waits for the
# portable C++ runtime (phase P2), so this target only proves the generated corpus
# is valid Clang C++ for the Switch CPU.
# Usage: make -C switch gen-check [GEN_DIR=../out/generated]
GEN_UNITS := $(wildcard $(GEN_DIR)/unit_*.cpp)
GEN_SRC   := $(GEN_UNITS) $(GEN_DIR)/dispatch.cpp
GEN_OBJ   := $(patsubst $(GEN_DIR)/%.cpp,$(BUILD)/gen/%.o,$(GEN_SRC))
# Records which folder the objects in $(BUILD)/gen came from, so switching
# GEN_DIR rebuilds them instead of reusing stale objects.
GEN_STAMP := $(BUILD)/gen/.gen_dir

ifeq ($(strip $(GEN_UNITS)),)
gen-check:
	@echo "gen-check: no generated units in $(GEN_DIR); run tools/gen_game.sh first" >&2; exit 1
else
gen-check: $(GEN_OBJ)
	@echo "gen-check: $(words $(GEN_SRC)) files compile for AArch64"
endif

.PHONY: FORCE
FORCE:

$(GEN_STAMP): FORCE | $(BUILD)/gen
	@printf '%s\n%s\n' '$(abspath $(GEN_DIR))' '$(GEN_FLAGS)' > $@.tmp
	@if [ -n '$(PGO_DEP)' ]; then stat -c 'profile %Y %s' '$(PGO_DEP)' >> $@.tmp; fi
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

# The recompiler saves and reloads every register around every call. trim_calls.py
# leaves out the copies nobody reads and writes the result to $(TRIM_DIR); it only
# touches files whose text changed.
TRIM_DIR   := $(BUILD)/trim
TRIM_STAMP := $(TRIM_DIR)/.done
TRIM_UNITS := $(patsubst $(GEN_DIR)/%,$(TRIM_DIR)/%,$(GEN_UNITS))
$(TRIM_STAMP): $(GEN_UNITS) ../tools/trim_calls.py ../tools/patch_units.py $(GEN_STAMP) | $(BUILD)
	$(PYTHON) ../tools/patch_units.py names $(GEN_DIR)
	$(PYTHON) ../tools/trim_calls.py $(GEN_DIR) $(TRIM_DIR)
	@touch $@
$(TRIM_UNITS): $(TRIM_STAMP) ;

$(BUILD)/gen/dispatch.o: $(GEN_DIR)/dispatch.cpp $(GEN_STAMP) | $(BUILD)/gen
	$(SWITCH_CLANG) $(GEN_FLAGS) -Wno-everything -Wbackend-plugin -I$(GEN_DIR) -c $< -o $@

$(BUILD)/gen/unit_%.o: $(TRIM_DIR)/unit_%.cpp include/fepor/ppc.h $(GEN_STAMP) | $(BUILD)/gen
	$(SWITCH_CLANG) $(GEN_FLAGS) -Wno-everything -Wbackend-plugin -I$(GEN_DIR) -c $< -o $@

$(BUILD)/gen: | $(BUILD)
	mkdir -p $@

# ---- Game build (phase P3): the portable runtime, the generated game units
# and the deko3d renderer in one NRO. The runtime headers use Clang vector
# types (third_party/fepor/ppc.h), so every game object is built with Clang;
# devkitA64 GCC only links. The renderer shaders are compiled by uam at build
# time and embedded as a byte header (uam does not run on the console).
GAME_TARGET := ../build/switch/thug-nx$(if $(TEST),-test)
uam         := $(TOOLS)/uam
SHADER_DIR  := render/shaders
SHADER_HEADER := $(BUILD)/shaders_embedded.h
SHADER_SRC  := $(wildcard $(SHADER_DIR)/*.frag) $(wildcard $(SHADER_DIR)/*.vert) \
               $(wildcard $(SHADER_DIR)/*.glsl) $(wildcard $(SHADER_DIR)/*.txt) ../tools/embed_shaders.py

RUNTIME_MODULES := native clock trace machine boot disc_copy rvz zstd thug abi sched intr hle hw gx tex tev_glsl di exi card si dsp ax ai
GAME_RT_OBJ     := $(addprefix $(BUILD)/game/rt/,$(addsuffix .o,$(RUNTIME_MODULES)))
GAME_RENDER_OBJ := $(addprefix $(BUILD)/game/render/,$(addsuffix .o, \
                   render_dk render_setup render_shaders render_textures texture_pack png_image render_draw render_sprites render_present render_effects smaa_tables \
                   render_stats pc_profile render_join sprite_layout mesh_info image_pool frame_queue audio_out input keyboard users loading_art menu button_pictures save_cards glow_run alpha_area saltynx))
GAME_MAIN_OBJ   := $(BUILD)/game/runtime_main$(if $(TEST),_test).o
GAME_AOT_OBJ    := $(BUILD)/aot/fp.o
# The game build links only the original (4:3) generated code set. Calls go
# directly to the guest functions, with no per-call widescreen wrapper branch.
GAME_OBJS       := $(GAME_MAIN_OBJ) $(GAME_RENDER_OBJ) $(GAME_RT_OBJ) $(GEN_OBJ) $(GAME_AOT_OBJ)
GAME_FLAGS      := -O3 -fomit-frame-pointer -ffp-contract=off -fno-math-errno -fexceptions -ffunction-sections -fdata-sections -MMD -MP -D__SWITCH__ \
                   -fwrapv -fno-strict-aliasing -isystem $(DEVKITPRO)/libnx/include \
                   -Iinclude -Iruntime/include -Irender -I$(BUILD)
GAME_CLANG_FLAGS := $(GAME_FLAGS) $(LTO_FLAGS) $(PGO_FLAGS)

.PHONY: game

game: $(GAME_TARGET).nro

$(BUILD)/game $(BUILD)/game/rt $(BUILD)/game/render: | $(BUILD)
	mkdir -p $@

# Records the game object flags (LTO, PGO, profile mtime/size), so switching
# LTO/PGO or writing a new profile rebuilds runtime/render/main objects too.
GAME_FLAGS_STAMP := $(BUILD)/game/.flags
$(GAME_FLAGS_STAMP): FORCE | $(BUILD)/game
	@printf '%s\n' '$(GAME_CLANG_FLAGS)' > $@.tmp
	@if [ -n '$(PGO_DEP)' ]; then stat -c 'profile %Y %s' '$(PGO_DEP)' >> $@.tmp; fi
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

# Track package replacements even when an archive has an older package timestamp.
UAM_STAMP := $(BUILD)/.uam-version
DEKO_STAMP := $(BUILD)/.deko-version
$(UAM_STAMP): TOOL_PATH := $(uam)
$(DEKO_STAMP): TOOL_PATH := $(DEVKITPRO)/libnx/lib/libdeko3d.a
$(UAM_STAMP) $(DEKO_STAMP): FORCE | $(BUILD)
	@stat -L -c '%n %s %y %z' '$(TOOL_PATH)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(SHADER_HEADER): $(SHADER_SRC) $(UAM_STAMP) | $(BUILD)
	$(PYTHON) ../tools/embed_shaders.py $(uam) $(SHADER_DIR) $@

$(BUILD)/game/rt/%.o: runtime/src/%.cpp $(GAME_FLAGS_STAMP) | $(BUILD)/game/rt
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(BUILD)/game/render/%.o: render/%.cpp $(SHADER_HEADER) $(GAME_FLAGS_STAMP) | $(BUILD)/game/render
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(GAME_MAIN_OBJ): source/runtime_main.cpp $(SHADER_HEADER) $(GAME_FLAGS_STAMP) | $(BUILD)/game
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) $(if $(TEST),-DTHUG_TEST) -c $< -o $@

GAME_ICON ?= $(wildcard icon.jpg)
$(GAME_TARGET).elf: $(GAME_OBJS) $(DEKO_STAMP) hot_functions.ld
	$(CXX) $(LDFLAGS) $(LTO_LINK) -Wl,--gc-sections -Wl,-Map,$(GAME_TARGET).map $(filter-out $(DEKO_STAMP) hot_functions.ld,$^) $(LIBDIRS) $(LIBS) -o $@

$(GAME_TARGET).nacp: Makefile | $(BUILD)
	$(TOOLS)/nacptool --create "Tony Hawk's Underground" "THUG-Switch" "1.0.0" $@

$(GAME_TARGET).nro: $(GAME_TARGET).elf $(GAME_TARGET).nacp $(GAME_ICON) Makefile
	$(TOOLS)/elf2nro $< $@ --nacp=$(GAME_TARGET).nacp$(if $(GAME_ICON), --icon=$(GAME_ICON))

clean:
	rm -rf $(BUILD) $(TARGET).nro $(TARGET).elf $(TARGET).nacp $(TARGET).map \
		$(TARGET)-aotprobe.nro $(TARGET)-aotprobe.elf $(TARGET)-aotprobe.nacp $(TARGET)-aotprobe.map \
		$(GAME_TARGET).nro $(GAME_TARGET).elf $(GAME_TARGET).nacp $(GAME_TARGET).map

-include $(wildcard $(BUILD)/*.d) $(wildcard $(BUILD)/aot/*.d) $(wildcard $(BUILD)/gen/*.d) \
	$(wildcard $(BUILD)/game/*.d) $(wildcard $(BUILD)/game/rt/*.d) $(wildcard $(BUILD)/game/render/*.d)
