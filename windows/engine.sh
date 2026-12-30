#!/bin/sh
# engine.sh SOURCE DIR: transcribe.cpp for Windows, with Vulkan, by MinGW-w64
set -eu
src=$1 dir=$2
mkdir -p "$dir/vk/include" "$dir/vk/lib"
cp -r /usr/include/vulkan /usr/include/vk_video /usr/include/spirv "$dir/vk/include/"
{ echo "LIBRARY vulkan-1.dll"; echo EXPORTS; nm -D --defined-only /usr/lib/libvulkan.so.1 | awk '$3 ~ /^vk/ {sub(/@.*/, "", $3); print $3}'; } > "$dir/vk/vulkan-1.def"
x86_64-w64-mingw32-dlltool -d "$dir/vk/vulkan-1.def" -l "$dir/vk/lib/libvulkan-1.a" -D vulkan-1.dll
cat > "$dir/mingw.cmake" <<END
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)
set(CMAKE_C_COMPILER x86_64-w64-mingw32-gcc)
set(CMAKE_CXX_COMPILER x86_64-w64-mingw32-g++)
set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
set(CMAKE_FIND_ROOT_PATH /usr/x86_64-w64-mingw32 $dir/vk)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
END
cmake -S "$src" -B "$dir/build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$dir/mingw.cmake" -DCMAKE_BUILD_TYPE=Release -DTRANSCRIBE_VULKAN=ON \
  -DCMAKE_C_FLAGS="-ffile-prefix-map=$src=transcribe.cpp" -DCMAKE_CXX_FLAGS="-ffile-prefix-map=$src=transcribe.cpp" \
  -DGGML_NATIVE=OFF -DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON -DGGML_BMI2=ON \
  -DVulkan_INCLUDE_DIR="$dir/vk/include" -DVulkan_LIBRARY="$dir/vk/lib/libvulkan-1.a" -DVulkan_GLSLC_EXECUTABLE=/usr/bin/glslc \
  -DGGML_VULKAN_SPIRV_INCLUDE_DIR="$dir/vk/include"
ninja -C "$dir/build" transcribe
touch "$dir/build/src/libtranscribe.a"
