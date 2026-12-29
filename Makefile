# Makefile for UMVC3Hook - cross-compile Windows DLL with MinGW on Linux
# Targets: Release x64 (.asi), Debug x64

.DEFAULT_GOAL := all

UNAME_S := $(shell uname -s 2>/dev/null || echo Windows)
ifeq ($(filter MINGW% MSYS% CYGWIN%,$(UNAME_S)),)
CROSS ?= x86_64-w64-mingw32-
else
CROSS ?=
endif

CXX      := $(CROSS)g++
CC       := $(CROSS)gcc
WINDRES  := $(CROSS)windres
DLLTOOL  := $(CROSS)dlltool
AR       := $(CROSS)ar
STRIP    := $(CROSS)strip
HOST_CXX ?= c++
# Optional native sanitizer harness; this does not gate the production restore.
ROLLBACK_CHARACTER_RESTORE_TEST ?= 0
ZIP      ?= zip
GIT_COMMIT := $(shell git rev-parse HEAD 2>/dev/null || printf unknown)
GIT_DIRTY := $(if $(shell git status --porcelain --untracked-files=normal 2>/dev/null),1,0)
GIT_DIR := $(shell git rev-parse --git-dir 2>/dev/null)
GIT_HEAD_REF := $(shell git symbolic-ref -q HEAD 2>/dev/null)
# Git maintenance can move loose branch refs into packed-refs.
GIT_COMMIT_DEPS := $(if $(GIT_DIR),$(wildcard $(GIT_DIR)/HEAD $(GIT_DIR)/packed-refs $(if $(GIT_HEAD_REF),$(GIT_DIR)/$(GIT_HEAD_REF))))
VERSION    := 0.6.108
VERSION_RC := $(shell printf '%s.0' '$(VERSION)' | tr . ,)

SRCDIR    := UMVC3Hook
ENETDIR   := enet-1.3.18
BUILDDIR  := build
OBJDIR    := $(BUILDDIR)/obj
INCLUDE_FIX_DIR := $(BUILDDIR)/include_fix
INCLUDE_FIX_STAMP := $(INCLUDE_FIX_DIR)/.stamp
INCLUDE_FIX_HEADERS := $(INCLUDE_FIX_DIR)/Windows.h $(INCLUDE_FIX_DIR)/Psapi.h $(INCLUDE_FIX_DIR)/XInput.h

# Output: .asi is a renamed DLL loaded by Ultimate ASI Loader
OUTPUT    := Timestone.asi
UNSTRIPPED_OUTPUT := Timestone-unstripped.asi
UPDATER_OUTPUT := TimestoneInstall.exe
PACKAGE_OUTPUT := Timestone.zip
PACKAGE_NOTICES := $(BUILDDIR)/Timestone-THIRDPARTYNOTICES
LOADER_DLL := dinput8.dll
MAP_FILE  := Timestone.map

# --- Source files (from UMVC3Hook.vcxproj, Release|x64) ---

CPP_SRC   := \
	$(SRCDIR)/dllmain.cpp \
	$(SRCDIR)/IniReader.cpp \
	$(SRCDIR)/IniSafe.cpp \
	$(SRCDIR)/sigscan.cpp \
	$(SRCDIR)/pch.cpp \
	$(SRCDIR)/code/umvc3.cpp \
	$(SRCDIR)/code/umvc3menu.cpp \
	$(SRCDIR)/code/updater.cpp \
	$(SRCDIR)/code/LaunchMenu.cpp \
	$(SRCDIR)/code/launchmenu_utils.cpp \
	$(SRCDIR)/code/connect_roster.cpp \
	$(SRCDIR)/code/LaunchMenu_compact.cpp \
	$(SRCDIR)/code/launchmenu_dark.cpp \
	$(SRCDIR)/code/LaunchMenu_settings.cpp \
	$(SRCDIR)/code/launch_music.cpp \
	$(SRCDIR)/code/eSettingsManager.cpp \
	$(SRCDIR)/code/eNotifManager.cpp \
	$(SRCDIR)/code/UMVC3Camera.cpp \
	$(SRCDIR)/code/mk10utils.cpp \
	$(SRCDIR)/code/gameui.cpp \
	$(SRCDIR)/code/d3d9reset.cpp \
	$(SRCDIR)/code/shader_constants.cpp \
	$(SRCDIR)/code/d3d9ex.cpp \
	$(SRCDIR)/code/method_hook.cpp \
	$(SRCDIR)/code/environment_log.cpp \
	$(SRCDIR)/code/driver_vsync_check.cpp \
	$(SRCDIR)/code/mod_heap.cpp \
	$(SRCDIR)/code/frame_pacing.cpp \
	$(SRCDIR)/code/frame_schedule.cpp \
	$(SRCDIR)/code/framestepper.cpp \
	$(SRCDIR)/code/hotkeys.cpp \
	$(SRCDIR)/code/dtieditor.cpp \
	$(SRCDIR)/code/trainingboot.cpp \
	$(SRCDIR)/code/chrsel_imgui.cpp \
	$(SRCDIR)/code/escmenu_imgui.cpp \
	$(SRCDIR)/code/live_benchmark.cpp \
	$(SRCDIR)/code/chardata_check.cpp \
	$(SRCDIR)/code/keyboard_input.cpp \
	$(SRCDIR)/code/xinput_discovery.cpp \
	$(SRCDIR)/code/dinput_hid_stringfix.cpp \
	$(SRCDIR)/code/input_latch.cpp \
	$(SRCDIR)/code/input_drop_check.cpp \
	$(SRCDIR)/code/sanitize_log.cpp \
	$(SRCDIR)/code/log_upload.cpp \
	$(SRCDIR)/code/input_suggest.cpp \
	$(SRCDIR)/code/mouse_disable.cpp \
	$(SRCDIR)/code/lag_diagnostics.cpp \
	$(SRCDIR)/code/rollback_unit.cpp \
	$(SRCDIR)/code/controller.cpp \
	$(SRCDIR)/code/autotest.cpp \
	$(SRCDIR)/code/diag.cpp \
	$(SRCDIR)/code/rollback_snapdump.cpp \
	$(SRCDIR)/code/exception.cpp \
	$(SRCDIR)/code/thread_watch.cpp \
	$(SRCDIR)/code/rollback.cpp \
	$(SRCDIR)/code/rollback_cleanup.cpp \
	$(SRCDIR)/code/rollback_character_restore.cpp \
	$(SRCDIR)/code/rollback_diagnostics.cpp \
	$(SRCDIR)/code/rollback_hooks.cpp \
	$(SRCDIR)/code/rollback_memory.cpp \
	$(SRCDIR)/code/rollback_restore.cpp \
	$(SRCDIR)/code/rollback_resim.cpp \
	$(SRCDIR)/code/rollback_runtime.cpp \
	$(SRCDIR)/code/generator_tail_watch.cpp \
	$(SRCDIR)/code/rollback_tick.cpp \
	$(SRCDIR)/code/rollback_profile.cpp \
	$(SRCDIR)/code/rollback_rng.cpp \
	$(SRCDIR)/code/rollback_snapshot.cpp \
	$(SRCDIR)/code/rollback_sound.cpp \
	$(SRCDIR)/code/snapshot_reuse.cpp \
	$(SRCDIR)/code/opt_sound_stream.cpp \
	$(SRCDIR)/code/pain_voice.cpp \
	$(SRCDIR)/code/netplay.cpp \
	$(SRCDIR)/code/savedata.cpp \
	$(SRCDIR)/code/steam_lobby.cpp \
	$(SRCDIR)/code/text_filter.cpp \
	$(SRCDIR)/code/lobby_canvas.cpp \
	$(SRCDIR)/code/lobby_avatar.cpp \
	$(SRCDIR)/code/space_bg.cpp \
	$(SRCDIR)/code/chr_colors.cpp \
	$(SRCDIR)/code/lobby_ui.cpp \
	$(SRCDIR)/code/lobby_ui_settings.cpp \
	$(SRCDIR)/code/lobby_ui_replays.cpp \
	$(SRCDIR)/code/lobby_native.cpp \
	$(SRCDIR)/code/lobby_ime.cpp \
	$(SRCDIR)/code/lobby_room.cpp \
	$(SRCDIR)/code/lobby_local.cpp \
	$(SRCDIR)/code/replay.cpp \
	$(SRCDIR)/code/spectate.cpp \
	$(SRCDIR)/code/lobby_flow.cpp \
	$(SRCDIR)/code/lobby_challenger.cpp \
	$(SRCDIR)/code/native_charsel.cpp \
	$(SRCDIR)/code/roster_cells.cpp \
	$(SRCDIR)/code/native_result.cpp \
	$(SRCDIR)/code/steam_transport.cpp \
	$(SRCDIR)/code/discord_presence_format.cpp \
	$(SRCDIR)/code/discord_presence.cpp \
	$(SRCDIR)/code/online_rewards.cpp \
	$(SRCDIR)/code/load_diag.cpp \
	$(SRCDIR)/imgui/imgui.cpp \
	$(SRCDIR)/imgui/imgui_demo.cpp \
	$(SRCDIR)/imgui/imgui_draw.cpp \
	$(SRCDIR)/imgui/imgui_tables.cpp \
	$(SRCDIR)/imgui/imgui_widgets.cpp \
	$(SRCDIR)/imgui/imgui_impl_dx9.cpp \
	$(SRCDIR)/imgui/imgui_impl_dx11.cpp \
	$(SRCDIR)/imgui/imgui_impl_win32.cpp \
	$(SRCDIR)/kiero/kiero.cpp

C_SRC     := \
	$(SRCDIR)/third_party/stb_vorbis.c \
	$(SRCDIR)/kiero/minhook/src/hook.c \
	$(SRCDIR)/kiero/minhook/src/buffer.c \
	$(SRCDIR)/kiero/minhook/src/trampoline.c \
	$(SRCDIR)/kiero/minhook/src/hde/hde32.c \
	$(SRCDIR)/kiero/minhook/src/hde/hde64.c

RC_SRC    := $(BUILDDIR)/UMVC3Hook.rc

# --- Object files ---

CPP_OBJ   := $(CPP_SRC:$(SRCDIR)/%.cpp=$(OBJDIR)/%.o)
C_OBJ     := $(C_SRC:$(SRCDIR)/%.c=$(OBJDIR)/%.o)
ENET_OBJ  := $(ENETDIR)/callbacks.o \
             $(ENETDIR)/compress.o \
             $(ENETDIR)/host.o \
             $(ENETDIR)/list.o \
             $(ENETDIR)/packet.o \
             $(ENETDIR)/peer.o \
             $(ENETDIR)/protocol.o \
             $(ENETDIR)/win32.o
ENET_OBJ_FULL := $(addprefix $(OBJDIR)/, $(notdir $(ENET_OBJ)))
RC_OBJ    := $(OBJDIR)/UMVC3Hook.res

ALL_OBJ   := $(CPP_OBJ) $(C_OBJ) $(ENET_OBJ_FULL) $(RC_OBJ)
DEP_FILES := $(CPP_OBJ:.o=.d) $(C_OBJ:.o=.d) $(ENET_OBJ_FULL:.o=.d)
# An object without its compiler-generated dependency manifest is unsafe to
# reuse: header layout changes would otherwise be invisible to make.
MISSING_DEP_FILES := $(filter-out $(wildcard $(DEP_FILES)),$(DEP_FILES))
MISSING_DEP_OBJS  := $(MISSING_DEP_FILES:.d=.o)

# Flag changes (especially the C++ ABI) must rebuild every translation unit.
# Parallel builds must not compile until case-correct MinGW header aliases exist.
$(ALL_OBJ): Makefile | $(INCLUDE_FIX_STAMP)

# --- Include paths ---

INCLUDES  := \
	-I$(SRCDIR) \
	-I$(SRCDIR)/code \
	-I$(SRCDIR)/imgui \
	-I$(SRCDIR)/kiero \
	-I$(SRCDIR)/kiero/minhook/include \
	-I$(SRCDIR)/utils \
	-I$(ENETDIR)/include \
	-I$(BUILDDIR)/include_fix

# --- Preprocessor defines (Release) ---

DEFINES   := \
	-DNDEBUG \
	-DUMVC3HOOK_EXPORTS \
	-D_WINDOWS \
	-D_USRDLL \
	-D_CRT_SECURE_NO_WARNINGS \
	-D_CRT_NONSTDC_NO_WARNINGS \
	-D_MEMORY_NO_CRT \
	-D_WIN32_WINNT=0x0601 \
	-DWINVER=0x0601

# --- Compiler flags ---

# Keep the release ISA portable across netplay peers. In particular, do not use
# -march=native or -ffast-math: host-specific instructions and relaxed floating
# point semantics are both inappropriate for deterministic rollback simulation.
PERF_FLAGS := -O3 -flto=auto -fuse-linker-plugin -fipa-pta \
	-fdevirtualize-at-ltrans -fomit-frame-pointer \
	-ffunction-sections -fdata-sections
CXXFLAGS  := $(PERF_FLAGS) -std=c++20 -fpermissive -MMD -MP $(DEFINES) $(INCLUDES) -D_GLIBCXX_USE_CXX11_ABI=0 -DUMVC3HOOK_VERSION=\"$(VERSION)\" -DUMVC3HOOK_GIT_COMMIT=\"$(GIT_COMMIT)\" -DUMVC3HOOK_GIT_DIRTY=$(GIT_DIRTY) -Wall -Wno-unused-variable -Wno-unused-function
CFLAGS    := $(PERF_FLAGS) -MMD -MP $(DEFINES) $(INCLUDES) -Wall -Wno-unused-variable
LDFLAGS   := -shared -static-libgcc -static-libstdc++ -flto=auto -Werror=odr \
	-fuse-linker-plugin -Wl,--gc-sections -Wl,-O2 -Wl,-Map,$(MAP_FILE) \
	-static   # -shared -static: the driver's implicit -lmcfgthread then resolves statically (mingw mcf thread model)
STRIP_ASI := 1
LIBS      := \
	-lwinhttp \
	-lbcrypt \
	-ld3d9 \
	-ld3dcompiler \
	-lkernel32 \
	-luser32 \
	-limm32 \
	-lgdi32 \
	-ldbghelp \
	-lpsapi \
	-lcomctl32 \
	-lcomdlg32 \
	-ladvapi32 \
	-lshell32 \
	-lole32 \
	-loleaut32 \
	-luuid \
	-lwinmm \
	-lws2_32 \
	-lversion

# ##############################################################################
# Targets
# ##############################################################################

.PHONY: all clean release debug fix-includes force-missing-dependency-rebuild

force-missing-dependency-rebuild:

$(MISSING_DEP_OBJS): force-missing-dependency-rebuild

all:
	@if $(MAKE) --no-print-directory -q $(PACKAGE_OUTPUT); then \
		echo "=== No changes: release outputs are up to date ==="; \
	else \
		$(MAKE) --no-print-directory release; \
	fi

ifeq ($(ROLLBACK_CHARACTER_RESTORE_TEST),1)
.PHONY: character-restore-test
all: character-restore-test
character-restore-test: $(BUILDDIR)/test_character_restore
	./$(BUILDDIR)/test_character_restore

$(BUILDDIR)/test_character_restore: tools/test_character_restore.cpp \
	$(SRCDIR)/code/rollback_character_restore.cpp \
	$(SRCDIR)/code/rollback_character_restore.h \
	$(SRCDIR)/code/generated_character_tail_fields.inc Makefile
	@mkdir -p $(@D)
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror \
		-fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie \
		tools/test_character_restore.cpp $(SRCDIR)/code/rollback_character_restore.cpp -o $@
endif

ifeq ($(DISCORD_PRESENCE_TEST),1)
.PHONY: discord-presence-test
all: discord-presence-test
discord-presence-test: $(BUILDDIR)/test_discord_presence
	./$(BUILDDIR)/test_discord_presence

$(BUILDDIR)/test_discord_presence: tools/test_discord_presence.cpp \
	$(SRCDIR)/code/discord_presence_format.cpp \
	$(SRCDIR)/code/discord_presence_format.h Makefile
	@mkdir -p $(@D)
	$(HOST_CXX) -std=c++20 -O2 -Wall -Wextra -Werror \
		-I$(SRCDIR)/code -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie \
		tools/test_discord_presence.cpp $(SRCDIR)/code/discord_presence_format.cpp -o $@
endif

# ---------- Release build ----------

release: CXXFLAGS += -DNDEBUG
release: fix-includes $(OBJDIR) $(PACKAGE_OUTPUT)

# ---------- Debug build ----------

debug: CXXFLAGS  := -O0 -g -std=c++20 -MMD -MP $(DEFINES) $(INCLUDES) -Wall
debug: CFLAGS    := -O0 -g -MMD -MP $(DEFINES) $(INCLUDES) -Wall
debug: DEFINES   := -D_DEBUG -DUMVC3HOOK_EXPORTS -D_WINDOWS -D_USRDLL -D_CRT_SECURE_NO_WARNINGS
debug: STRIP_ASI := 0
debug: fix-includes $(OBJDIR) $(OUTPUT)

# ---------- Link ----------

$(OUTPUT): $(ALL_OBJ)
	$(CXX) $(LDFLAGS) -o $(UNSTRIPPED_OUTPUT) $^ $(LIBS)
	cp $(UNSTRIPPED_OUTPUT) $@.tmp
	@if [ "$(STRIP_ASI)" = "1" ]; then $(STRIP) --strip-all $@.tmp; fi
	mv $@.tmp $@
	@echo "=== Built: $(OUTPUT) ==="

# The installer: its window is the lobby's space backdrop, so it builds the
# plugin's space_bg.cpp and embeds the same star tile.
INSTALL_RC  := $(BUILDDIR)/TimestoneInstall.rc
INSTALL_RES := $(BUILDDIR)/TimestoneInstall.res.o
INSTALL_SRC := tools/timestone_install.cpp $(SRCDIR)/code/space_bg.cpp
INSTALL_DEPS := tools/install_ui.h tools/install_text.h $(SRCDIR)/imgui/imstb_truetype.h \
	$(SRCDIR)/code/space_bg.h $(SRCDIR)/code/lobby_canvas.h $(SRCDIR)/code/zip_reader.h
# The installers' own font: Medium for the text, Bold for titles and buttons.
INSTALL_FONTS := $(SRCDIR)/assets/BaiJamjuree-Medium.ttf $(SRCDIR)/assets/BaiJamjuree-Bold.ttf

$(INSTALL_RC): Makefile
	@mkdir -p $(@D)
	@printf '%s\n' \
		'1 VERSIONINFO' \
		'FILEVERSION     $(VERSION_RC)' \
		'PRODUCTVERSION  $(VERSION_RC)' \
		'FILEFLAGSMASK   0x3fL' \
		'FILEFLAGS       0x0L' \
		'FILEOS          0x40004L' \
		'FILETYPE        0x1L' \
		'FILESUBTYPE     0x0L' \
		'BEGIN' \
		'    BLOCK "StringFileInfo"' \
		'    BEGIN' \
		'        BLOCK "040904E4"' \
		'        BEGIN' \
		'            VALUE "FileDescription", "Timestone Install"' \
		'            VALUE "FileVersion", "$(VERSION)"' \
		'            VALUE "InternalName", "TimestoneInstall"' \
		'            VALUE "OriginalFilename", "TimestoneInstall.exe"' \
		'            VALUE "ProductName", "Timestone"' \
		'            VALUE "ProductVersion", "$(VERSION)"' \
		'        END' \
		'    END' \
		'    BLOCK "VarFileInfo"' \
		'    BEGIN' \
		'        VALUE "Translation", 0x409, 1252' \
		'    END' \
		'END' \
		'' \
		'1 24 "tools/TimestoneInstall.manifest"' \
		'SPACE_STARS RCDATA "UMVC3Hook/assets/space_stars_512.dxt1"' \
		'FONT_BODY RCDATA "UMVC3Hook/assets/BaiJamjuree-Medium.ttf"' \
		'FONT_TITLE RCDATA "UMVC3Hook/assets/BaiJamjuree-Bold.ttf"' > $@

$(INSTALL_RES): $(INSTALL_RC) tools/TimestoneInstall.manifest $(SRCDIR)/assets/space_stars_512.dxt1 $(INSTALL_FONTS)
	$(WINDRES) -O coff -i $< -o $@

$(UPDATER_OUTPUT): $(INSTALL_SRC) $(INSTALL_DEPS) $(INSTALL_RES) Makefile
	$(CXX) -O2 -fno-declone-ctor-dtor -flto -ffunction-sections -fdata-sections -std=c++20 \
		-Wall -Wextra -Wno-unused-function \
		-DWIN32_LEAN_AND_MEAN -DNOMINMAX -DUNICODE -D_UNICODE \
		-D_WIN32_WINNT=0x0601 -DWINVER=0x0601 \
		-DTIMESTONE_VERSION=\"$(VERSION)\" \
		-D_GLIBCXX_USE_CXX11_ABI=0 \
		-Itools -I$(SRCDIR)/code -I$(SRCDIR)/imgui \
		-static -mwindows \
		-Wl,--gc-sections -Wl,-s -o $@ $(INSTALL_SRC) $(INSTALL_RES) \
		-lwinhttp -lbcrypt -lgdi32 -lshell32 -lversion -lole32 -ladvapi32
	@echo "=== Built: $(UPDATER_OUTPUT) ==="

# The Linux installer: a native program with the same window, linked whole
# (X11 included) so it runs on any distribution, carried inside a shell
# script. Not part of `all`: it needs a host compiler and static X11
# libraries (libX11, libxcb, libXau, libXdmcp), which the plugin build does
# not. Build it with `make TimestoneInstall.sh`.
INSTALL_LINUX := $(BUILDDIR)/TimestoneInstallLinux
INSTALL_LINUX_SRC := tools/timestone_install_linux.cpp $(SRCDIR)/code/space_bg.cpp
INSTALL_LINUX_LIBS ?= -lX11 -lxcb -lXau -lXdmcp
INSTALL_SCRIPT := TimestoneInstall.sh

$(INSTALL_LINUX): $(INSTALL_LINUX_SRC) $(INSTALL_DEPS) \
		$(SRCDIR)/assets/space_stars_512.dxt1 $(INSTALL_FONTS) Makefile
	@mkdir -p $(@D)
	$(HOST_CXX) -O2 -std=c++20 -Wall -Wextra -Wno-unused-function -static \
		-DTIMESTONE_VERSION=\"$(VERSION)\" \
		-Itools -I$(SRCDIR)/code -I$(SRCDIR)/imgui -Wa,-I$(SRCDIR)/assets \
		-Wl,-s -o $@ $(INSTALL_LINUX_SRC) $(INSTALL_LINUX_LIBS)

$(INSTALL_SCRIPT): tools/timestone_install_stub.sh $(INSTALL_LINUX)
	cat $^ > $@.tmp
	mv $@.tmp $@
	@echo "=== Built: $(INSTALL_SCRIPT) ==="

# The notices ship under a Timestone- name so they are identifiable beside
# whatever else the package is unpacked next to. The installers leave them,
# and the installer itself, out of the game folder.
$(PACKAGE_NOTICES): THIRDPARTYNOTICES
	@mkdir -p $(dir $@)
	cp $< $@

$(PACKAGE_OUTPUT): $(LOADER_DLL) $(OUTPUT) $(UPDATER_OUTPUT) $(PACKAGE_NOTICES)
	rm -f $@
	$(ZIP) -j -0 $@ $^
	@echo "=== Built: $(PACKAGE_OUTPUT) ==="

# ---------- Compile C++ ----------

$(OBJDIR)/%.o: $(SRCDIR)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Recompile every object embedding UMVC3HOOK_GIT_COMMIT when HEAD or the
# current branch advances; otherwise snapdumps and diagnostics keep a stale stamp.
GIT_STAMPED_OBJS := $(addprefix $(OBJDIR)/code/,exception.o rollback_snapdump.o steam_lobby.o lag_diagnostics.o xinput_discovery.o)
$(GIT_STAMPED_OBJS): $(GIT_COMMIT_DEPS)

# ---------- Compile C ----------

$(OBJDIR)/%.o: $(SRCDIR)/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/third_party/stb_vorbis.o: $(SRCDIR)/third_party/stb_vorbis.c
	@mkdir -p $(@D)
	$(CC) $(filter-out -O3,$(CFLAGS)) -Os \
		-DSTB_VORBIS_NO_PUSHDATA_API -DSTB_VORBIS_MAX_CHANNELS=6 -c $< -o $@

# ---------- Compile enet C ----------

$(OBJDIR)/%.o: $(ENETDIR)/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

# ---------- Resource file ----------

$(BUILDDIR)/UMVC3Hook.rc: Makefile $(SRCDIR)/Timestone.manifest
	@mkdir -p $(@D)
	@printf '%s\n' \
		'1 VERSIONINFO' \
		'' \
		'FILEVERSION     $(VERSION_RC)' \
		'PRODUCTVERSION  $(VERSION_RC)' \
		'FILEFLAGSMASK   0x3fL' \
		'FILEFLAGS       0x0L' \
		'FILEOS          0x40004L' \
		'FILETYPE        0x2L' \
		'FILESUBTYPE     0x0L' \
		'BEGIN' \
		'    BLOCK "StringFileInfo"' \
		'    BEGIN' \
		'        BLOCK "040904E4"' \
		'        BEGIN' \
		'            VALUE "FileDescription", "Timestone Rollback"' \
		'            VALUE "FileVersion", "$(VERSION)"' \
		'            VALUE "InternalName", "Timestone"' \
		'            VALUE "OriginalFilename", "Timestone.asi"' \
		'            VALUE "ProductName", "Timestone"' \
		'            VALUE "ProductVersion", "$(VERSION)"' \
		'        END' \
		'    END' \
		'    BLOCK "VarFileInfo"' \
		'    BEGIN' \
		'        VALUE "Translation", 0x409, 1252' \
		'    END' \
		'END' \
		'' \
		'2 24 "UMVC3Hook/Timestone.manifest"' \
		'SPACE_STARS RCDATA "UMVC3Hook/assets/space_stars_512.dxt1"' > $@

$(RC_OBJ): $(BUILDDIR)/UMVC3Hook.rc $(SRCDIR)/resource.h $(SRCDIR)/assets/space_stars_512.dxt1 | $(INCLUDE_FIX_STAMP)
	@mkdir -p $(@D)
	$(WINDRES) --include-dir $(SRCDIR) --include-dir $(INCLUDE_FIX_DIR) -O coff -i $< -o $@

# ---------- Include case fix ----------
# MinGW headers on Linux are lowercase; some source files include Windows.h / Psapi.h
# We create symlinks so the case-sensitive compiler finds them.

MINGW_INCLUDE := $(shell $(CC) -E -x c - -v < /dev/null 2>&1 | \
	sed -n 's/^ //p' | while read d; do [ -f "$$d/windows.h" ] && { printf '%s' "$$d"; break; }; done)

fix-includes: $(INCLUDE_FIX_STAMP)

ifeq ($(filter MINGW% MSYS% CYGWIN%,$(UNAME_S)),)
$(INCLUDE_FIX_STAMP): $(INCLUDE_FIX_HEADERS)
	@touch $@

$(INCLUDE_FIX_DIR)/Windows.h:
	@mkdir -p $(INCLUDE_FIX_DIR)
	@ln -sf "$(MINGW_INCLUDE)/windows.h" $@

$(INCLUDE_FIX_DIR)/Psapi.h:
	@mkdir -p $(INCLUDE_FIX_DIR)
	@ln -sf "$(MINGW_INCLUDE)/psapi.h" $@

$(INCLUDE_FIX_DIR)/XInput.h:
	@mkdir -p $(INCLUDE_FIX_DIR)
	@ln -sf "$(MINGW_INCLUDE)/xinput.h" $@
else
$(INCLUDE_FIX_STAMP):
	@mkdir -p $(INCLUDE_FIX_DIR)
	@touch $@
endif

$(OBJDIR):
	mkdir -p $(OBJDIR)

-include $(DEP_FILES)

# ---------- Clean ----------

clean:
	rm -rf $(BUILDDIR) $(OUTPUT) $(UNSTRIPPED_OUTPUT) $(UPDATER_OUTPUT) $(PACKAGE_OUTPUT) $(MAP_FILE) $(INSTALL_SCRIPT)

# ---------- Install (example path - adjust to your UMVC3 install) ----------

INSTALL_DIR ?= ../ULTIMATE MARVEL VS. CAPCOM 3

install: $(OUTPUT) $(UPDATER_OUTPUT)
	cp "$(OUTPUT)" "$(INSTALL_DIR)/"
	cp "$(UPDATER_OUTPUT)" "$(INSTALL_DIR)/"

# ---------- Help ----------

help:
	@echo "Targets:"
	@echo "  all         - Build release (default)"
	@echo "  release     - Release build and Timestone.zip package"
	@echo "  debug       - Debug build (-O0 -g)"
	@echo "  clean       - Remove build artifacts"
	@echo "  install     - Copy .asi to UMVC3 game directory"
	@echo ""
	@echo "Variables:"
	@echo "  INSTALL_DIR - UMVC3 install path (default: ~/.steam/...)"
	@echo ""
	@echo "Dependencies:"
	@echo "  Requires a MinGW-w64 toolchain (gcc, g++, windres, binutils) and zip; see flake.nix"
