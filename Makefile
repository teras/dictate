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

gen/admin.o: admin.html | gen
	ld -r -b binary -z noexecstack -o $@ admin.html

$(TRANSCRIBE)/build/src/libtranscribe.a:
	test -d $(TRANSCRIBE) || git clone -q https://github.com/handy-computer/transcribe.cpp $(TRANSCRIBE)
	git -C $(TRANSCRIBE) checkout -q $(TRANSCRIBE_COMMIT)
	git -C $(TRANSCRIBE) submodule update -q --init --recursive
	cmake -S $(TRANSCRIBE) -B $(TRANSCRIBE)/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DTRANSCRIBE_VULKAN=ON
	ninja -C $(TRANSCRIBE)/build transcribe

test: test.c edit.c http.c grow.c words.c settings.c marks.txt $(CORE) dictate.h server.h | gen
	$(CC) $(filter-out -Igen,$(CFLAGS)) -g -fsanitize=address,undefined -o gen/test test.c edit.c http.c grow.c words.c settings.c $(CORE) -lm && gen/test

# For Windows, made here by MinGW-w64 (windows/): one program, the window and the server. transcribe.cpp is built once more, with
# the headers of Vulkan from here and a list of its functions in the place of the library, which Windows has with the card's driver.
WIN      = x86_64-w64-mingw32-
WINDIR   = $(HOME)/.cache/dictate/win
WINFLAGS = -std=gnu17 -O2 -Wall -Wextra -D_WIN32_WINNT=0x0A00
WINOWN   = $(addprefix gen/windows/,dictate.o mic.o give.o compat.o dictate.res)
WINSAME  = $(addprefix gen/windows/,edit.o words.o grow.o http.o settings.o util.o client.o audio.o model.o server.o)
WINLIBS  = $(addprefix $(WINDIR)/build/,src/libtranscribe.a ggml/src/ggml.a ggml/src/ggml-cpu.a ggml/src/ggml-vulkan/ggml-vulkan.a ggml/src/ggml-base.a)
windows: gen/windows/dictate.exe
gen/windows/dictate.exe: $(WINOWN) $(WINSAME) gen/windows/admin.o $(WINDIR)/build/src/libtranscribe.a
	$(WIN)gcc -municode -mwindows -static -s -o $@ $(WINOWN) $(WINSAME) gen/windows/admin.o $(WINLIBS) $(WINDIR)/vk/lib/libvulkan-1.a \
	  -lstdc++ -lpthread -lws2_32 -lwinmm -ld2d1 -ldwrite -ldwmapi -lole32 -lshell32 -lgdi32 -luuid -lm
$(WINSAME): gen/windows/%.o: %.c dictate.h server.h windows/compat.h | gen/windows
	$(WIN)gcc $(WINFLAGS) -include windows/compat.h -Iwindows/compat -I$(TRANSCRIBE)/include $(if $(filter server,$*),-Dmain=server_main) -c $< -o $@
gen/windows/%.o: windows/%.c windows/mic.h windows/give.h windows/compat.h dictate.h | gen/windows
	$(WIN)gcc $(WINFLAGS) -municode -DUNICODE -D_UNICODE -c $< -o $@
gen/windows/dictate.res: windows/dictate.rc windows/dictate.manifest | gen/windows
	$(WIN)windres -I windows -O coff $< $@
gen/windows/admin.o: admin.html | gen/windows
	$(WIN)ld -r -b binary -o $@ admin.html
gen/windows:
	mkdir -p $@

$(WINDIR)/build/src/libtranscribe.a: windows/engine.sh | $(TRANSCRIBE)/build/src/libtranscribe.a
	sh windows/engine.sh $(TRANSCRIBE) $(WINDIR)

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

.PHONY: test install install-server clean windows
