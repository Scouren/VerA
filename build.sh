#!/bin/sh
# Builds the compiler and its run-time libraries without CMake: a C++23 compiler, a C compiler
# and the LLVM shared library are all it takes. For work on VerA use CMake (./check.sh).
#
#   ./build.sh                                  build-plain/vera
#   CXX=clang++ CC=clang OPT=-O1 ./build.sh     another compiler, another optimisation level
#   LLVM_LIB=/path/libLLVM.so ./build.sh        this LLVM (version 18 or newer)
#   LLVM_INCLUDE=/path/include ./build.sh       ... and its headers (default: none, our own declarations)
#
# A second run compiles again what is older than its source, and everything after a change of a header.
set -e
cd "$(dirname "$0")"
root=$(pwd)
out=build-plain
CXX=${CXX:-c++}
CC=${CC:-cc}
OPT=${OPT:--O2}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
mkdir -p "$out/gen" "$out/obj"
x86=$(case "$(uname -m)" in x86_64 | amd64) echo yes ;; esac)

for config in llvm-config-23 llvm-config-22 llvm-config-21 llvm-config-20 llvm-config-19 llvm-config-18 llvm-config; do
  [ -z "$LLVM_LIB" ] || break
  command -v $config > /dev/null 2>&1 || continue
  for name in "libLLVM-$($config --version | cut -d. -f1).so" libLLVM.so libLLVM.so.1; do
    [ -n "$LLVM_LIB" ] || [ ! -e "$($config --libdir)/$name" ] || LLVM_LIB=$($config --libdir)/$name
  done
done
if [ -z "$LLVM_LIB" ]; then echo "build.sh: no libLLVM found; set LLVM_LIB=/path/to/libLLVM.so"; exit 1; fi
if [ -n "$LLVM_INCLUDE" ]; then llvm="-isystem $LLVM_INCLUDE"; else llvm="-DVAMS_LLVM_FORCE_DECLS"; fi
echo "LLVM: $LLVM_LIB, headers: ${LLVM_INCLUDE:-our own declarations}"

# compile NAME SOURCE FLAGS...: a line of $out/jobs, unless $out/obj/NAME.o is up to date.
newest=$(ls -t $(find include src runtime -name '*.h' -o -name '*.def' -o -name '*.inc') docs/diag/*.md build.sh | head -1)
: > "$out/jobs"
compile() {
  object=$out/obj/$1.o
  source=$2
  shift 2
  if [ -e "$object" ] && [ "$object" -nt "$source" ] && [ "$object" -nt "$newest" ]; then return 0; fi
  case "$source" in
    *.c) compiler="$CC -std=c11 -D_POSIX_C_SOURCE=200809L" ;;
    *) compiler="$CXX -std=c++23" ;;
  esac
  echo "echo '  $source' && $compiler $OPT -ffp-contract=off -fPIC -pthread -Iinclude -Iruntime -I$out/gen $* -c $source -o $object" >> "$out/jobs"
}
objects() { for name in "$@"; do echo "$out/obj/$name.o"; done; }
archive() { rm -f "$out/lib$1.a"; library=$1; shift; ar rcs "$out/lib$library.a" $(objects "$@"); }
name_of() { echo "$1" | sed 's|\.[a-z]*$||; s|/|_|g'; }

# The long explanations of the diagnostics become a source file.
$CXX -std=c++23 -o "$out/embed_docs" tools/gen/embed_docs.cpp
"$out/embed_docs" docs/diag "$out/gen/vams_diag_explain.inc"

# The SIMD kernels, once per instruction set (src/simd/dispatch.cpp chooses one at start-up).
if [ -n "$x86" ]; then variants="sse2 avx2"; else variants=native; fi
have=""
for variant in $variants; do
  flags=$([ $variant != avx2 ] || echo "-mavx2 -mbmi -mbmi2 -mpopcnt")
  compile "simd_$variant" src/simd/kernels.cpp $flags "-DVAMS_SIMD_VARIANT=$variant"
  have="$have -DVAMS_SIMD_HAVE_$(echo $variant | tr a-z A-Z)"
done

# Every other file once. Which library it goes into: CMakeLists.txt says what each one is.
exact="-O2 -fno-math-errno -fno-trapping-math -fvisibility=hidden"   # the math functions: the same bits everywhere
sim="" dig="" front="" back=""
for source in $(find src -name '*.cpp' ! -path src/simd/kernels.cpp | sort); do
  name=$(name_of "$source")
  case "$source" in
    src/gm/gm_fma.cpp) compile "$name" "$source" $exact ${x86:+-mavx2 -mfma} ;;
    src/gm/*) compile "$name" "$source" $exact ;;
    src/simd/dispatch.cpp) compile "$name" "$source" $have ;;
    src/backend/link.cpp) compile "$name" "$source" $llvm "-DVAMS_RUNTIME_DIR='\"$root/$out\"'" ;;
    *) compile "$name" "$source" $llvm ;;
  esac
  case "$source" in
    src/gm/*) ;;
    src/sim/* | src/base/logic.cpp | src/base/digits.cpp) sim="$sim $name" ;;
    src/dig/* | src/elab/design.cpp | src/elab/eval.cpp | src/elab/systf.cpp | src/simd/dispatch.cpp) dig="$dig $name" ;;
    src/backend/* | src/rtlil/* | src/driver/compilation.cpp | src/driver/emit.cpp | src/driver/output.cpp | src/driver/session.cpp) back="$back $name" ;;
    *) front="$front $name" ;;
  esac
done
for source in runtime/*.c runtime/*.cpp; do
  hidden=$(case "$source" in *.c) echo -fvisibility=hidden ;; esac)
  compile "$(name_of "$source")" "$source" $hidden
done
compile tools_vera tools/vera/main.cpp "-DVAMS_STDLIB_DIR='\"$root/stdlib\"'"
[ ! -s "$out/jobs" ] || tr '\n' '\0' < "$out/jobs" | xargs -0 -n 1 -P "$jobs" sh -c

for variant in $variants; do dig="$dig simd_$variant"; done
for part in lib main mixed program; do dig="$dig runtime_vams_dig_$part"; done
shared="src_gm_gm src_gm_gm_fma runtime_vams_pool"   # in both archives a generated library links
archive vamsrt runtime_vams_main
archive vamsstart runtime_vams_start runtime_vams_unload
archive vamssim $sim $shared
archive vamstb runtime_vams_tb runtime_vams_tb_lib
archive vamsdig $dig
archive vamsosdi runtime_vams_osdi
archive vamsdev runtime_vams_device runtime_vams_owned runtime_vams_limit runtime_vams_calls runtime_vams_batch $shared
archive vamsvpi $front
$CXX $OPT -pthread -o "$out/vera" $(objects tools_vera $back) "$out/libvamsvpi.a" "$out/libvamsdig.a" "$out/libvamssim.a" \
  "$LLVM_LIB" "-Wl,-rpath,$(dirname "$LLVM_LIB")" -Wl,--dynamic-list=src/vpi/vpi.dynlist -ldl
echo "built: $out/vera"
