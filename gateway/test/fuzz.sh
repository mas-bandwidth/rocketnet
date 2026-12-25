#!/bin/bash
# Fuzzes what a hostile client can send the gateway: test/fuzz_quic.cpp. Private: no socket and no clock.
#
#   bash gateway/test/fuzz.sh <work directory> <seconds> <jobs>
#
# Exits with 1 when it found something: the input is in <work directory>/found. Fix it, then keep it in gateway/test/fuzz_quic.
set -euo pipefail
here="$( cd "$( dirname "${BASH_SOURCE[0]}" )/.." && pwd )"
mkdir -p "$1"/corpus "$1"/seeds "$1"/found
work="$( cd "$1" && pwd )" seconds="$2" jobs="$3"
export CC=clang CXX=clang++
checks="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
flags="-fsanitize=fuzzer-no-link $checks"
# the cipher and TLS are not what is tested, and would be most of the time: AWS-LC comes from the usual build
JOBS="$jobs" bash "$here/deps/build.sh" "$work/deps"
rm -rf "$work/deps-checked/src"
mkdir -p "$work/deps-checked/lib"
for name in ngtcp2 nghttp3; do
    more=( -DENABLE_LIB_ONLY=ON -DENABLE_OPENSSL=OFF -DENABLE_SHARED_LIB=OFF -DENABLE_STATIC_LIB=ON -DBUILD_TESTING=OFF )
    [ "$name" = nghttp3 ] || more+=( -DENABLE_BORINGSSL=ON "-DBORINGSSL_INCLUDE_DIR=$work/deps/include" "-DBORINGSSL_LIBRARIES=$work/deps/lib/libssl.a;$work/deps/lib/libcrypto.a;pthread" )
    # the assertions stay, as in the gateway that ships
    cmake -G Ninja -S "$work/deps/src/$name" -B "$work/build-$name" -DCMAKE_BUILD_TYPE=Release "-DCMAKE_C_FLAGS_RELEASE=-O1 -g" "-DCMAKE_C_FLAGS=$flags" \
        -DCMAKE_INSTALL_PREFIX="$work/deps-checked" -DCMAKE_INSTALL_LIBDIR=lib "${more[@]}" > /dev/null
    ninja -C "$work/build-$name" -j "$jobs" install > /dev/null
done
cp -r "$work/deps/include/openssl" "$work/deps-checked/include/"
cp "$work"/deps/lib/lib{ssl,crypto}.a "$work/deps-checked/lib/"
ln -s "$work/deps/src" "$work/deps-checked/src"
cmake -G Ninja -S "$here" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DGATEWAY_DEPS="$work/deps-checked" -DGATEWAY_FUZZ=ON "-DCMAKE_C_FLAGS=$flags" "-DCMAKE_CXX_FLAGS=$flags" \
    "-DCMAKE_C_FLAGS_RELEASE=-O1 -g" "-DCMAKE_CXX_FLAGS_RELEASE=-O1 -g" "-DCMAKE_EXE_LINKER_FLAGS=$checks" > /dev/null
ninja -C "$work/build" -j "$jobs" quic_fuzz
"$work/build/quic_fuzz" --seeds "$work/seeds"
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=1
cd "$work"
kept=()
[ ! -d "$here/test/fuzz_quic" ] || kept=( "$here/test/fuzz_quic" )
"$work/build/quic_fuzz" -fork="$jobs" -max_total_time="$seconds" -max_len=4096 -timeout=10 -rss_limit_mb=3000 -artifact_prefix="$work/found/" corpus seeds "${kept[@]}" > fuzz.log 2>&1 || true
tail -3 fuzz.log
[ -z "$( ls found )" ]
