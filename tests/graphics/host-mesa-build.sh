#!/bin/sh
# Build the pinned host's Gallium library with Mesa's primitive restart fix.
# Usage: sh host-mesa-build.sh OUTPUT WORK
# OUTPUT is an absolute path; WORK is an empty directory under build/.
# Use Ubuntu's installed compiler and LLVM, with missing build dependencies
# unpacked privately from apt's authenticated packages.
set -eu

out=$1
work=$2
version=26.0.8-1ubuntu0.3
url=https://snapshot.ubuntu.com/ubuntu/20261125T000000Z/pool/main/m/mesa
cd "$work"
export TMPDIR="$work/tmp"
mkdir -p "$TMPDIR" packages deps/usr/lib

# Download and check each source before extracting it.
fetch() {
    curl -fsSL --retry 8 --retry-delay 5 -o "$1" "$2"
    printf '%s  %s\n' "$3" "$1" | sha256sum -c -
}

fetch mesa_$version.dsc "$url/mesa_$version.dsc" \
    e0fa1d89e75c005026cb8d684d444c91a6a2fb4625e11c0d2a32b5114c5718f4
fetch mesa_26.0.8.orig.tar.xz "$url/mesa_26.0.8.orig.tar.xz" \
    caf1c0061a68e88dfa74967a7e780c0e85d65b6c4e334cd69095a5dc54ad78bc
fetch mesa_$version.debian.tar.xz "$url/mesa_$version.debian.tar.xz" \
    fd7e379e86b8e4bc58b9910006ce4fce102722a9fb711f292c1d20b0301a77ff
fetch fan.patch https://gitlab.freedesktop.org/mesa/mesa/-/commit/2b62e93e250e.patch \
    762523cc646dfdfb55e533c725c0e7ec6d5f5ac1de59f1d15a3783d8ec2daec5
# The dsc and both tarballs are already checked against their pinned hashes.
dpkg-source --no-check -x "mesa_$version.dsc" src
# The cherry-pick also changes 26.2's release bookkeeping; take its C diff.
sed -n '/^diff --git a\/src\//,$p' fan.patch | (cd src && patch -p1)
printf '%s\n' "$version" > src/VERSION

# The build needs the same Gallium drivers as Ubuntu's amd64 package. The
# Vulkan drivers and Rusticl are separate libraries and need not be built.
cd packages
apt-get -s install --no-install-recommends meson python3-mako python3-yaml \
    python3-setuptools libdrm-dev libexpat1-dev libglvnd-core-dev \
    libwayland-dev libwayland-egl-backend-dev libx11-dev libx11-xcb-dev \
    libxcb-dri2-0-dev libxcb-dri3-dev libxcb-glx0-dev libxcb-present-dev \
    libxcb-randr0-dev libxcb-shm0-dev libxcb-sync-dev libxext-dev \
    libxrandr-dev libxshmfence-dev libxxf86vm-dev libvulkan-dev \
    directx-headers-dev libsensors-dev libva-dev libzstd-dev \
    wayland-protocols x11proto-dev zlib1g-dev libpng-dev spirv-tools-dev \
    libdisplay-info-dev valgrind libclc-21 libclc-21-dev \
    libllvmspirvlib-21-dev llvm-spirv-21 glslang-tools libclang-21-dev \
    libclang-cpp21-dev patchelf > plan
# Download the packages apt would add, without changing system files.
awk '/^Inst / { print $2 }' plan > packages.list
if [ -s packages.list ]; then
    xargs apt-get download < packages.list
    for f in ./*.deb; do dpkg-deb -x "$f" ../deps; done
fi
cd ../deps
dep=$PWD/usr
# A development package's symlinks can name libraries already on the host.
find usr/lib -xtype l -print | while read -r f; do
    target=$(readlink "$f")
    case "$target" in /*) continue ;; esac
    target=$(dirname "$f")/$target
    if [ ! -L "$target" ] && [ ! -e "$target" ] && [ -e "/$target" ]; then
        ln -s "/$target" "$target"
    fi
done
find usr -name '*.pc' -print | while read -r f; do
    sed -i "s#=/usr/#=$PWD/usr/#; s#=/usr\$#=$PWD/usr#" "$f"
done
# Meson looks for clang-cpp in llvm-config's library directory. Include the
# host LLVM in the private directory holding clang's development symlinks.
if [ -d "$dep/lib/llvm-21/lib" ]; then
    for f in /usr/lib/llvm-21/lib/libLLVM*; do
        [ -e "$dep/lib/llvm-21/lib/$(basename "$f")" ] || \
            ln -s "$f" "$dep/lib/llvm-21/lib/$(basename "$f")"
    done
    [ -d "$dep/lib/llvm-21/lib/clang" ] || \
        ln -s /usr/lib/llvm-21/lib/clang "$dep/lib/llvm-21/lib/clang"
    mkdir -p "$dep/bin"
    cat > "$dep/bin/llvm-config" <<'WRAPPER'
#!/bin/sh
if [ "$#" = 1 ] && [ "$1" = --libdir ]; then
    cd "$(dirname "$0")/../lib/llvm-21/lib" && pwd
else
    exec /usr/lib/llvm-21/bin/llvm-config "$@"
fi
WRAPPER
    chmod +x "$dep/bin/llvm-config"
fi

export PATH="$dep/bin:/usr/lib/llvm-21/bin:$PATH"
export PYTHONPATH="$dep/lib/python3/dist-packages"
export PKG_CONFIG_PATH="$dep/lib/x86_64-linux-gnu/pkgconfig:$dep/share/pkgconfig:$dep/lib/pkgconfig"
export CFLAGS="-I$dep/include"
export CXXFLAGS="$CFLAGS -I$dep/lib/llvm-21/include"
export LDFLAGS="-L$dep/lib/x86_64-linux-gnu -L$dep/lib/llvm-21/lib"
export LD_LIBRARY_PATH="$dep/lib/x86_64-linux-gnu"
export CCACHE_TEMPDIR="$work/tmp"
cd "$work/src"
meson setup ../mesa-build --prefix=/usr --libdir=lib/x86_64-linux-gnu \
    --buildtype=release -Db_ndebug=true -Dplatforms=x11,wayland \
    -Ddri-drivers-path=/usr/lib/x86_64-linux-gnu/dri \
    -Dgallium-drivers=softpipe,nouveau,r300,r600,virgl,crocus,i915,svga,iris,d3d12,asahi,radeonsi,zink,llvmpipe \
    -Dvulkan-drivers= -Dvulkan-layers= -Dglvnd=enabled -Dglx-direct=true \
    -Dgbm=enabled -Dgallium-extra-hud=true -Dlmsensors=enabled \
    -Dgallium-va=enabled -Dvideo-codecs=all -Dllvm=enabled \
    -Dgallium-rusticl=false -Dgles1=disabled -Dgles2=enabled -Dvalgrind=enabled \
    -Dteflon=false -Dbuild-tests=false -Dtools= -Dshared-llvm=enabled \
    -Dlibunwind=disabled \
    --wrap-mode=nodownload
lib=src/gallium/targets/dri/libgallium-$version.so
ninja -C ../mesa-build -j "${ETUDE_BUILD_JOBS:-${JOBS:-8}}" "$lib"
# The installed library must find the host's dependencies after WORK is gone.
patchelf --remove-rpath "../mesa-build/$lib"
strip --strip-unneeded "../mesa-build/$lib"
install -m 644 "../mesa-build/$lib" "$out"
