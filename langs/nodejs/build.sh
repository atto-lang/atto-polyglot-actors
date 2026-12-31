#!/bin/sh
# Builds build/Release/atto_actors.node against the running node's headers,
# statically linking the native core. Equivalent to `node-gyp rebuild` without
# needing node-gyp or a header download.
set -e
cd "$(dirname "$0")"
ROOT=../..
INC="$(dirname "$(dirname "$(command -v node)")")/include/node"
mkdir -p build/Release
case "$(uname -s)" in
  Darwin) LINK="-bundle -undefined dynamic_lookup" ;;
  *)      LINK="-shared -fPIC -lpthread -ldl" ;;
esac
${CC:-cc} -std=c11 -O2 -Wall -Werror -fPIC -fvisibility=hidden -DNAPI_VERSION=8 -DNODE_GYP_MODULE_NAME=atto_actors \
  -I"$INC" -I$ROOT/src/include src/addon.c $ROOT/src/actor.c $ROOT/src/native_image.c $LINK -o build/Release/atto_actors.node
