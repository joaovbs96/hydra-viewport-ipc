#!/bin/sh
# Builds the add-on that keeps the frames on the graphics card, for macOS and Linux, into build/. Needs a C++20 compiler and the
# headers of Node-API, which come with Node.js: NODE_INCLUDE names their folder when they are not beside `node`.
# With --test it also builds what the tests of the surface need: on macOS an add-on that reads IOSurfaces, and on both systems
# the part for Linux with files in place of dma-bufs.
set -e
here=$(cd "$(dirname "$0")" && pwd)
test="$here/../../test/unit"
include=${NODE_INCLUDE:-$(node -p 'require("node:path").join(fs.realpathSync(process.execPath), "../../include/node")')}
if [ ! -f "$include/node_api.h" ]; then echo "No node_api.h in $include: set NODE_INCLUDE to its folder." >&2; exit 1; fi

tests=$1
# Node's functions are found in the program that loads the add-on.
compile() {
  ${CXX:-c++} -std=c++20 -O2 -Wall -Wextra -fPIC -fvisibility=hidden -DNAPI_VERSION=8 -isystem "$include" $system "$@"
}
case $(uname) in
Darwin)
  # Both processors, as in a universal app. The version is the oldest that Electron 40 runs on.
  system="-arch arm64 -arch x86_64 -mmacosx-version-min=12.0 -Wno-four-char-constants -bundle -undefined dynamic_lookup"
  system="$system -framework IOSurface -framework CoreFoundation"
  set -- "$here/share_mac.cpp" "$here/../../producer/src/surface_port.cpp" -lbsm ;;
Linux)
  system="-shared -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL"
  set -- "$here/share_dmabuf.cpp" "$here/formats_linux.cpp" -ldl ;;
*) echo "The add-on is only for macOS and Linux." >&2; exit 1 ;;
esac

mkdir -p "$here/build"
compile "$here/addon.cpp" "$@" -o "$here/build/share.node.new"
mv "$here/build/share.node.new" "$here/build/share.node"  # a program that has the old one open keeps it
if [ "$tests" = --test ]; then
  if [ "$(uname)" = Darwin ]; then compile "$test/read_surface.cpp" -o "$here/build/read_surface.node"; fi
  compile "$here/addon.cpp" "$here/share_dmabuf.cpp" "$test/file_formats.cpp" -o "$here/build/share_files.node"
fi
