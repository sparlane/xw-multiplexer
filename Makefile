all: xw-multiplexer

CXXFLAGS?=-O2

CXXFLAGS+=-g -ggdb
CXXFLAGS+=-Wall -Werror

SOURCES=main.cpp
PC_FILES=wayland-server
GEN_C=xdg-shell-server.c
GEN_H=xdg-shell-server.h

OBJS:=$(SOURCES:.cpp=.o) $(GEN_C:.c=.o)
CXXFLAGS+=$(pkg-config --cflags ${PC_FILES})
LIBS+=`pkg-config --libs ${PC_FILES}`

xdg-shell-server.c: /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
	wayland-scanner private-code < $< > $@

xdg-shell-server.h: /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
	wayland-scanner server-header < $< > $@

main.cpp: $(GEN_H)

xw-multiplexer: $(OBJS) $(GEN_H)
	$(CXX) -o $(@) $(OBJS) $(CXXFLAGS) $(LIBS)