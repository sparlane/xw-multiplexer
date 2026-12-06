PC_FILES        := wayland-server xkbcommon pixman-1 zlib libzstd
PC_FILES_VIEWER := wayland-client zlib libzstd gtk4

# `make` with no target builds the binaries; otherwise the first rule (a
# generated xdg-shell file) would be the default.
.DEFAULT_GOAL := all

# Default to GCC, but honour CC/CXX from the environment or command line
# (scan-build injects its analyzer wrappers that way).
ifeq ($(origin CC),default)
CC := gcc
endif
ifeq ($(origin CXX),default)
CXX := g++
endif

# Release flags: no sanitizers in xw-server / xw-view.  The checking builds
# (xw-*-lsan, xw-server-asan) add them; see LSAN_EXTRA and ASAN_EXTRA.
BASE_FLAGS := -O2 -g -ggdb -Wall -Wshadow -Werror -MMD -MP \
              $(shell pkg-config --cflags $(PC_FILES))
CFLAGS     := $(BASE_FLAGS)
CXXFLAGS   := $(BASE_FLAGS) -std=c++17 -pthread
LIBS            := $(shell pkg-config --libs $(PC_FILES)) -pthread
CXXFLAGS_VIEWER := $(BASE_FLAGS) -std=c++17 \
                   $(shell pkg-config --cflags $(PC_FILES_VIEWER))
LIBS_VIEWER     := $(shell pkg-config --libs $(PC_FILES_VIEWER))

# Generated protocol files (kept at repo root for simplicity)
GEN_SERVER_C := xdg-shell-server.c
GEN_SERVER_H := xdg-shell-server.h
GEN_CLIENT_C := xdg-shell-client.c
GEN_CLIENT_H := xdg-shell-client.h
GEN_C := $(GEN_SERVER_C) $(GEN_CLIENT_C)
GEN_H := $(GEN_SERVER_H) $(GEN_CLIENT_H)

XDG_XML := /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml

$(GEN_SERVER_C): $(XDG_XML)
	wayland-scanner private-code  < $< > $@

$(GEN_SERVER_H): $(XDG_XML)
	wayland-scanner server-header < $< > $@

$(GEN_CLIENT_C): $(XDG_XML)
	wayland-scanner private-code  < $< > $@

$(GEN_CLIENT_H): $(XDG_XML)
	wayland-scanner client-header < $< > $@

# Shared by server and viewer
COMMON_SRCS := common/frame_codec.cpp

# Server sources
SERVER_SRCS := $(COMMON_SRCS) \
               server/main.cpp \
               server/compositor.cpp \
               server/output.cpp \
               server/seat.cpp \
               server/xdg_shell.cpp \
               server/positioner.cpp \
               server/session.cpp \
               server/session_frames.cpp \
               server/session_clipboard.cpp \
               server/runner.cpp \
               server/data_device.cpp

# Viewer sources
VIEWER_SRCS := $(COMMON_SRCS) \
               viewer/main.cpp \
               viewer/connection.cpp \
               viewer/display.cpp \
               viewer/display_popup.cpp \
               viewer/display_clipboard.cpp \
               viewer/shm_buffers.cpp \
               viewer/input.cpp \
               viewer/picker.cpp

VIEWER_OBJS := $(VIEWER_SRCS:.cpp=.o) $(GEN_CLIENT_C:.c=.o)

SERVER_OBJS      := $(SERVER_SRCS:.cpp=.o)      $(GEN_SERVER_C:.c=.o)
SERVER_LSAN_OBJS := $(SERVER_SRCS:.cpp=.lsan.o) $(GEN_SERVER_C:.c=.lsan.o)
VIEWER_LSAN_OBJS := $(VIEWER_SRCS:.cpp=.vlsan.o) $(GEN_CLIENT_C:.c=.vlsan.o)
SERVER_ASAN_OBJS := $(SERVER_SRCS:.cpp=.asan.o) $(GEN_SERVER_C:.c=.asan.o)

# Make doesn't rebuild when flags change, so objects depend on a stamp file
# holding them, rewritten only when they differ: changing a flag (e.g. the
# sanitizers) rebuilds everything instead of mixing old and new objects.
FLAGS_STAMP := .build-flags
FLAGS_NOW    = $(CC) $(CXX) $(CLANG_CC) $(CLANG_CXX) $(CFLAGS) | $(CXXFLAGS) | $(CXXFLAGS_VIEWER) | $(LSAN_EXTRA) | $(VIEWER_LSAN_EXTRA) | $(ASAN_EXTRA)
$(FLAGS_STAMP): FORCE
	@echo '$(FLAGS_NOW)' | cmp -s - $@ || echo '$(FLAGS_NOW)' > $@
FORCE:
$(SERVER_OBJS) $(SERVER_LSAN_OBJS) $(SERVER_ASAN_OBJS) $(VIEWER_OBJS) $(VIEWER_LSAN_OBJS) \
  tests/test_viewer_conn-asan: $(FLAGS_STAMP)

# Server objects need the server header; viewer objects need the client header
$(SERVER_SRCS:.cpp=.o) $(SERVER_SRCS:.cpp=.lsan.o) $(SERVER_SRCS:.cpp=.asan.o) \
  xdg-shell-server.o xdg-shell-server.lsan.o xdg-shell-server.asan.o: $(GEN_SERVER_H)
$(VIEWER_SRCS:.cpp=.o) $(VIEWER_SRCS:.cpp=.vlsan.o) viewer/picker.o xdg-shell-client.o xdg-shell-client.vlsan.o: $(GEN_CLIENT_H)

# Pattern rules — viewer uses wayland-client flags, server uses wayland-server
viewer/%.o: viewer/%.cpp
	$(CXX) $(CXXFLAGS_VIEWER) -I. -c $< -o $@

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -I. -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -I. -c $< -o $@

# LSan + UBSan objects (UBSan reports are made fatal by tests/run_tests.sh)
LSAN_EXTRA := -fsanitize=leak,undefined

server/%.lsan.o: server/%.cpp
	$(CXX) $(CXXFLAGS) $(LSAN_EXTRA) -I. -c $< -o $@

common/%.lsan.o: common/%.cpp
	$(CXX) $(CXXFLAGS) $(LSAN_EXTRA) -I. -c $< -o $@

# The viewer's LSan build uses clang: GCC 13's LSan runtime recurses until
# the stack overflows when GTK dlopens a module using TLS (glibc 2.39), so a
# gcc-built xw-view-lsan crashes in gtk_init.  clang can't link LSan with the
# UBSan runtime, so UBSan traps instead (SIGILL, no report: rerun in a
# debugger to see where).
CLANG_CC          ?= clang
CLANG_CXX         ?= clang++
VIEWER_LSAN_EXTRA := -fsanitize=leak,undefined -fsanitize-trap=undefined

viewer/%.vlsan.o: viewer/%.cpp
	$(CLANG_CXX) $(CXXFLAGS_VIEWER) $(VIEWER_LSAN_EXTRA) -I. -c $< -o $@

common/%.vlsan.o: common/%.cpp
	$(CLANG_CXX) $(CXXFLAGS_VIEWER) $(VIEWER_LSAN_EXTRA) -I. -c $< -o $@

%.vlsan.o: %.c
	$(CLANG_CC) $(CFLAGS) $(VIEWER_LSAN_EXTRA) -I. -c $< -o $@

%.lsan.o: %.c
	$(CC) $(CFLAGS) $(LSAN_EXTRA) -I. -c $< -o $@

# ASan + UBSan objects: errors abort immediately (no recovery), frame pointers
# kept for readable stacks.  ASan includes LeakSanitizer.
ASAN_EXTRA := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer

server/%.asan.o: server/%.cpp
	$(CXX) $(CXXFLAGS) $(ASAN_EXTRA) -I. -c $< -o $@

common/%.asan.o: common/%.cpp
	$(CXX) $(CXXFLAGS) $(ASAN_EXTRA) -I. -c $< -o $@

%.asan.o: %.c
	$(CC) $(CFLAGS) $(ASAN_EXTRA) -I. -c $< -o $@

# Binaries
xw-server: $(SERVER_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LIBS)

xw-server-lsan: $(SERVER_LSAN_OBJS)
	$(CXX) $(CXXFLAGS) $(LSAN_EXTRA) -o $@ $^ $(LIBS)

xw-server-asan: $(SERVER_ASAN_OBJS)
	$(CXX) $(CXXFLAGS) $(ASAN_EXTRA) -o $@ $^ $(LIBS)

xw-view-lsan: $(VIEWER_LSAN_OBJS)
	$(CLANG_CXX) $(CXXFLAGS_VIEWER) $(VIEWER_LSAN_EXTRA) -o $@ $^ $(LIBS_VIEWER)

xw-view: $(VIEWER_OBJS)
	$(CXX) $(CXXFLAGS_VIEWER) -o $@ $^ $(LIBS_VIEWER)

all: xw-server xw-view

# Minimal test client (plain C, wayland-client only)
PC_CLIENT := wayland-client
CFLAGS_CLIENT := $(shell pkg-config --cflags $(PC_CLIENT))
LIBS_CLIENT   := $(shell pkg-config --libs   $(PC_CLIENT))

tests/test_client: tests/test_client.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -Wshadow -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_viewer_connect: tests/test_viewer_connect.c
	$(CC) -O0 -g -Wall -Wshadow $< -o $@

tests/test_titled_client: tests/test_titled_client.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -Wshadow -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_viewer_lifecycle: tests/test_viewer_lifecycle.c
	$(CC) -O0 -g -Wall -Wshadow $< -o $@

tests/test_viewer_multi: tests/test_viewer_multi.c
	$(CC) -O0 -g -Wall -Wshadow $< -o $@

tests/test_input: tests/test_input.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -Wshadow -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_pointer: tests/test_pointer.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -Wshadow -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_slow_viewer: tests/test_slow_viewer.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -Wshadow -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_clipboard_large: tests/test_clipboard_large.c
	$(CC) -O0 -g -Wall -Wshadow $(CFLAGS_CLIENT) $< -o $@ $(LIBS_CLIENT)

tests/test_viewer_conn: tests/test_viewer_conn.cpp viewer/connection.cpp viewer/connection.hpp common/wire.hpp
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. tests/test_viewer_conn.cpp viewer/connection.cpp -o $@

# Same unit test with viewer/connection.cpp under ASan + UBSan
tests/test_viewer_conn-asan: tests/test_viewer_conn.cpp viewer/connection.cpp viewer/connection.hpp common/wire.hpp
	$(CXX) -O1 -g -Wall -Wshadow -std=c++17 $(ASAN_EXTRA) -I. tests/test_viewer_conn.cpp viewer/connection.cpp -o $@

# xdg-shell client glue for C++ tests (plain C object, no sanitizers)
tests/xdg-shell-client.o: $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -Wshadow -I. $(CFLAGS_CLIENT) -c $(GEN_CLIENT_C) -o $@

tests/test_frame_codec: tests/test_frame_codec.cpp common/frame_codec.cpp common/frame_codec.hpp common/wire.hpp
	$(CXX) -O1 -g -Wall -Wshadow -std=c++17 -I. tests/test_frame_codec.cpp common/frame_codec.cpp -o $@ -lz -lzstd

tests/test_frame_damage: tests/test_frame_damage.cpp common/frame_codec.cpp common/frame_codec.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_frame_damage.cpp common/frame_codec.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT) -lz -lzstd

tests/test_primary_env: tests/test_primary_env.cpp common/frame_codec.cpp common/frame_codec.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) $(shell pkg-config --cflags xkbcommon) tests/test_primary_env.cpp common/frame_codec.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT) $(shell pkg-config --libs xkbcommon) -lz -lzstd

tests/test_positioner: tests/test_positioner.cpp server/positioner.cpp server/positioner.hpp $(GEN_SERVER_H)
	$(CXX) -O1 -g -Wall -Wshadow -std=c++17 -fsanitize=undefined -fno-sanitize-recover=all -I. tests/test_positioner.cpp server/positioner.cpp -o $@

tests/test_popup: tests/test_popup.cpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_popup.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_input_region: tests/test_input_region.cpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_input_region.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_seat_clients: tests/test_seat_clients.cpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_seat_clients.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_subsurface: tests/test_subsurface.cpp tests/harness.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_subsurface.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_clipboard_limit: tests/test_clipboard_limit.cpp tests/harness.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_clipboard_limit.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_viewer_uid: tests/test_viewer_uid.cpp tests/harness.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_viewer_uid.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_ping: tests/test_ping.cpp tests/harness.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_ping.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_idle_frames: tests/test_idle_frames.cpp tests/harness.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_idle_frames.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_version: tests/test_version.cpp tests/harness.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_version.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_scroll: tests/test_scroll.cpp tests/harness.hpp common/wire.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_scroll.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT)

tests/test_nested: tests/test_nested.cpp tests/harness.hpp common/wire.hpp common/frame_codec.cpp common/frame_codec.hpp tests/xdg-shell-client.o
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_nested.cpp common/frame_codec.cpp tests/xdg-shell-client.o -o $@ $(LIBS_CLIENT) -lz -lzstd

tests/test_hostile_client: tests/test_hostile_client.cpp
	$(CXX) -O0 -g -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) tests/test_hostile_client.cpp -o $@ $(LIBS_CLIENT)

TEST_BINS := tests/test_client tests/test_viewer_connect \
             tests/test_titled_client tests/test_viewer_lifecycle \
             tests/test_viewer_multi tests/test_input tests/test_pointer \
             tests/test_slow_viewer tests/test_clipboard_large \
             tests/test_viewer_conn tests/test_frame_codec tests/test_frame_damage \
             tests/test_primary_env tests/test_seat_clients tests/test_popup tests/test_input_region \
             tests/test_positioner tests/test_hostile_client tests/test_subsurface \
             tests/test_clipboard_limit tests/test_viewer_uid tests/test_ping \
             tests/test_idle_frames tests/test_version tests/test_scroll tests/test_nested

# Both sockets live in $XDG_RUNTIME_DIR; libwayland refuses to start without it.
RUNTIME_DIR = $${XDG_RUNTIME_DIR:?XDG_RUNTIME_DIR must be set to run the tests}

# Integration tests (tests/run_tests.sh runs them against one xw-server):
#  test_client          app commits a buffer, frame callback fires
#  test_viewer_connect  viewer connects, receives a frame
#  test_viewer_lifecycle  HELLO, SURFACE_NEW, TITLE, APP_ID, FRAME, DEL
#  test_viewer_multi    two viewers both receive frames
#  test_input           keyboard input forwarded viewer -> app
#  test_pointer         pointer button input forwarded viewer -> app
#  test_slow_viewer     a viewer that never reads doesn't stall the app or others
#  test_clipboard_large large clipboard payload split across writes is reassembled
#  test_frame_damage    damage-rect FRAMEs reconstruct the app's buffer exactly
#  test_primary_env     output size/scale and keymap follow the primary viewer
#  test_seat_clients    keyboard/pointer events reach the focused surface's client
#  test_popup           popup placement, reposition and viewer positions
#  test_input_region    input regions reach viewers in image coordinates
#  test_subsurface      sub-surface position, unmap and parent errors as a viewer sees them
#  test_clipboard_limit app clipboard data is bounded; every request gets one answer
#  test_viewer_uid      another user's viewer is refused (skipped unless root)
#  test_ping            viewers learn which apps don't answer xdg_wm_base.ping (own server)
#  test_idle_frames     frame callbacks slow down with no viewer attached (ping's server)
#  test_version         protocol version negotiation; unknown messages are skipped
#  test_scroll          scroll frames reach the app as its wl_pointer version allows
#  test_nested          xw-view end to end, inside a second xw-server
#  test_hostile_client  odd/abusive Wayland requests don't crash or corrupt the server
#  test_viewer_conn     viewer-side reader unit test (no server)
#  test_frame_codec     FRAME encode/decode unit test (no server)
#  test_positioner      xdg_positioner placement unit test (no server)
# The server must also exit 0 on SIGTERM.  `check` tests the release binary
# (no sanitizers); leak-check and asan-check run the same tests under UBSan.
check: xw-server xw-view $(TEST_BINS)
	@tests/run_tests.sh ./xw-server

# Leak-check: server (and, with a real compositor, viewer) built with LSan;
# LSan exits 23 at shutdown if any heap leak is found.
# The viewer step needs a compositor: without WAYLAND_DISPLAY it is skipped
# and xw-view-lsan (clang) isn't built.  viewer-check provides one.
LEAK_VIEWER := $(if $(WAYLAND_DISPLAY),xw-view-lsan)
leak-check: xw-server-lsan $(LEAK_VIEWER) xw-view $(TEST_BINS)
	@LSAN_OPTIONS="exitcode=23:leak_check_at_exit=1:suppressions=$(CURDIR)/tests/lsan-viewer.supp" \
	  tests/run_tests.sh --label leak-check --viewer ./xw-view-lsan ./xw-server-lsan

# leak-check with the viewer step, against a headless weston started for it
# (tests/with_weston.sh; needs weston and clang).
viewer-check:
	@tests/with_weston.sh $(MAKE) leak-check

# ASan + UBSan: the server and the viewer reader under AddressSanitizer
# (use-after-free, overflows, leaks) with UBSan errors fatal.
asan-check: xw-server-asan xw-view tests/test_viewer_conn-asan $(TEST_BINS)
	@ASAN_OPTIONS="detect_leaks=1:strict_string_checks=1:detect_stack_use_after_return=1" \
	  tests/run_tests.sh --label asan-check --conn-test ./tests/test_viewer_conn-asan ./xw-server-asan

clean:
	rm -f $(SERVER_OBJS) xw-server \
	      $(SERVER_LSAN_OBJS) xw-server-lsan \
	      $(VIEWER_OBJS) xw-view \
	      $(VIEWER_LSAN_OBJS) xw-view-lsan \
	      $(SERVER_ASAN_OBJS) xw-server-asan tests/test_viewer_conn-asan \
	      tests/test_client.o tests/test_client tests/test_viewer_connect \
	      tests/test_titled_client \
	      tests/test_viewer_lifecycle \
	      tests/test_viewer_multi \
	      tests/test_input \
	      tests/test_pointer \
	      tests/test_slow_viewer \
	      tests/test_clipboard_large \
	      tests/test_viewer_conn tests/test_frame_codec tests/test_frame_damage \
	      tests/test_primary_env tests/test_seat_clients tests/test_popup tests/test_input_region tests/test_positioner \
	      tests/test_hostile_client tests/test_subsurface tests/test_clipboard_limit tests/test_viewer_uid tests/test_ping tests/test_idle_frames tests/test_version tests/test_scroll tests/test_nested \
	      tests/xdg-shell-client.o \
	      $(GEN_C) $(GEN_H) \
	      *.d server/*.d viewer/*.d common/*.d common/*.o
	rm -rf scan-report $(SCAN_DIR)
	rm -f $(FUZZ_TARGETS) $(FUZZ_SERVER_OBJS) common/*.fuzz.o fuzz/*.d
	rm -rf fuzz/work
	rm -f $(FLAGS_STAMP)

# ---------------------------------------------------------------------------
# Fuzzing (libFuzzer, clang): fuzz/fuzz_frame_codec (FRAME decoding, as the
# viewer does it) and fuzz/fuzz_viewer_msgs (the server's handling of what a
# viewer sends; every server module but main.cpp, in-process).  `make fuzz`
# builds them; `make fuzz-run` runs each for FUZZ_SECONDS, starting from the
# seeds in fuzz/corpus/<target>; inputs it finds go to fuzz/work/<target>
# (ignored by git) and a crash to fuzz/crash-<target>-*.
# ---------------------------------------------------------------------------
FUZZ_TARGETS := fuzz/fuzz_frame_codec fuzz/fuzz_viewer_msgs
FUZZ_EXTRA   := -fsanitize=address,undefined -fno-sanitize-recover=undefined \
                -fno-omit-frame-pointer
FUZZ_SECONDS ?= 60
FUZZ_SERVER_OBJS := $(patsubst %.cpp,%.fuzz.o,$(filter-out server/main.cpp,$(SERVER_SRCS))) \
                    $(GEN_SERVER_C:.c=.fuzz.o)

server/%.fuzz.o: server/%.cpp $(GEN_SERVER_H) $(FLAGS_STAMP)
	$(CLANG_CXX) $(CXXFLAGS) $(FUZZ_EXTRA) -fsanitize=fuzzer-no-link -I. -c $< -o $@
common/%.fuzz.o: common/%.cpp $(FLAGS_STAMP)
	$(CLANG_CXX) $(CXXFLAGS) $(FUZZ_EXTRA) -fsanitize=fuzzer-no-link -I. -c $< -o $@
%.fuzz.o: %.c $(FLAGS_STAMP)
	$(CLANG_CC) $(CFLAGS) $(FUZZ_EXTRA) -fsanitize=fuzzer-no-link -I. -c $< -o $@

fuzz/fuzz_frame_codec: fuzz/fuzz_frame_codec.cpp common/frame_codec.fuzz.o
	$(CLANG_CXX) $(CXXFLAGS) $(FUZZ_EXTRA) -fsanitize=fuzzer -I. $(filter %.cpp %.o,$^) -o $@ -lz -lzstd
fuzz/fuzz_viewer_msgs: fuzz/fuzz_viewer_msgs.cpp $(FUZZ_SERVER_OBJS) $(GEN_SERVER_H)
	$(CLANG_CXX) $(CXXFLAGS) $(FUZZ_EXTRA) -fsanitize=fuzzer -I. \
	  fuzz/fuzz_viewer_msgs.cpp $(FUZZ_SERVER_OBJS) -o $@ $(LIBS)

fuzz: $(FUZZ_TARGETS)

fuzz-run: $(FUZZ_TARGETS)
	@set -e; for t in $(FUZZ_TARGETS); do \
	  n=$${t#fuzz/}; mkdir -p fuzz/work/$$n; \
	  echo "fuzz: $$n for $(FUZZ_SECONDS)s"; \
	  LSAN_OPTIONS=suppressions=fuzz/lsan.supp ./$$t -max_total_time=$(FUZZ_SECONDS) -print_final_stats=1 \
	    -artifact_prefix=fuzz/crash-$$n- fuzz/work/$$n fuzz/corpus/$$n; \
	done

# Header dependencies generated by -MMD
-include $(wildcard *.d server/*.d viewer/*.d common/*.d fuzz/*.d)

# Formatting: .clang-format at the repo root, applied to every tracked C/C++
# file.  CI runs format-check with clang-format 18; other major versions may
# format differently.
CLANG_FORMAT ?= clang-format
# Tracked files plus new, not-yet-added ones (but not ignored/generated files)
FORMAT_FILES  = $(shell git ls-files --cached --others --exclude-standard '*.c' '*.cpp' '*.h' '*.hpp')

format:
	$(CLANG_FORMAT) -i $(FORMAT_FILES)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FORMAT_FILES)

# Static analysis (CI runs both with LLVM 18).
#  tidy: clang-tidy with .clang-tidy over every built source; any finding fails.
#  scan: clang static analyzer (scan-build) over a full build of xw-server and
#        xw-view; any bug fails.  It builds a copy of the source tree in
#        .scan-build/ so it never touches (or races with) the normal objects.
#        The analysis itself always uses clang; --use-cc/--use-c++ only pick
#        the compiler that produces the throwaway objects.  HTML reports land
#        in scan-report/.
CLANG_TIDY ?= clang-tidy
SCAN_BUILD ?= scan-build
TIDY_C_SRCS   = $(wildcard tests/*.c)
NODEPS        = $(filter-out -MMD -MP,$(1))

tidy: $(GEN_H)
	$(CLANG_TIDY) --quiet $(SERVER_SRCS) -- $(call NODEPS,$(CXXFLAGS)) -I.
	$(CLANG_TIDY) --quiet $(VIEWER_SRCS) -- $(call NODEPS,$(CXXFLAGS_VIEWER)) -I.
	$(CLANG_TIDY) --quiet $(TIDY_C_SRCS) -- -Wall -Wshadow -I. $(CFLAGS_CLIENT)
	$(CLANG_TIDY) --quiet tests/test_viewer_conn.cpp tests/test_frame_codec.cpp tests/test_positioner.cpp -- -Wall -Wshadow -std=c++17 -I.
	$(CLANG_TIDY) --quiet tests/test_frame_damage.cpp tests/test_primary_env.cpp tests/test_seat_clients.cpp tests/test_popup.cpp tests/test_input_region.cpp tests/test_hostile_client.cpp tests/test_subsurface.cpp tests/test_clipboard_limit.cpp tests/test_viewer_uid.cpp tests/test_ping.cpp tests/test_idle_frames.cpp tests/test_version.cpp tests/test_scroll.cpp tests/test_nested.cpp -- -Wall -Wshadow -std=c++17 -I. $(CFLAGS_CLIENT) $(shell pkg-config --cflags xkbcommon)

SCAN_DIR := .scan-build

scan:
	rm -rf ./$(SCAN_DIR) && mkdir -p $(SCAN_DIR)
	git ls-files -z --cached --others --exclude-standard | xargs -0 cp --parents -t $(SCAN_DIR)
	$(SCAN_BUILD) --status-bugs -o $(CURDIR)/scan-report --use-cc=$(CC) --use-c++=$(CXX) \
	  $(MAKE) -C $(SCAN_DIR) xw-server xw-view

.PHONY: FORCE all check leak-check viewer-check asan-check fuzz fuzz-run clean format format-check tidy scan
