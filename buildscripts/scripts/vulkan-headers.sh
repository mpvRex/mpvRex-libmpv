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

# Android provides Vulkan at runtime, but its NDK headers are frozen at the
# version it shipped with (r29: 1.3.275). mpv >= v0.42.0 needs >= 1.4.309 and
# uses extensions the NDK does not know yet, so install a matching header set
# into the prefix. They are header-only; nothing is compiled or linked here.
#
# The headers go into the prefix's include dir rather than being referenced in
# place, because buildall.sh exports PKG_CONFIG_SYSROOT_DIR and pkg-config
# prepends it to every -I, which would corrupt a path outside the prefix.
# With no Cflags in vulkan.pc, meson falls back to the include dir that
# buildall.sh puts on every compile line.

rm -rf $build
mkdir -p $build

[ -f "$DIR/deps/vulkan-headers/include/vulkan/vulkan_core.h" ] || {
	echo >&2 "Missing deps/vulkan-headers, run include/download-deps.sh"
	exit 1
}

cp -r "$DIR/deps/vulkan-headers/include" $build/

# install the whole include/ tree, not just vulkan/: vulkan_core.h also pulls
# in vk_video/vulkan_video_codec_*.h for the video decode definitions.
DESTDIR="$prefix_dir" mkdir -p "$prefix_dir/usr/local/include"
cp -r $build/include/. "$prefix_dir/usr/local/include/"

# The vulkan.pc stub is written by scripts/libplacebo.sh, which runs after this
# one (vulkan-headers is its dependency), so there is nothing to stamp here.
