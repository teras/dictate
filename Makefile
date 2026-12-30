# dictate: its window (C, Wayland, FreeType), and dictate-server, which has the model and stands without the window.
PROTO   = /usr/share/wayland-protocols
XMLS    = $(PROTO)/stable/xdg-shell/xdg-shell.xml \
          $(PROTO)/stable/viewporter/viewporter.xml \
          $(PROTO)/stable/tablet/tablet-v2.xml \
          $(PROTO)/staging/fractional-scale/fractional-scale-v1.xml \
          $(PROTO)/staging/cursor-shape/cursor-shape-v1.xml \
          /usr/share/plasma-wayland-protocols/plasma-window-management.xml \
          protocols/wlr-layer-shell-unstable-v1.xml
GEN_C   = $(patsubst %.xml,gen/%.c,$(notdir $(XMLS)))
GEN_H   = $(patsubst %.xml,gen/%.h,$(notdir $(XMLS)))
PKGS    = wayland-client freetype2 fontconfig libsystemd xkbcommon libei-1.0
CFLAGS ?= -O2 -Wall -Wextra
CFLAGS += -Igen $(shell pkg-config --cflags $(PKGS))
LDLIBS  = $(shell pkg-config --libs $(PKGS)) -lm -lpthread
PREFIX ?= $(HOME)/.local
CORE    = util.c audio.c client.c

dictate: dictate.c popup.c window.c term.c type.c edit.c words.c settings.c $(CORE) dictate.h $(GEN_C) $(GEN_H)
	$(CC) $(CFLAGS) -o $@ dictate.c popup.c window.c term.c type.c edit.c words.c settings.c $(CORE) $(GEN_C) $(LDLIBS)
	strip $@

# The server has the model, for the window and for any other program, and needs nothing of the window's.
# transcribe.cpp (MIT) runs Cohere Transcribe on Vulkan: it is cloned at this commit, and needs CMake, Ninja,
# a C++ compiler, glslc and the headers of Vulkan and SPIR-V.
TRANSCRIBE        = $(HOME)/.cache/dictate/transcribe.cpp
TRANSCRIBE_COMMIT = fcdf11ce393741db1bf7a84c9d3b6d74c6684866
SERVER            = server.c http.c settings.c model.c grow.c words.c edit.c gen/admin.o $(CORE)
LIBS = $(addprefix $(TRANSCRIBE)/build/,src/libtranscribe.a ggml/src/libggml.a ggml/src/libggml-cpu.a \
       ggml/src/ggml-vulkan/libggml-vulkan.a ggml/src/libggml-base.a)
dictate-server: $(SERVER) server.h dictate.h $(TRANSCRIBE)/build/src/libtranscribe.a
	$(CC) $(filter-out -Igen,$(CFLAGS)) -I$(TRANSCRIBE)/include -o $@ $(SERVER) $(LIBS) -lvulkan -lstdc++ -lm -lpthread -ldl

gen/admin.o: admin.html marks.txt | gen
	ld -r -b binary -z noexecstack -o $@ admin.html marks.txt

$(TRANSCRIBE)/build/src/libtranscribe.a:
	test -d $(TRANSCRIBE) || git clone -q https://github.com/handy-computer/transcribe.cpp $(TRANSCRIBE)
	git -C $(TRANSCRIBE) checkout -q $(TRANSCRIBE_COMMIT)
	git -C $(TRANSCRIBE) submodule update -q --init --recursive
	cmake -S $(TRANSCRIBE) -B $(TRANSCRIBE)/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DTRANSCRIBE_VULKAN=ON
	ninja -C $(TRANSCRIBE)/build transcribe

test: test.c edit.c http.c grow.c words.c marks.txt $(CORE) dictate.h server.h | gen
	$(CC) $(filter-out -Igen,$(CFLAGS)) -g -fsanitize=address,undefined -o gen/test test.c edit.c http.c grow.c words.c $(CORE) -lm && gen/test

gen/%.h: $(PROTO)/stable/*/%.xml | gen
	wayland-scanner client-header $< $@
gen/%.c: $(PROTO)/stable/*/%.xml | gen
	wayland-scanner private-code $< $@
gen/%.h: $(PROTO)/staging/*/%.xml | gen
	wayland-scanner client-header $< $@
gen/%.c: $(PROTO)/staging/*/%.xml | gen
	wayland-scanner private-code $< $@
gen/%.h: /usr/share/plasma-wayland-protocols/%.xml | gen
	wayland-scanner client-header $< $@
gen/%.c: /usr/share/plasma-wayland-protocols/%.xml | gen
	wayland-scanner private-code $< $@
gen/%.h: protocols/%.xml | gen
	wayland-scanner client-header $< $@
gen/%.c: protocols/%.xml | gen
	wayland-scanner private-code $< $@
gen:
	mkdir -p gen

install: dictate
	install -m 755 dictate $(PREFIX)/bin/dictate

# the server alone, for other programs too: systemd holds its address, and starts it when somebody comes
install-server: dictate-server
	install -m 755 dictate-server $(PREFIX)/bin/dictate-server
	install -Dm 644 -t $(HOME)/.config/systemd/user service/dictate-server.service service/dictate-server.socket
	systemctl --user daemon-reload
	systemctl --user enable --now dictate-server.socket

clean:
	rm -rf gen dictate dictate-server

.PHONY: test install install-server clean
