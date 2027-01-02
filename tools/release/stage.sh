#!/bin/sh
# Builds what a release ships, for this machine's processor: a folder with bin/, lib/vera/ and share/ that runs wherever it lies, on any
# Linux with glibc 2.35 or later. LLVM and lld are in it, and what lld needs to link the libraries that vera makes; programs (--emit=exe) are
# linked by the `cc` of the machine it runs on.
#
#   docker run --rm -v "$PWD:/vera:ro" -v "$PWD/out:/out" -e VERA_COMMIT=$(git rev-parse --short=8 HEAD) ubuntu:22.04 sh /vera/tools/release/stage.sh
#
# writes out/vera-VERSION/. The system is the oldest that is supported: a program runs on a newer glibc, not on an older one.
set -eu
llvm=23
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq software-properties-common curl ca-certificates gpg cmake ninja-build patchelf file > /dev/null
add-apt-repository -y ppa:ubuntu-toolchain-r/test > /dev/null      # GCC 13
curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key | gpg --dearmor -o /usr/share/keyrings/llvm.gpg
echo "deb [signed-by=/usr/share/keyrings/llvm.gpg] https://apt.llvm.org/jammy/ llvm-toolchain-jammy-$llvm main" > /etc/apt/sources.list.d/llvm.list
apt-get update -qq
apt-get install -y -qq g++-13 llvm-$llvm-dev lld-$llvm clang-$llvm > /dev/null

version=$(sed -n 's/^project(vera VERSION \([0-9.]*\) .*/\1/p' /vera/CMakeLists.txt)
root=/out/vera-$version
rm -rf "$root"
# The compiler brings its libstdc++ along and keeps it to itself: libLLVM uses the system's.
cmake -S /vera -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 \
  -DVAMS_INSTALL=ON -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib -DVAMS_COMMIT="${VERA_COMMIT:-unknown}" \
  -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc -Wl,--exclude-libs,libstdc++.a:libgcc.a:libgcc_eh.a" \
  -DCMAKE_BUILD_RPATH_USE_ORIGIN=ON -DCMAKE_INSTALL_RPATH='$ORIGIN/../lib/vera/llvm/lib'
cmake --build /build --target vera vera-osdi-host vamsrt vamssim vamsdig vamsvpi vamstb vamsosdi vamsdev vamscore
DESTDIR=/stage cmake --install /build > /dev/null
mkdir -p "$root" && cp -r /stage/usr/. "$root"
strip "$root/bin/vera" "$root/bin/vera-osdi-host"

# GCC's libraries that the run-time libraries are compiled with: an older system lacks some of the C++ one (src/backend/link.cpp, ownCxx), and
# with all of them lld links a library without a C compiler (withoutDriver).
for file in libstdc++.a libgcc.a libgcc_eh.a crtbeginS.o crtendS.o; do cp "$(g++-13 -print-file-name=$file)" "$root/lib/vera/"; done

# LLVM, lld and what they need but the C and C++ libraries, each with its licence. vera looks for ld.lld in ../bin of its libLLVM.
to=$root/lib/vera/llvm
mkdir -p "$to/lib" "$to/bin" "$root/share/doc/vera/bundled"
cp -L /usr/lib/llvm-$llvm/bin/ld.lld "$to/bin/ld.lld"
for program in "$root/bin/vera" "$to/bin/ld.lld"; do
  LD_LIBRARY_PATH=/usr/lib/llvm-$llvm/lib ldd "$program" | sed -n 's/^[[:space:]]*\([^ ]*\) => \(\/[^ ]*\) .*/\1 \2/p'
done | sort -u | while read -r name path; do
  case $name in libc.so.* | libm.so.* | libdl.so.* | librt.so.* | libpthread.so.* | libgcc_s.so.* | libstdc++.so.*) continue ;; esac
  cp -L "$path" "$to/lib/$name"
  package=$(dpkg -S "$(realpath "$path")" 2> /dev/null | head -1 | cut -d: -f1)
  [ -z "$package" ] || cp "/usr/share/doc/$package/copyright" "$root/share/doc/vera/bundled/$package"
done
strip "$to/bin/ld.lld" "$to"/lib/*
for library in "$to"/lib/*; do patchelf --set-rpath '$ORIGIN' "$library"; done
patchelf --set-rpath '$ORIGIN/../lib' "$to/bin/ld.lld"
cp /usr/share/doc/libstdc++-13-dev/copyright "$root/share/doc/vera/bundled/gcc"
cp /vera/LICENSE /vera/NOTICE /vera/README.md "$root/share/doc/vera/"
chown -R "$(stat -c %u:%g /out)" "$root"
"$root/bin/vera" --version
