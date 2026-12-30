# Making a release

Two zips go to the releases of GitHub: one for Windows, one for Linux. `make` alone is not enough for the second: it builds for this computer, with its processor and its glibc, and such a program does not start on an older system. So the one of the release is built by `zig`, which can aim at an older glibc (2.31, that of Ubuntu 20.04).

Needed: zig, meson, ninja, cmake, glslc, MinGW-w64, zip, gh, and what the README asks for the build. All the commands are for bash, one after the other in the same terminal, from the folder of the project.

## 1. The names

```bash
V=0.1
S=$HOME/.cache/dictate/transcribe.cpp    # made by "make dictate-server"
P=$HOME/.cache/dictate/portable          # what is built for older systems
OUT=/tmp/dictate-release
mkdir -p $P/bin $P/vk $P/o $OUT/linux/service $OUT/windows
```

The version is also in the names of the zips in `README.md`, and in `windows/dictate.manifest`.

## 2. The compiler for older systems

```bash
for x in cc c++; do
  printf '#!/bin/sh\nexec zig %s -target x86_64-linux-gnu.2.31 -mcpu=x86_64_v3 -fno-sanitize=undefined -ffile-prefix-map=%s=. "$@"\n' $x $P > $P/bin/$x
done
printf '#!/bin/sh\nexec zig ar "$@"\n' > $P/bin/ar
printf '#!/bin/sh\nexec zig ranlib "$@"\n' > $P/bin/ranlib
chmod +x $P/bin/*
```

`x86_64_v3` is a processor with AVX2. `-ffile-prefix-map` keeps the folders of this computer out of the programs.

## 3. The engine, transcribe.cpp (some minutes the first time)

```bash
cp -r /usr/include/vulkan /usr/include/vk_video /usr/include/spirv $P/vk/
F="-ffile-prefix-map=$S=transcribe.cpp"
cmake -S $S -B $P/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DTRANSCRIBE_VULKAN=ON \
  -DCMAKE_C_COMPILER=$P/bin/cc -DCMAKE_CXX_COMPILER=$P/bin/c++ -DCMAKE_AR=$P/bin/ar -DCMAKE_RANLIB=$P/bin/ranlib \
  -DCMAKE_C_FLAGS="$F" -DCMAKE_CXX_FLAGS="$F" \
  -DGGML_NATIVE=OFF -DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON -DGGML_BMI2=ON \
  -DVulkan_INCLUDE_DIR=$P/vk -DVulkan_LIBRARY=/usr/lib/libvulkan.so -DGGML_VULKAN_SPIRV_INCLUDE_DIR=$P/vk
ninja -C $P/build transcribe
```

## 4. libei, to go inside the window

Older systems do not have libei 1.6, and without it the window would not even start.

```bash
[ -d $P/libei ] || git clone --depth 1 -b 1.6.0 https://gitlab.freedesktop.org/libinput/libei.git $P/libei
printf "[binaries]\nc = '%s/bin/cc'\nar = '%s/bin/ar'\npkg-config = 'pkg-config'\n" $P $P > $P/zig.ini
[ -d $P/ei ] || meson setup $P/ei $P/libei --native-file $P/zig.ini --default-library=static --buildtype=release -Dtests=disabled -Dliboeffis=disabled
ninja -C $P/ei src/libei.a
```

## 5. The two programs for Linux

```bash
make test dictate
LIBS="wayland-client freetype2 fontconfig libsystemd xkbcommon"
$P/bin/cc -O2 -Wall -s -Igen -I$P/libei/src -idirafter /usr/include $(pkg-config --cflags $LIBS) -o $OUT/linux/dictate \
  dictate.c popup.c window.c term.c type.c edit.c words.c settings.c util.c audio.c client.c \
  gen/{xdg-shell,viewporter,tablet-v2,fractional-scale-v1,cursor-shape-v1,plasma-window-management,wlr-layer-shell-unstable-v1}.c \
  $P/ei/src/libei.a $(find $P/ei -name libutil.a) \
  -L/usr/lib -lwayland-client -lfontconfig -lfreetype -lsystemd -lxkbcommon -lm -lpthread -Wl,--allow-shlib-undefined

ld -r -b binary -z noexecstack -o $P/o/admin.o admin.html
for f in server http settings model grow words edit util audio client; do $P/bin/cc -O2 -Wall -I$S/include -c $f.c -o $P/o/$f.o; done
$P/bin/c++ -s -o $OUT/linux/dictate-server $P/o/*.o $P/build/src/libtranscribe.a \
  $P/build/ggml/src/{libggml,libggml-cpu,ggml-vulkan/libggml-vulkan,libggml-base}.a \
  -L/usr/lib -lvulkan -lm -lpthread -ldl -Wl,--allow-shlib-undefined
```

## 6. The program for Windows

```bash
make windows
cp gen/windows/dictate.exe $OUT/windows/
```

## 7. The zips

```bash
cp service/* $OUT/linux/service/
cp $P/libei/COPYING $OUT/linux/LICENSE-libei.txt
for d in linux windows; do
  cp LICENSE README.md $OUT/$d/
  cat $S/LICENSE $S/THIRD-PARTY-LICENSES.md > $OUT/$d/LICENSE-transcribe.cpp.txt
  rm -f $OUT/dictate-$V-$d.zip
  (cd $OUT/$d && zip -q -9 -r ../dictate-$V-$d.zip .)
done
```

## 8. To look at before it goes out

```bash
# the newest glibc that they ask for: not above 2.31
objdump -T $OUT/linux/dictate $OUT/linux/dictate-server | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1
# folders of this computer inside the programs: 0
cat $OUT/linux/dictate $OUT/linux/dictate-server $OUT/windows/dictate.exe | strings -a | grep -c "$HOME" || true
# it starts on an older system: "Local dictation."
docker run --rm -v $OUT/linux:/d:ro ubuntu:22.04 sh -c 'apt-get update && apt-get install -y --no-install-recommends \
  libwayland-client0 libfontconfig1 libfreetype6 libsystemd0 libxkbcommon0; LD_BIND_NOW=1 /d/dictate -h' 2>/dev/null | grep dictation
```

And by hand: a dictation on Linux, and one on Windows, with the programs of the zips.

## 9. GitHub

After the commit is pushed:

```
gh release create v$V $OUT/dictate-$V-windows.zip $OUT/dictate-$V-linux.zip --target main --title "dictate $V" --notes "..."
```

The model is not in the release: GitHub takes files of up to 2 GB, and it is larger. The notes and the README have its address at Hugging Face.
