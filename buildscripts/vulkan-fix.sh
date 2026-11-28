#!/bin/bash
. "$(dirname "$0")/include/depinfo.sh"
DIR="$( cd "$( dirname "$0" )" && pwd )"
mkdir -p "$prefix_dir"/lib/pkgconfig
cat >"$prefix_dir"/lib/pkgconfig/vulkan.pc <<"END"
Name: Vulkan
Description:
Version: $v_vulkan
Libs: -lvulkan
Cflags: -I$DIR/deps/vulkan-headers/include
END
