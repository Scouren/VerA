#!/bin/sh
# Builds everything with a C++23 compiler, a C compiler and the LLVM shared library, and
# no CMake. The CMake build is the normal route; this shows exactly what a build is.
#
#   CXX=g++ ./build.sh                 output in build-plain/
#   LLVM_LIB=/path/libLLVM.so ./build.sh
set -e
cd "$(dirname "$0")"
CXX=${CXX:-c++}
CC=${CC:-cc}
out=build-plain
mkdir -p "$out/gen" "$out/obj"
FLAGS="-std=c++23 -O2 -Wall -Wextra -Wpedantic -Werror=switch -Werror=return-type -Iinclude -Iruntime -I$out/gen -pthread"

# The LLVM shared library (C API, version 18 or newer).
headers=""
if [ -z "$LLVM_LIB" ]; then
  for config in llvm-config-23 llvm-config-22 llvm-config-21 llvm-config-20 llvm-config-19 llvm-config-18 llvm-config; do
    if command -v $config > /dev/null 2>&1; then
      major=$($config --version | cut -d. -f1)
      for candidate in "$($config --libdir)/libLLVM-$major.so" "$($config --libdir)/libLLVM.so" "$($config --libdir)/libLLVM.so.1"; do
        if [ -e "$candidate" ]; then LLVM_LIB=$candidate; break; fi
      done
      inc=$($config --includedir)
      if [ -e "$inc/llvm-c/Core.h" ]; then headers=$inc; fi   # of the library found above, by the same llvm-config
      break
    fi
  done
fi
if [ -z "$LLVM_LIB" ]; then echo "build.sh: cannot find libLLVM; set LLVM_LIB=/path/to/libLLVM.so"; exit 1; fi
# The library's own headers or none: another version's name other opcodes (include/vams/backend/llvm_c.h).
if [ -n "$headers" ]; then FLAGS="$FLAGS -isystem $headers"; else FLAGS="$FLAGS -DVAMS_LLVM_FORCE_DECLS"; fi
echo "LLVM: $LLVM_LIB, headers: ${headers:-none (own declarations)}"

# 1. the build-time generator, then the generated include
$CXX -std=c++23 -O1 -o "$out/embed_docs" tools/gen/embed_docs.cpp
"$out/embed_docs" docs/diag "$out/gen/vams_diag_explain.inc"

# 2. the SIMD kernels: the same source once per instruction set (see src/simd/dispatch.cpp)
objs=""
simdobjs=""
simd_defs=""
kernel() {   # name, flags...
  name=$1; shift
  obj="$out/obj/simd_kernels_$name.o"
  if $CXX $FLAGS -fPIC "$@" -DVAMS_SIMD_VARIANT=$name -c src/simd/kernels.cpp -o "$obj" 2> "$out/simd_$name.log"; then
    objs="$objs $obj"
    simdobjs="$simdobjs $obj"
    simd_defs="$simd_defs -DVAMS_SIMD_HAVE_$(echo $name | tr a-z A-Z)"
  else
    echo "  (the $name kernels do not compile with this compiler; skipped)"
  fi
}
case "$(uname -m)" in
  x86_64|amd64)
    kernel sse2
    kernel avx2 -mavx2 -mbmi -mbmi2 -mpopcnt
    kernel avx512 -mavx512f -mavx512bw -mavx512vl -mavx512dq -mbmi -mbmi2 -mpopcnt ;;
  *) kernel native ;;
esac

# 3. the library
# An object is compiled again when its source, or any header, is newer than it (the
# headers are not tracked per source: a changed header recompiles the library).
vpiobjs=""
newest_header=$(find include src runtime -name '*.h' -newer "$out/stamp" 2>/dev/null | head -1)
[ -f "$out/stamp" ] || newest_header=all
for src in $(find src -name '*.cpp' ! -path 'src/simd/kernels.cpp' | sort); do
  obj="$out/obj/$(echo "$src" | tr '/' '_').o"
  if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ] || [ -n "$newest_header" ]; then
    echo "  $src"
    $CXX $FLAGS -Iruntime $simd_defs -DVAMS_RUNTIME_DIR="\"$(pwd)/$out\"" -c "$src" -o "$obj"
  fi
  objs="$objs $obj"
  case "$src" in
    src/backend/*|src/rtlil/*|src/sim/*|src/dig/*|src/driver/compilation.cpp|src/driver/session.cpp) ;;
    *) vpiobjs="$vpiobjs $obj" ;;
  esac
done
# the compiler without its back end, for programs that take VPI applications
rm -f "$out/libvamsvpi.a"
ar rcs "$out/libvamsvpi.a" $vpiobjs

touch "$out/stamp"

# 4. the runtime linked into generated executables
$CC -std=c11 -O2 -D_POSIX_C_SOURCE=200809L -c runtime/vams_main.c -o "$out/obj/vams_main.o"
rm -f "$out/libvamsrt.a"
ar rcs "$out/libvamsrt.a" "$out/obj/vams_main.o"

# the math functions and the thread pool: members of both run-time archives (CMakeLists.txt says why these flags)
GM_FLAGS="-O2 -ffp-contract=off -fno-math-errno -fno-trapping-math -fno-exceptions -fno-rtti -fno-stack-protector"
case "$(uname -m)" in x86_64|amd64) fma="-mavx2 -mfma" ;; *) fma="" ;; esac
$CXX -std=c++23 $GM_FLAGS -Iruntime -fPIC -fvisibility=hidden -c src/gm/gm.cpp -o "$out/obj/pic_gm.o"
$CXX -std=c++23 $GM_FLAGS $fma -Iruntime -fPIC -fvisibility=hidden -c src/gm/gm_fma.cpp -o "$out/obj/pic_gm_fma.o"
$CC -std=c11 -O2 -fPIC -fvisibility=hidden -D_POSIX_C_SOURCE=200809L -c runtime/vams_pool.c -o "$out/obj/vams_pool.o"
$CXX $FLAGS -fPIC -c src/base/logic.cpp -o "$out/obj/pic_logic.o"
sharedobjs="$out/obj/pic_gm.o $out/obj/pic_gm_fma.o $out/obj/vams_pool.o"

# 4a. the run-time library of analog operators and system tasks (position-independent: it
# goes into shared libraries too), and the testbench runner of executables
simobjs=""
for src in src/sim/*.cpp; do
  obj="$out/obj/pic_$(basename "$src" .cpp).o"
  $CXX $FLAGS -Iruntime -fPIC -c "$src" -o "$obj"
  simobjs="$simobjs $obj"
done
rm -f "$out/libvamssim.a" "$out/libvamstb.a"
ar rcs "$out/libvamssim.a" $simobjs $sharedobjs "$out/obj/pic_logic.o"
$CXX $FLAGS -Iruntime -c runtime/vams_tb.cpp -o "$out/obj/vams_tb.o"
$CXX $FLAGS -Iruntime -c runtime/vams_tb_lib.cpp -o "$out/obj/vams_tb_lib.o"
ar rcs "$out/libvamstb.a" "$out/obj/vams_tb.o" "$out/obj/vams_tb_lib.o"
# the digital kernel (vams/dig/kernel.h: the one `vamsc --run` runs) and the entries of
# compiled digital programs (runtime/vams_dig.h), position-independent
digobjs=""
for src in src/dig/*.cpp src/elab/design.cpp src/elab/eval.cpp src/elab/systf.cpp src/base/logic.cpp src/simd/dispatch.cpp \
           runtime/vams_dig_main.cpp runtime/vams_dig_program.cpp runtime/vams_dig_mixed.cpp runtime/vams_dig_lib.cpp; do
  obj="$out/obj/dig_$(echo "$src" | tr '/' '_').o"
  $CXX $FLAGS -Iruntime -fPIC $simd_defs -c "$src" -o "$obj"
  digobjs="$digobjs $obj"
done
digobjs="$digobjs $simdobjs"   # the interner's hash
rm -f "$out/libvamsdig.a"
ar rcs "$out/libvamsdig.a" $digobjs

# 4b. the OSDI callbacks linked into `--emit=osdi` libraries, and the test host for them
$CC -std=c11 -O2 -fPIC -fvisibility=hidden -c runtime/vams_osdi.c -o "$out/obj/vams_osdi.o"
rm -f "$out/libvamsosdi.a"
ar rcs "$out/libvamsosdi.a" "$out/obj/vams_osdi.o"
$CC -std=c11 -O2 -D_POSIX_C_SOURCE=200809L tests/host/osdi_host.c -o "$out/vamsc-osdi-host" -ldl -lm
# 4c. the device contract linked into every library and program, and its C test host
devobjs=""
for part in device owned limit calls batch; do
  $CC -std=c11 -O2 -fPIC -fvisibility=hidden -D_POSIX_C_SOURCE=200809L -Iruntime -c "runtime/vams_$part.c" -o "$out/obj/vams_$part.o"
  devobjs="$devobjs $out/obj/vams_$part.o"
done
rm -f "$out/libvamsdev.a"
ar rcs "$out/libvamsdev.a" $devobjs $sharedobjs
$CC -std=c11 -O2 -D_POSIX_C_SOURCE=200809L tests/host/contract_host.c -o "$out/vamsc-contract-host" -ldl -lm

# 5. the tools
LIBS="$LLVM_LIB -Wl,-rpath,$(dirname "$LLVM_LIB")"
# VPI applications (--vpi) resolve the vpi_* routines from the program that loads them.
VPI_EXPORT="-Wl,--dynamic-list=src/vpi/vpi.dynlist -ldl"
$CXX $FLAGS -DVAMS_STDLIB_DIR="\"$(pwd)/stdlib\"" tools/vamsc/main.cpp $objs $LIBS $VPI_EXPORT -o "$out/vamsc"
$CXX $FLAGS -DVAMS_OSDI_HOST="\"$(pwd)/$out/vamsc-osdi-host\"" -DVAMS_VAMSC="\"$(pwd)/$out/vamsc\"" tools/vamsc-test/main.cpp $objs $LIBS $VPI_EXPORT -o "$out/vamsc-test"
$CXX $FLAGS tools/vamsc-bench/*.cpp $objs $LIBS -o "$out/vamsc-bench"
$CXX $FLAGS -DVAMS_CONTRACT_HOST="\"$(pwd)/$out/vamsc-contract-host\"" unittests/*.cpp $objs $LIBS -o "$out/vamsc-unittests"
$CXX $FLAGS -DVAMS_FUZZ_STANDALONE tests/fuzz/fuzz_frontend.cpp $objs $LIBS -o "$out/vamsc-fuzz-smoke"
echo "built: $out/vamsc  $out/vamsc-test  $out/vamsc-unittests  $out/vamsc-fuzz-smoke  $out/vamsc-bench  $out/libvamsrt.a  $out/libvamsosdi.a  $out/libvamsdev.a  $out/vamsc-osdi-host  $out/vamsc-contract-host"
