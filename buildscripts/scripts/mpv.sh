#!/bin/bash -e

. ../../include/path.sh
. ../../include/depinfo.sh

build=_build$ndk_suffix

if [ "$1" == "build" ]; then
	true
elif [ "$1" == "clean" ]; then
	rm -rf $build
	exit 0
else
	exit 255
fi

# Android provides Vulkan, but no pkgconfig file
# you can double-check the version in vulkan_core.h (-> VK_HEADER_VERSION)
#
# The headers used are the ones installed into the prefix by
# scripts/vulkan-headers.sh, not the NDK's: mpv >= v0.42.0 wants >= 1.4.309
# here and refers to extensions the NDK does not know about yet.
# No Cflags on purpose. buildall.sh already puts $prefix_dir/usr/local/include
# (plus $PKG_CONFIG_SYSROOT_DIR) on every compile line, whereas pkg-config
# would prefix any -I here with PKG_CONFIG_SYSROOT_DIR and break it.
mkdir -p "$prefix_dir"/lib/pkgconfig
cat >"$prefix_dir"/lib/pkgconfig/vulkan.pc <<END
Name: Vulkan
Description:
Version: $v_vulkan
Libs: -lvulkan
Cflags:
END

unset CC CXX # meson wants these unset

if [ -f "$DIR/patches/mpv-shaders.patch" ]; then
	patch -p1 -N --dry-run < "$DIR/patches/mpv-shaders.patch" >/dev/null 2>&1 && patch -p1 < "$DIR/patches/mpv-shaders.patch" || true
fi

if [ -f "$DIR/patches/mpv-speed-sync.patch" ]; then
	if ! patch -p1 -R --dry-run < "$DIR/patches/mpv-speed-sync.patch" >/dev/null 2>&1 && \
	   ! ([ -f "$DIR/patches/mpv-skip-silence.patch" ] && patch -p1 -R --dry-run < "$DIR/patches/mpv-skip-silence.patch" >/dev/null 2>&1); then
		patch -p1 -N < "$DIR/patches/mpv-speed-sync.patch"
	fi
fi

if [ -f "$DIR/patches/mpv-skip-silence.patch" ]; then
	if ! patch -p1 -R --dry-run < "$DIR/patches/mpv-skip-silence.patch" >/dev/null 2>&1; then
		patch -p1 -N < "$DIR/patches/mpv-skip-silence.patch"
	fi
fi

printf 'DEBUG pkg-config --cflags: ' >&2
pkg-config --cflags vulkan >&2 || true
pkg-config --modversion vulkan >&2 || true
printf 'DEBUG DIR=%s\n' "$DIR" >&2
printf 'DEBUG .pc contents:\n' >&2
cat "$prefix_dir/lib/pkgconfig/vulkan.pc" >&2
ls -la "$DIR/deps/vulkan-headers/include/vulkan/vulkan_core.h" >&2 || echo "MISSING HEADERS" >&2

meson setup $build --cross-file "$prefix_dir"/crossfile.txt \
	--default-library shared \
	-Diconv=disabled -Dlua=enabled -Dvulkan=enabled \
	-Dlibmpv=true -Dcplayer=false \
	-Dmanpage-build=disabled

ninja -C $build -j$cores
if [ -f $build/libmpv.a ]; then
	echo >&2 "Meson fucked up, forcing rebuild."
	$0 clean
	exec $0 build
fi
DESTDIR="$prefix_dir" ninja -C $build install
