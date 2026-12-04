PC_FILES        := wayland-server xkbcommon pixman-1 zlib
PC_FILES_VIEWER := wayland-client zlib gtk4

CC  := gcc
CXX := g++

BASE_FLAGS := -O2 -g -ggdb -Wall -Werror -fsanitize=undefined -MMD -MP \
              $(shell pkg-config --cflags $(PC_FILES))
CFLAGS     := $(BASE_FLAGS)
CXXFLAGS   := $(BASE_FLAGS) -std=c++17
LIBS            := $(shell pkg-config --libs $(PC_FILES))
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

# Server sources
SERVER_SRCS := server/main.cpp \
               server/compositor.cpp \
               server/output.cpp \
               server/seat.cpp \
               server/xdg_shell.cpp \
               server/session.cpp \
               server/data_device.cpp

# Viewer sources
VIEWER_SRCS := viewer/main.cpp \
               viewer/connection.cpp \
               viewer/display.cpp \
               viewer/input.cpp \
               viewer/picker.cpp

VIEWER_OBJS := $(VIEWER_SRCS:.cpp=.o) $(GEN_CLIENT_C:.c=.o)

SERVER_OBJS      := $(SERVER_SRCS:.cpp=.o)      $(GEN_SERVER_C:.c=.o)
SERVER_LSAN_OBJS := $(SERVER_SRCS:.cpp=.lsan.o) $(GEN_SERVER_C:.c=.lsan.o)
VIEWER_LSAN_OBJS := $(VIEWER_SRCS:.cpp=.lsan.o) $(GEN_CLIENT_C:.c=.lsan.o)

# Server objects need the server header; viewer objects need the client header
$(SERVER_SRCS:.cpp=.o) $(SERVER_SRCS:.cpp=.lsan.o) xdg-shell-server.o xdg-shell-server.lsan.o: $(GEN_SERVER_H)
$(VIEWER_SRCS:.cpp=.o) $(VIEWER_SRCS:.cpp=.lsan.o) viewer/picker.o xdg-shell-client.o xdg-shell-client.lsan.o: $(GEN_CLIENT_H)

# Pattern rules — viewer uses wayland-client flags, server uses wayland-server
viewer/%.o: viewer/%.cpp
	$(CXX) $(CXXFLAGS_VIEWER) -I. -c $< -o $@

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -I. -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -I. -c $< -o $@

# LSan-instrumented objects (same flags + -fsanitize=leak)
LSAN_EXTRA := -fsanitize=leak

server/%.lsan.o: server/%.cpp
	$(CXX) $(CXXFLAGS) $(LSAN_EXTRA) -I. -c $< -o $@

viewer/%.lsan.o: viewer/%.cpp
	$(CXX) $(CXXFLAGS_VIEWER) $(LSAN_EXTRA) -I. -c $< -o $@

%.lsan.o: %.c
	$(CC) $(CFLAGS) $(LSAN_EXTRA) -I. -c $< -o $@

# Binaries
xw-server: $(SERVER_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LIBS)

xw-server-lsan: $(SERVER_LSAN_OBJS)
	$(CXX) $(CXXFLAGS) $(LSAN_EXTRA) -o $@ $^ $(LIBS)

xw-view-lsan: $(VIEWER_LSAN_OBJS)
	$(CXX) $(CXXFLAGS_VIEWER) $(LSAN_EXTRA) -o $@ $^ $(LIBS_VIEWER)

xw-view: $(VIEWER_OBJS)
	$(CXX) $(CXXFLAGS_VIEWER) -o $@ $^ $(LIBS_VIEWER)

all: xw-server xw-view

# Minimal test client (plain C, wayland-client only)
PC_CLIENT := wayland-client
CFLAGS_CLIENT := $(shell pkg-config --cflags $(PC_CLIENT))
LIBS_CLIENT   := $(shell pkg-config --libs   $(PC_CLIENT))

tests/test_client: tests/test_client.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -D_GNU_SOURCE -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_viewer_connect: tests/test_viewer_connect.c
	$(CC) -O0 -g -Wall $< -o $@

tests/test_titled_client: tests/test_titled_client.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -D_GNU_SOURCE -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_viewer_lifecycle: tests/test_viewer_lifecycle.c
	$(CC) -O0 -g -Wall $< -o $@

tests/test_viewer_multi: tests/test_viewer_multi.c
	$(CC) -O0 -g -Wall $< -o $@

tests/test_input: tests/test_input.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -D_GNU_SOURCE -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_pointer: tests/test_pointer.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -D_GNU_SOURCE -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_slow_viewer: tests/test_slow_viewer.c $(GEN_CLIENT_C) $(GEN_CLIENT_H)
	$(CC) -O0 -g -Wall -I. $(CFLAGS_CLIENT) $< $(GEN_CLIENT_C) -o $@ $(LIBS_CLIENT)

tests/test_clipboard_large: tests/test_clipboard_large.c
	$(CC) -O0 -g -Wall $(CFLAGS_CLIENT) $< -o $@ $(LIBS_CLIENT)

tests/test_viewer_conn: tests/test_viewer_conn.cpp viewer/connection.cpp viewer/connection.hpp common/wire.hpp
	$(CXX) -O0 -g -Wall -std=c++17 -I. tests/test_viewer_conn.cpp viewer/connection.cpp -o $@

TEST_BINS := tests/test_client tests/test_viewer_connect \
             tests/test_titled_client tests/test_viewer_lifecycle \
             tests/test_viewer_multi tests/test_input tests/test_pointer \
             tests/test_slow_viewer tests/test_clipboard_large \
             tests/test_viewer_conn

# Both sockets live in $XDG_RUNTIME_DIR; libwayland refuses to start without it.
RUNTIME_DIR = $${XDG_RUNTIME_DIR:?XDG_RUNTIME_DIR must be set to run the tests}

# Smoke tests:
#  test1: app commits buffer, server reads pixels correctly
#  test2: viewer connects, app commits frame, viewer receives it
#  test3: surface lifecycle messages (HELLO, SURFACE_NEW, TITLE, APP_ID, FRAME, DEL)
#  test4: two viewers both receive frames
#  test5: keyboard input forwarded from viewer to Wayland client
#  test6: pointer button input forwarded from viewer to Wayland client
#  test7: a viewer that never reads does not stall the app or other viewers
#  test8: a large clipboard payload split across many writes is reassembled
#  test9: viewer-side reader reassembles messages split across reads (no server)
check: xw-server $(TEST_BINS)
	@SOCK=xwm-test-$$$$; \
	VSOCK=$(RUNTIME_DIR)/xwm-$$SOCK.viewer.sock; \
	./xw-server --socket $$SOCK & SPID=$$!; \
	sleep 0.4; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_client; \
	RESULT1=$$?; \
	./tests/test_viewer_connect $$VSOCK & VPID=$$!; \
	sleep 0.1; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_client; \
	wait $$VPID; RESULT2=$$?; \
	./tests/test_viewer_lifecycle $$VSOCK & VLPID=$$!; \
	sleep 0.1; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_titled_client; \
	wait $$VLPID; RESULT3=$$?; \
	./tests/test_viewer_multi $$VSOCK & VMPID=$$!; \
	sleep 0.1; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_client; \
	wait $$VMPID; RESULT4=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_input $$VSOCK; \
	RESULT5=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_pointer $$VSOCK; \
	RESULT6=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_slow_viewer $$VSOCK; \
	RESULT7=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_clipboard_large $$VSOCK; \
	RESULT8=$$?; \
	./tests/test_viewer_conn; \
	RESULT9=$$?; \
	kill $$SPID 2>/dev/null; wait $$SPID 2>/dev/null; \
	[ $$RESULT1 -eq 0 ] && [ $$RESULT2 -eq 0 ] && [ $$RESULT3 -eq 0 ] \
	  && [ $$RESULT4 -eq 0 ] && [ $$RESULT5 -eq 0 ] && [ $$RESULT6 -eq 0 ] \
	  && [ $$RESULT7 -eq 0 ] && [ $$RESULT8 -eq 0 ] && [ $$RESULT9 -eq 0 ] || exit 1

# Leak-check: rebuild server+viewer with LSan, run full test sequence, kill
# cleanly, verify exit code 0 (LSan exits 23 if any heap leak is detected).
# The viewer check requires a real Wayland compositor (WAYLAND_DISPLAY set);
# it is skipped automatically when running headless.
leak-check: xw-server-lsan xw-view-lsan $(TEST_BINS)
	@SOCK=xwm-leak-$$$$; \
	VSOCK=$(RUNTIME_DIR)/xwm-$$SOCK.viewer.sock; \
	LSAN_OPTIONS=exitcode=23:leak_check_at_exit=1 \
	  ./xw-server-lsan --socket $$SOCK & SPID=$$!; \
	sleep 0.4; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_client; \
	RESULT1=$$?; \
	./tests/test_viewer_connect $$VSOCK & VPID=$$!; \
	sleep 0.1; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_client; \
	wait $$VPID; RESULT2=$$?; \
	./tests/test_viewer_lifecycle $$VSOCK & VLPID=$$!; \
	sleep 0.1; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_titled_client; \
	wait $$VLPID; RESULT3=$$?; \
	./tests/test_viewer_multi $$VSOCK & VMPID=$$!; \
	sleep 0.1; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_client; \
	wait $$VMPID; RESULT4=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_input $$VSOCK; \
	RESULT5=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_pointer $$VSOCK; \
	RESULT6=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_slow_viewer $$VSOCK; \
	RESULT7=$$?; \
	WAYLAND_DISPLAY=$$SOCK ./tests/test_clipboard_large $$VSOCK; \
	RESULT8=$$?; \
	./tests/test_viewer_conn; \
	RESULT9=$$?; \
	VIEWLEAK=0; \
	if [ -n "$$WAYLAND_DISPLAY" ]; then \
	  LSAN_OPTIONS="exitcode=23:leak_check_at_exit=1:suppressions=$(CURDIR)/tests/lsan-viewer.supp" \
	    ./xw-view-lsan --server $$VSOCK & XVPID=$$!; \
	  sleep 0.4; \
	  if kill -0 $$XVPID 2>/dev/null; then \
	    WAYLAND_DISPLAY=$$SOCK ./tests/test_client >/dev/null 2>&1; \
	    sleep 0.2; \
	    kill -TERM $$XVPID 2>/dev/null; wait $$XVPID 2>/dev/null; VIEWLEAK=$$?; \
	    [ $$VIEWLEAK -eq 0 ] && echo "leak-check: viewer PASS" \
	                         || echo "leak-check: viewer FAIL (lsan=$$VIEWLEAK)"; \
	  else \
	    wait $$XVPID 2>/dev/null; \
	    echo "leak-check: viewer SKIP (xw-view exited before test could run)"; \
	  fi; \
	else \
	  echo "leak-check: viewer SKIP (WAYLAND_DISPLAY not set)"; \
	fi; \
	kill -TERM $$SPID 2>/dev/null; wait $$SPID 2>/dev/null; SLEAK=$$?; \
	[ $$RESULT1 -eq 0 ] && [ $$RESULT2 -eq 0 ] && [ $$RESULT3 -eq 0 ] \
	  && [ $$RESULT4 -eq 0 ] && [ $$RESULT5 -eq 0 ] && [ $$RESULT6 -eq 0 ] \
	  && [ $$RESULT7 -eq 0 ] && [ $$RESULT8 -eq 0 ] && [ $$RESULT9 -eq 0 ] \
	  && [ $$SLEAK -eq 0 ] && [ $$VIEWLEAK -eq 0 ] \
	  || { echo "leak-check: FAIL (test=$$RESULT1/$$RESULT2/$$RESULT3/$$RESULT4/$$RESULT5/$$RESULT6/$$RESULT7/$$RESULT8/$$RESULT9 server-lsan=$$SLEAK viewer-lsan=$$VIEWLEAK)"; exit 1; }; \
	echo "leak-check: PASS"

clean:
	rm -f $(SERVER_OBJS) xw-server \
	      $(SERVER_LSAN_OBJS) xw-server-lsan \
	      $(VIEWER_OBJS) xw-view \
	      $(VIEWER_LSAN_OBJS) xw-view-lsan \
	      tests/test_client.o tests/test_client \
	      tests/test_titled_client \
	      tests/test_viewer_lifecycle \
	      tests/test_viewer_multi \
	      tests/test_input \
	      tests/test_pointer \
	      tests/test_slow_viewer \
	      tests/test_clipboard_large \
	      tests/test_viewer_conn \
	      $(GEN_C) $(GEN_H) \
	      *.d server/*.d viewer/*.d

# Header dependencies generated by -MMD
-include $(wildcard *.d server/*.d viewer/*.d)

# Formatting: .clang-format at the repo root, applied to every tracked C/C++
# file.  CI runs format-check with clang-format 18; other major versions may
# format differently.
CLANG_FORMAT ?= clang-format
FORMAT_FILES  = $(shell git ls-files '*.c' '*.cpp' '*.h' '*.hpp')

format:
	$(CLANG_FORMAT) -i $(FORMAT_FILES)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FORMAT_FILES)

.PHONY: all check leak-check clean format format-check
