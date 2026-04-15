PC_FILES        := wayland-server xkbcommon pixman-1 zlib
PC_FILES_VIEWER := wayland-client zlib gtk4

CC  := gcc
CXX := g++

BASE_FLAGS := -O2 -g -ggdb -Wall -Werror -fsanitize=undefined \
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

SERVER_OBJS := $(SERVER_SRCS:.cpp=.o) $(GEN_SERVER_C:.c=.o)

# Server objects need the server header; viewer objects need the client header
$(SERVER_SRCS:.cpp=.o) xdg-shell-server.o: $(GEN_SERVER_H)
$(VIEWER_SRCS:.cpp=.o) viewer/picker.o xdg-shell-client.o: $(GEN_CLIENT_H)

# Pattern rules — viewer uses wayland-client flags, server uses wayland-server
viewer/%.o: viewer/%.cpp
	$(CXX) $(CXXFLAGS_VIEWER) -I. -c $< -o $@

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -I. -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -I. -c $< -o $@

# Binaries
xw-server: $(SERVER_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LIBS)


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

# Smoke tests:
#  test1: app commits buffer, server reads pixels correctly
#  test2: viewer connects, app commits frame, viewer receives it
#  test3: surface lifecycle messages (HELLO, SURFACE_NEW, TITLE, APP_ID, FRAME, DEL)
#  test4: two viewers both receive frames
#  test5: keyboard input forwarded from viewer to Wayland client
check: xw-server tests/test_client tests/test_viewer_connect \
       tests/test_titled_client tests/test_viewer_lifecycle \
       tests/test_viewer_multi tests/test_input
	@SOCK=xwm-test-$$$$; \
	VSOCK=/run/user/$$(id -u)/xwm-$$SOCK.viewer.sock; \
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
	kill $$SPID 2>/dev/null; wait $$SPID 2>/dev/null; \
	[ $$RESULT1 -eq 0 ] && [ $$RESULT2 -eq 0 ] && [ $$RESULT3 -eq 0 ] \
	  && [ $$RESULT4 -eq 0 ] && [ $$RESULT5 -eq 0 ] || exit 1

clean:
	rm -f $(SERVER_OBJS) xw-server \
	      $(VIEWER_OBJS) xw-view \
	      tests/test_client.o tests/test_client \
	      tests/test_titled_client \
	      tests/test_viewer_lifecycle \
	      tests/test_viewer_multi \
	      tests/test_input \
	      $(GEN_C) $(GEN_H)

.PHONY: all check clean
