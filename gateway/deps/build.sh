#!/bin/bash
# The gateway's QUIC, HTTP/3 and TLS libraries, built from pinned sources into one directory:
#
#   bash gateway/deps/build.sh <directory>        CC, CXX and CMAKE_ARGS choose the compiler and a cross build
#
# The sources are Go's module proxy's archives of ngtcp2, nghttp3, sfparse (MIT) and AWS-LC (Apache 2.0 and ISC), each held to
# its SHA-256. The patches beside this file: a congestion window that never moves,
# acknowledgements that wait for a train that leaves anyway, stream resets with partial delivery, a new path
# measured from the beginning, and WebTransport's settings.
set -euo pipefail
here="$( cd "$( dirname "${BASH_SOURCE[0]}" )" && pwd )"
mkdir -p "${1:?usage: build.sh <directory>}"
out="$( cd "$1" && pwd )"
export CC="${CC:-clang}" CXX="${CXX:-clang++}"
key="$( cat "$here"/build.sh "$here"/*.patch <( echo "$CC $CXX ${CMAKE_ARGS:-} ${CFLAGS:-}"; "$CC" --version ) | sha256sum | cut -c1-16 )"
if [ "$( cat "$out/key" 2> /dev/null )" = "$key" ]; then exit 0; fi
rm -rf "$out/src" "$out/build" "$out/include" "$out/lib"
mkdir -p "$out/zip" "$out/src"

source_of()     # <name> <module> <version> <sha256>
{
    local zip="$out/zip/$1-$3.zip"
    [ -e "$zip" ] || { curl --fail --location --silent --show-error --retry 3 "https://proxy.golang.org/$2/@v/$3.zip" -o "$zip.part"; mv "$zip.part" "$zip"; }
    echo "$4  $zip" | sha256sum --check --quiet
    python3 -I -c 'import sys, zipfile; zipfile.ZipFile( sys.argv[1] ).extractall( sys.argv[2] )' "$zip" "$out/src/$1.unpacked"
    mv "$out/src/$1.unpacked/$2@$3" "$out/src/$1"
}

source_of ngtcp2 github.com/ngtcp2/ngtcp2 v1.25.0 c276e80eb25782437ed3d19715e6a7e0f1cc26d91699657aa3cd28cb9c48e332
source_of nghttp3 github.com/ngtcp2/nghttp3 v1.18.0 7b58d58d9506bdd3c8ed99cc7f17b284251c06091a5bc81b8062b2048aad0135
source_of aws-lc github.com/aws/aws-lc v1.73.0 805ae24c67689de562f9cf44553386a475792c43edde0e1a0e6027ed3cf2f363
source_of sfparse github.com/ngtcp2/sfparse v0.0.0-20260912024517-e8e40faf2dcf 24f6b2df0d0810a0f213252ec829170e826284abb0f1167ebabf92516f7217c6
rm -rf "$out/src/nghttp3/lib/sfparse"
mv "$out/src/sfparse" "$out/src/nghttp3/lib/sfparse"
patch -s -d "$out/src/ngtcp2" -p1 < "$here/ngtcp2-fixed-window.patch"
patch -s -d "$out/src/ngtcp2" -p1 < "$here/ngtcp2-ack-delay.patch"
patch -s -d "$out/src/ngtcp2" -p1 < "$here/ngtcp2-reset-stream-at.patch"
patch -s -d "$out/src/ngtcp2" -p1 < "$here/ngtcp2-new-path-size.patch"
patch -s -d "$out/src/nghttp3" -p1 < "$here/nghttp3-webtransport.patch"

build()         # <name> <cmake arguments>
{
    local name="$1"; shift
    # shellcheck disable=SC2086
    cmake -G Ninja -S "$out/src/$name" -B "$out/build/$name" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$out" \
        -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF "$@" ${CMAKE_ARGS:-} > "$out/build-$name.log" 2>&1 &&
        ninja -C "$out/build/$name" -j "${JOBS:-8}" install >> "$out/build-$name.log" 2>&1 || { tail -40 "$out/build-$name.log" >&2; exit 1; }
}

mkdir -p "$out/build"
optimised=( "-DCMAKE_C_FLAGS_RELEASE=-O3 -g" )
build aws-lc -DDISABLE_GO=ON -DDISABLE_PERL=ON -DBUILD_TOOL=OFF
# these two keep their assertions
build ngtcp2 "${optimised[@]}" -DENABLE_LIB_ONLY=ON -DENABLE_OPENSSL=OFF -DENABLE_BORINGSSL=ON -DENABLE_SHARED_LIB=OFF -DENABLE_STATIC_LIB=ON \
    -DBORINGSSL_INCLUDE_DIR="$out/include" -DBORINGSSL_LIBRARIES="$out/lib/libssl.a;$out/lib/libcrypto.a;pthread"
build nghttp3 "${optimised[@]}" -DENABLE_LIB_ONLY=ON -DENABLE_SHARED_LIB=OFF -DENABLE_STATIC_LIB=ON
rm -rf "$out/build" "$out/src/aws-lc"
echo "$key" > "$out/key"
