#!/usr/bin/env bash
# RADV (Mesa's AMD Vulkan driver) for the hosted XNU guest on the Galaxy A56, over the guest's virtio GPU.
#
#   userland/vulkan-amd/build.sh            libdrm and RADV for arm64e iOS, into out/vulkan-amd
#   userland/vulkan-amd/build.sh linux      the same Mesa tree for the Linux host (checks the patch does not break
#                                           the Linux build; needs libdrm >= 2.4.133 in PKG_CONFIG_PATH)
#
# Inputs: external/mesa-droidvm (Mesa 26.3-devel cecc0e9, the tree the Turnip plug-in uses), libdrm 2.4.133
# (LIBDRM_SRC, a release tarball's tree), external/NativeAdreno (DroidVMVirtgpuABI.h), the iOS toolchain of
# scripts/ios/env.sh (scripts/setup/ios-toolchain.sh). The Mesa tree is copied to out/vulkan-amd/mesa, then
# patches/0001-radv-darwin-virtgpu.patch is applied and mesa/ (the new files) is laid over it.
#
# State (2026-12-03): the linux step builds; the iOS steps are written and NOT run (no iOS toolchain on the build
# machine at the time). Expect to fix libdrm's Darwin build on the first run.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
out=${OUT:-$repo/out/vulkan-amd}
mesa_src=${MESA_SRC:-$repo/external/mesa-droidvm}
libdrm_src=${LIBDRM_SRC:-$repo/external/libdrm-2.4.133}
abi_dir=${ABI_DIR:-$repo/external/NativeAdreno}
meson=${MESON:-meson}
mode=${1:-ios}

stage_mesa() {
  rm -rf "$out/mesa"
  mkdir -p "$out"
  cp -a "$mesa_src" "$out/mesa"
  (cd "$out/mesa" && patch -p1 --quiet < "$here/patches/0001-radv-darwin-virtgpu.patch")
  cp -a "$here/mesa/." "$out/mesa/"
}

mesa_options=(-Dgallium-drivers= -Dvulkan-drivers=amd -Damdgpu-virtio=true -Dglx=disabled -Degl=disabled
  -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dvideo-codecs=
  -Dbuild-tests=false -Dvulkan-layers= -Dtools=)

if [ "$mode" = linux ]; then
  stage_mesa
  "$meson" setup "$out/build-linux" "$out/mesa" -Dplatforms= "${mesa_options[@]}"
  ninja -C "$out/build-linux" src/amd/vulkan/libvulkan_radeon.so
  exit 0
fi

IOS_DIR=$repo/scripts/ios
. "$IOS_DIR/env.sh"
cross=$out/ios-cross.ini
mkdir -p "$out"
flags="'-target', '$IOS_TARGET', '-isysroot', '$IOS_SDK', '-I$abi_dir'"
cat > "$cross" <<EOF
[binaries]
c = '$IOS_DIR/ios-clang'
cpp = '$IOS_DIR/ios-clang++'
objc = '$IOS_DIR/ios-clang'
ar = 'llvm-ar'
strip = '$IOS_CCTOOLS/strip'
pkg-config = 'pkg-config'

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[built-in options]
c_args = [$flags]
cpp_args = [$flags]
objc_args = [$flags]
EOF

# libdrm and libdrm_amdgpu, static: RADV links libdrm_amdgpu's VA manager and ac_linux_drm's non-virtio paths
# (never taken here). Found by Mesa through the .pc files of this prefix only.
"$meson" setup "$out/build-libdrm" "$libdrm_src" --cross-file "$cross" --prefix "$out/libdrm" \
  --default-library=static -Damdgpu=enabled -Dintel=disabled -Dradeon=disabled -Dnouveau=disabled \
  -Dvmwgfx=disabled -Domap=disabled -Dexynos=disabled -Dfreedreno=disabled -Dtegra=disabled -Dvc4=disabled \
  -Detnaviv=disabled -Dcairo-tests=disabled -Dvalgrind=disabled -Dtests=false -Dman-pages=disabled
ninja -C "$out/build-libdrm" install

stage_mesa
PKG_CONFIG_LIBDIR=$out/libdrm/lib/pkgconfig "$meson" setup "$out/build-ios" "$out/mesa" --cross-file "$cross" \
  -Dplatforms=macos "${mesa_options[@]}" -Dshared-glapi=disabled -Dxmlconfig=disabled -Dshader-cache=disabled \
  -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dexpat=disabled -Dzstd=disabled \
  -Dbuildtype=release -Db_ndebug=true
ninja -C "$out/build-ios" src/amd/vulkan/libvulkan_radeon.dylib
python3 "$IOS_DIR/ios-sign.py" "$out/build-ios/src/amd/vulkan/libvulkan_radeon.dylib"
echo "vulkan-amd: $out/build-ios/src/amd/vulkan/libvulkan_radeon.dylib"
