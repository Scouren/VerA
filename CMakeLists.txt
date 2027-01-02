cmake_minimum_required(VERSION 3.16)
project(vera VERSION 0.30.3 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(VAMS_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(VAMS_FUZZ "Build libFuzzer targets (requires clang)" OFF)

# -Werror=switch is load-bearing: exhaustive switches over the enums generated from the
# .def tables are how the compiler tells you every place a new table row must be handled.
add_compile_options(-Wall -Wextra -Wpedantic -Werror=switch -Werror=return-type)
# Clang puts -Wreturn-type-c-linkage under -Wreturn-type: a C++ helper inside an extern "C"
# block (src/sim/sys_tasks.cpp) is not an error.
add_compile_options($<$<CXX_COMPILER_ID:Clang>:-Wno-return-type-c-linkage>)
if(VAMS_SANITIZE)
  # The run-time libraries are sanitized too, so the compiler links generated programs and
  # libraries with the sanitizers (src/backend/link.cpp, VAMS_SANITIZE_LINK): what the libraries
  # do in them is checked as well. -O1 -g1: three times as fast as -O0 -g, and a smaller link.
  # The annotations of std::vector find a use of what lies between its size and its capacity.
  set(CMAKE_CXX_FLAGS_DEBUG "-O1 -g1")
  set(CMAKE_C_FLAGS_DEBUG "-O1 -g1")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_compile_definitions(_GLIBCXX_ASSERTIONS _GLIBCXX_SANITIZE_VECTOR=1)
  add_link_options(-fsanitize=address,undefined)
  set_source_files_properties(src/backend/link.cpp PROPERTIES COMPILE_DEFINITIONS VAMS_SANITIZE_LINK)
endif()
# a * b + c is two operations, rounded twice, on every processor: where the basic instructions have a fused one (64-bit ARM), GCC
# would use it, and the interpreter, the run-time libraries and the kernels would differ in their last bits.
add_compile_options(-ffp-contract=off)
# Toolchain note. The code is C++23 and uses std::expected. GCC 13+ works as is; so does
# Clang 19+. Clang 17/18 paired with GCC's libstdc++ hides <expected> because it reports
# an older __cpp_concepts value than libstdc++ asks for, although it implements what is
# needed; announcing the newer value is the usual remedy.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
  add_compile_options(-D__cpp_concepts=202002L -Wno-builtin-macro-redefined)
endif()
find_package(Threads REQUIRED)

# Where the compiler looks for what it needs at run time: here, or with VAMS_INSTALL where `cmake --install` puts it
# (at the end of this file). An installed vera needs VAMS_INSTALL=ON; the tests need it off.
option(VAMS_INSTALL "Build a compiler that finds its libraries below CMAKE_INSTALL_PREFIX" OFF)
include(GNUInstallDirs)
if(VAMS_INSTALL)
  set(VAMS_RUNTIME_DIR ${CMAKE_INSTALL_FULL_LIBDIR}/vera)
  set(VAMS_STDLIB_DIR ${CMAKE_INSTALL_FULL_DATADIR}/vera/stdlib)
else()
  set(VAMS_RUNTIME_DIR ${CMAKE_BINARY_DIR})
  set(VAMS_STDLIB_DIR ${CMAKE_SOURCE_DIR}/stdlib)
endif()

# --- build speed ------------------------------------------------------------------------
# lld links the compiler and the test tools several times faster than GNU ld. The runtime
# libraries that generated programs link (C, by a plain `cc`) are unaffected.
option(VAMS_LLD "Link with lld when the compiler accepts -fuse-ld=lld" ON)
if(VAMS_LLD AND NOT VAMS_FUZZ)
  include(CheckLinkerFlag)
  check_linker_flag(CXX "-fuse-ld=lld" VAMS_HAVE_LLD)
  if(VAMS_HAVE_LLD)
    add_link_options($<$<LINK_LANGUAGE:CXX>:-fuse-ld=lld>)
  endif()
endif()
# A development build looks at what vera's own passes over LLVM IR made (src/backend/order.cpp).
add_compile_definitions($<$<CONFIG:Dev,Debug>:VAMS_CHECK_PASSES>)
# Precompiled standard headers. Off by default: measured with GCC 13, the time of the large
# files is spent optimising, not parsing headers (sema.cpp 17.4 s with, 17.5 s without;
# lexer.cpp 2.4 s with, 2.1 s without), so a precompiled header does not pay for itself.
option(VAMS_PCH "Precompile the standard library headers the compiler uses" OFF)
# A development build: -O1 compiles the large files about a third faster than -O3
# (sema.cpp 11.5 s against 17.4 s) and the compiler it makes is fast enough for the tests.
# `./check.sh --dev` uses it; releases and benchmarks use the default Release build.
if(CMAKE_BUILD_TYPE STREQUAL "Dev")
  # The standard library checks its own preconditions: an index past the end of a vector, back()
  # of an empty one, an optional or expected without a value end the program.
  set(CMAKE_CXX_FLAGS_DEV "-O1 -DNDEBUG -D_GLIBCXX_ASSERTIONS")
  set(CMAKE_C_FLAGS_DEV "-O1 -DNDEBUG")
endif()
set(VAMS_PCH_HEADERS <algorithm> <array> <bit> <cmath> <cstdint> <cstdio> <cstdlib> <cstring>
    <deque> <expected> <filesystem> <format> <functional> <map> <memory> <set> <span>
    <sstream> <string> <string_view> <unordered_map> <unordered_set> <utility> <vector>)
function(vams_pch target)
  if(VAMS_PCH)
    target_precompile_headers(${target} PRIVATE ${VAMS_PCH_HEADERS})
  endif()
endfunction()

# --- build-time generation: docs/diag/*.md -> vams_diag_explain.inc ------------------
add_executable(embed_docs tools/gen/embed_docs.cpp)
file(GLOB DIAG_DOCS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/docs/diag/*.md)
# The list itself is an input: a page that was deleted changes no other input of the command.
string(REPLACE ";" "\n" DIAG_DOC_LIST "${DIAG_DOCS}")
file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/diag_docs.txt CONTENT "${DIAG_DOC_LIST}\n")   # written only when it changes
set(GEN_DIR ${CMAKE_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN_DIR})
add_custom_command(
  OUTPUT ${GEN_DIR}/vams_diag_explain.inc
  COMMAND embed_docs ${CMAKE_SOURCE_DIR}/docs/diag ${GEN_DIR}/vams_diag_explain.inc
  COMMAND ${CMAKE_COMMAND} -E touch ${GEN_DIR}/vams_diag_explain.inc
  DEPENDS embed_docs ${CMAKE_BINARY_DIR}/diag_docs.txt ${DIAG_DOCS}
  COMMENT "Embedding docs/diag/*.md")
add_custom_target(vams_gen DEPENDS ${GEN_DIR}/vams_diag_explain.inc)

# What `vera --version` says it was made of. Asked at every build, written only when it changes.
set(VAMS_COMMIT "" CACHE STRING "The commit, where the sources are no git checkout")
add_custom_target(vams_commit BYPRODUCTS ${GEN_DIR}/vams_commit.inc
  COMMAND sh ${CMAKE_SOURCE_DIR}/tools/gen/commit.sh ${CMAKE_SOURCE_DIR} ${GEN_DIR}/vams_commit.inc ${VAMS_COMMIT} VERBATIM)

# --- vamssim: what a model does at run time, without the compiler ------------------------
# The reference runner, the testbench reader, the display formatter and the semantics of
# the analog operators and system tasks (runtime/vams_sim.h, include/vams/sim/). Both the
# compiler (its interpreter) and an emitted executable link it, so it may use the C and
# C++ standard libraries, its own headers and three base headers that need no more than the standard library:
# vams/base/logic.h (four-state vectors, src/base/logic.cpp), digits.h (src/base/digits.cpp) and config.h. That rule is checked here.
# The math functions (src/gm, runtime/vams_gm.h): one object, a member of every run-time
# library that calls them. No contraction and no errno: its bits are the same on every CPU,
# and the same as those of the LLVM IR the back end makes of the same template.
add_library(vamsgm OBJECT src/gm/gm.cpp src/gm/gm_fma.cpp)
target_include_directories(vamsgm PRIVATE runtime)
set_target_properties(vamsgm PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden)
target_compile_options(vamsgm PRIVATE -O2 -ffp-contract=off -fno-math-errno -fno-trapping-math -fno-exceptions -fno-rtti -fno-stack-protector -fno-sanitize=all)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
  set_source_files_properties(src/gm/gm_fma.cpp PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma")
endif()
file(GLOB VAMSSIM_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/sim/*.cpp)
file(GLOB VAMSSIM_HEADERS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/include/vams/sim/*.h)
foreach(file ${VAMSSIM_SOURCES} ${VAMSSIM_HEADERS} ${CMAKE_SOURCE_DIR}/runtime/vams_sim.h)
  file(STRINGS ${file} quoted_includes REGEX "^[ \t]*#[ \t]*include[ \t]*\"")
  foreach(line ${quoted_includes})
    if(NOT line MATCHES "\"(vams/sim/[a-z_]+\\.h|vams_sim\\.h|vams/base/(logic|digits|wide_ops|config)\\.h|vams_gm\\.h)\"")
      message(FATAL_ERROR "${file}: `${line}`: vamssim may include only vams/sim/*.h, vams_sim.h, vams_gm.h, vams/base/{logic,digits,wide_ops,config}.h and the standard library")
    endif()
  endforeach()
endforeach()
# The thread pool (runtime/vams_pool.h), in both archives like vamsgm: vamsdev has the batches, vamsdig links vamssim.
add_library(vamspool OBJECT runtime/vams_pool.c)
set_target_properties(vamspool PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
# The four-state operators are here too (files are read into four-state values): vamsdig finds them in vamssim.
add_library(vamssim STATIC ${VAMSSIM_SOURCES} ${CMAKE_SOURCE_DIR}/src/base/logic.cpp ${CMAKE_SOURCE_DIR}/src/base/digits.cpp $<TARGET_OBJECTS:vamsgm> $<TARGET_OBJECTS:vamspool>)
vams_pch(vamssim)
target_include_directories(vamssim PUBLIC include runtime)
set_target_properties(vamssim PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} POSITION_INDEPENDENT_CODE ON)

# --- the compiler as a library: every tool and every test links this -------------------
file(GLOB_RECURSE VAMS_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.cpp)
list(FILTER VAMS_SOURCES EXCLUDE REGEX "/src/simd/kernels\\.cpp$")
list(FILTER VAMS_SOURCES EXCLUDE REGEX "/src/sim/")
list(FILTER VAMS_SOURCES EXCLUDE REGEX "/src/gm/")
list(FILTER VAMS_SOURCES EXCLUDE REGEX "/src/dig/")
list(FILTER VAMS_SOURCES EXCLUDE REGEX "/src/elab/(design|eval|systf)\\.cpp$")
list(FILTER VAMS_SOURCES EXCLUDE REGEX "/src/base/(logic|digits)\\.cpp$")
list(FILTER VAMS_SOURCES EXCLUDE REGEX "/src/simd/dispatch\\.cpp$")

# --- vamsdig: the digital simulator's run time, without the syntax tree ------------------
# One kernel for `vera --run` (src/run binds a design into it) and for compiled digital
# programs (runtime/vams_dig_*.cpp read the image the compiler writes into it): threads,
# nets, primitives, system tasks, dumps, SDF (src/dig/*.cpp, include/vams/dig/kernel.h),
# over the elaborated design and its expression evaluator (src/elab/{design,eval,systf}.cpp)
# and the four-state operators (src/base/logic.cpp, in vamssim). No front-end header: checked here (planner.h is
# private to src/dig/plan*.cpp, image_io.h to image.cpp and save.cpp).
file(GLOB VAMSDIG_KERNEL CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/dig/*.cpp)
set(VAMSDIG_SOURCES ${VAMSDIG_KERNEL} ${CMAKE_SOURCE_DIR}/src/elab/design.cpp ${CMAKE_SOURCE_DIR}/src/elab/eval.cpp
    ${CMAKE_SOURCE_DIR}/src/elab/systf.cpp ${CMAKE_SOURCE_DIR}/src/simd/dispatch.cpp
    ${CMAKE_SOURCE_DIR}/runtime/vams_dig_main.cpp ${CMAKE_SOURCE_DIR}/runtime/vams_dig_program.cpp ${CMAKE_SOURCE_DIR}/runtime/vams_dig_mixed.cpp ${CMAKE_SOURCE_DIR}/runtime/vams_dig_lib.cpp ${CMAKE_SOURCE_DIR}/runtime/vams_turn.cpp)
foreach(file ${VAMSDIG_KERNEL} ${CMAKE_SOURCE_DIR}/include/vams/dig/kernel.h ${CMAKE_SOURCE_DIR}/runtime/vams_dig_main.cpp
        ${CMAKE_SOURCE_DIR}/runtime/vams_dig_program.cpp ${CMAKE_SOURCE_DIR}/runtime/vams_dig_mixed.cpp ${CMAKE_SOURCE_DIR}/runtime/vams_dig_lib.cpp ${CMAKE_SOURCE_DIR}/runtime/vams_turn.cpp)
  file(STRINGS ${file} quoted_includes REGEX "^[ \t]*#[ \t]*include[ \t]*\"")
  foreach(line ${quoted_includes})
    if(NOT line MATCHES "\"(planner\\.h|image_io\\.h|vams/(dig|sim)/[a-z_]+\\.h|vams/elab/(design|eval|systf)\\.h|vams/base/[a-z_]+\\.h|vams/simd/kernels\\.h|vams_model\\.h|vams_dig\\.h|vams_core\\.h)\"")
      message(FATAL_ERROR "${file}: `${line}`: vamsdig may include only vams/dig, vams/sim, vams/base, vams/simd/kernels.h and vams/elab/{design,eval,systf} headers")
    endif()
  endforeach()
endforeach()
add_library(vamsdig STATIC ${VAMSDIG_SOURCES})
vams_pch(vamsdig)
target_include_directories(vamsdig PUBLIC include runtime)
target_link_libraries(vamsdig PUBLIC vamssim)
set_target_properties(vamsdig PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} POSITION_INDEPENDENT_CODE ON)

# --- libvamscore.a: what the digital file of --emit=core calls (docs/core-mixed.md) --------
# The kernel with the C++ library and the unwinder in one object (tools/core_library.cmake). It takes GNU ld, for lld joins no sections of an
# object, and the static C++ library: without them there is no such library, and only that output misses it.
find_program(VAMS_GNU_LD NAMES ld.bfd ld)
execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libstdc++.a OUTPUT_VARIABLE VAMS_STATIC_CXX OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${VAMS_GNU_LD} --help OUTPUT_VARIABLE VAMS_GNU_LD_HELP ERROR_QUIET)
if(CMAKE_OBJCOPY AND IS_ABSOLUTE "${VAMS_STATIC_CXX}" AND VAMS_GNU_LD_HELP MATCHES "force-group-allocation" AND NOT VAMS_SANITIZE)
  add_executable(no_unique tools/gen/no_unique.cpp)
  add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/libvamscore.a
    COMMAND ${CMAKE_COMMAND} -DCXX=${CMAKE_CXX_COMPILER} -DLD=${VAMS_GNU_LD} -DNM=${CMAKE_NM} -DOBJCOPY=${CMAKE_OBJCOPY} -DAR=${CMAKE_AR}
            -DNO_UNIQUE=$<TARGET_FILE:no_unique> -DLIBS=$<TARGET_FILE:vamsdig>,$<TARGET_FILE:vamssim>,$<TARGET_OBJECTS:vamsunload> -DOUT=${CMAKE_BINARY_DIR}/libvamscore.a -P ${CMAKE_SOURCE_DIR}/tools/core_library.cmake
    DEPENDS vamsdig vamssim no_unique $<TARGET_OBJECTS:vamsunload> ${CMAKE_SOURCE_DIR}/tools/core_library.cmake VERBATIM COMMENT "Joining libvamscore.a")
  add_custom_target(vamscore ALL DEPENDS ${CMAKE_BINARY_DIR}/libvamscore.a)
  set(VAMS_CORE_LIBRARY ${CMAKE_BINARY_DIR}/libvamscore.a)
else()
  message(STATUS "no libvamscore.a: it takes GNU ld, objcopy and a static libstdc++ (--emit=core --digital has nothing to link with)")
endif()

# --- vamsvpi: everything before the back end, and `--run`: no LLVM ------------------------
# The compiler has it, and so has a program that takes VPI applications: it elaborates its own source again (src/run/program_vpi.h).
set(VAMSVPI_SOURCES ${VAMS_SOURCES})
list(FILTER VAMSVPI_SOURCES EXCLUDE REGEX "/src/(backend|rtlil)/|/src/driver/(compilation|emit|output|session|shape)\\.cpp$")
list(REMOVE_ITEM VAMS_SOURCES ${VAMSVPI_SOURCES})
add_library(vamsvpi STATIC ${VAMSVPI_SOURCES})
vams_pch(vamsvpi)
target_include_directories(vamsvpi PUBLIC include ${GEN_DIR} PRIVATE runtime)
target_link_libraries(vamsvpi PUBLIC Threads::Threads vamsdig vamssim)
set_target_properties(vamsvpi PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_dependencies(vamsvpi vams_gen)
add_library(vams STATIC ${VAMS_SOURCES})
vams_pch(vams)
target_link_libraries(vams PUBLIC vamsvpi)

# --- SIMD kernels: one source file, one object per instruction set ----------------------
# src/simd/kernels.cpp is written against base/simd.h and takes its register width from
# the -m flags it is compiled with. The variants are chosen between at start-up
# (src/simd/dispatch.cpp), so the binary uses AVX-512 where the CPU has it and still
# runs on a baseline x86-64. Other architectures get one variant at their baseline.
function(vams_simd_variant name)
  add_library(vams_simd_${name} OBJECT src/simd/kernels.cpp)
  target_include_directories(vams_simd_${name} PRIVATE include)
  target_compile_definitions(vams_simd_${name} PRIVATE VAMS_SIMD_VARIANT=${name})
  target_compile_options(vams_simd_${name} PRIVATE ${ARGN})
  set_target_properties(vams_simd_${name} PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_sources(vamsdig PRIVATE $<TARGET_OBJECTS:vams_simd_${name}>)   # the interner's hash: the compiler and programs
  string(TOUPPER ${name} upper)
  target_compile_definitions(vamsdig PRIVATE VAMS_SIMD_HAVE_${upper})
endfunction()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
  vams_simd_variant(sse2)
  vams_simd_variant(avx2 -mavx2 -mbmi -mbmi2 -mlzcnt -mpopcnt)
  # Clang older than 19 with libstdc++ 13 cannot compile 512-bit byte comparisons of
  # <experimental/simd>; probe instead of assuming.
  include(CheckCXXSourceCompiles)
  set(VAMS_AVX512_FLAGS -mavx512f -mavx512bw -mavx512vl -mavx512dq -mbmi -mbmi2 -mlzcnt -mpopcnt)
  string(REPLACE ";" " " CMAKE_REQUIRED_FLAGS "-std=c++23;${VAMS_AVX512_FLAGS}")
  check_cxx_source_compiles("#include <experimental/simd>
    int main() { std::experimental::native_simd<unsigned char> a(1), b(2); return (int)(a < b).__to_bitset().to_ullong(); }" VAMS_SIMD_AVX512_COMPILES)
  unset(CMAKE_REQUIRED_FLAGS)
  if(VAMS_SIMD_AVX512_COMPILES)
    vams_simd_variant(avx512 ${VAMS_AVX512_FLAGS})
  else()
    message(STATUS "vera: this compiler cannot build the AVX-512 kernels; AVX2 is the widest variant")
  endif()
else()
  vams_simd_variant(native)
endif()

# --- LLVM: the back end links the LLVM shared library and uses its C API --------------------
# The C API is ABI-stable, so any LLVM >= 18 works. Headers are optional: without
# llvm-dev installed, include/vams/backend/llvm_c.h declares what is used.
set(VAMS_LLVM_LIBRARY "" CACHE FILEPATH "libLLVM shared library (found automatically when empty)")
if(NOT VAMS_LLVM_LIBRARY)
  # The newest one: 23 is what vera is developed with (LLVM 18 miscompiles a masked merge,
  # src/backend/llvm_compile.cpp works around it).
  set(VAMS_LLVM_CONFIG_NAMES "")
  set(VAMS_LLVM_NAMES "")
  foreach(v RANGE 30 18 -1)
    list(APPEND VAMS_LLVM_CONFIG_NAMES llvm-config-${v})
    list(APPEND VAMS_LLVM_NAMES LLVM-${v})
  endforeach()
  find_program(VAMS_LLVM_CONFIG NAMES ${VAMS_LLVM_CONFIG_NAMES} llvm-config NAMES_PER_DIR)
  set(VAMS_LLVM_HINTS "")
  if(VAMS_LLVM_CONFIG)
    execute_process(COMMAND ${VAMS_LLVM_CONFIG} --libdir OUTPUT_VARIABLE VAMS_LLVM_LIBDIR OUTPUT_STRIP_TRAILING_WHITESPACE)
    execute_process(COMMAND ${VAMS_LLVM_CONFIG} --includedir OUTPUT_VARIABLE VAMS_LLVM_INCLUDEDIR OUTPUT_STRIP_TRAILING_WHITESPACE)
    list(APPEND VAMS_LLVM_HINTS ${VAMS_LLVM_LIBDIR})
  endif()
  list(APPEND VAMS_LLVM_NAMES LLVM libLLVM.so.1)
  if(VAMS_LLVM_CONFIG)   # prefer the library of the LLVM that llvm-config belongs to
    execute_process(COMMAND ${VAMS_LLVM_CONFIG} --version OUTPUT_VARIABLE VAMS_LLVM_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE)
    string(REGEX MATCH "^[0-9]+" VAMS_LLVM_MAJOR "${VAMS_LLVM_VERSION}")
    list(INSERT VAMS_LLVM_NAMES 0 LLVM-${VAMS_LLVM_MAJOR})
  endif()
  find_library(VAMS_LLVM_FOUND NAMES ${VAMS_LLVM_NAMES} HINTS ${VAMS_LLVM_HINTS})
  if(NOT VAMS_LLVM_FOUND)
    message(FATAL_ERROR "vera needs the LLVM shared library (libLLVM, version 18 or newer). Install llvm, or pass -DVAMS_LLVM_LIBRARY=/path/to/libLLVM.so")
  endif()
  set(VAMS_LLVM_LIBRARY ${VAMS_LLVM_FOUND})
endif()
message(STATUS "vera: LLVM library ${VAMS_LLVM_LIBRARY}")
target_link_libraries(vams PUBLIC ${VAMS_LLVM_LIBRARY})
# The C API's headers, if they are of this library's version: an opcode or a name can differ (LLVM 23 renumbered the
# branches). Looked for beside the library, where Debian (lib/llvm-N/include), an LLVM build and its own installer
# (include) put them, and where llvm-config says. None, or only others: vera's own declarations.
file(REAL_PATH ${VAMS_LLVM_LIBRARY} VAMS_LLVM_REAL)
if(NOT "${VAMS_LLVM_ASKED}" STREQUAL "${VAMS_LLVM_REAL}")   # its version, from the library: a file can be called libLLVM.so.1
  file(WRITE ${CMAKE_BINARY_DIR}/llvm_version.c "#include <dlfcn.h>
#include <stdio.h>
int main(int c, char** v) {
  void* lib = c > 1 ? dlopen(v[1], RTLD_LAZY) : 0;
  void (*version)(unsigned*, unsigned*, unsigned*) = 0;
  unsigned major = 0, minor = 0, patch = 0;
  if (lib) *(void**)&version = dlsym(lib, \"LLVMGetVersion\");
  if (!version) return 1;
  version(&major, &minor, &patch);
  printf(\"%u\", major);
  return 0;
}
")
  try_run(VAMS_LLVM_RAN VAMS_LLVM_BUILT ${CMAKE_BINARY_DIR}/llvm_version ${CMAKE_BINARY_DIR}/llvm_version.c LINK_LIBRARIES ${CMAKE_DL_LIBS}
          RUN_OUTPUT_VARIABLE VAMS_LLVM_SAYS ARGS ${VAMS_LLVM_REAL})
  if(NOT VAMS_LLVM_BUILT OR NOT "${VAMS_LLVM_RAN}" STREQUAL "0")   # cross-compiling, or a library it needs is not on the path
    string(REGEX MATCH "LLVM[^0-9]*([0-9]+)[^/]*$" _ "${VAMS_LLVM_REAL}")
    set(VAMS_LLVM_SAYS "${CMAKE_MATCH_1}")
    if(NOT VAMS_LLVM_SAYS OR VAMS_LLVM_SAYS LESS 18)
      string(REGEX MATCH "llvm-([0-9]+)/" _ "${VAMS_LLVM_REAL}")
      set(VAMS_LLVM_SAYS "${CMAKE_MATCH_1}")
    endif()
  endif()
  unset(VAMS_LLVM_RAN CACHE)
  set(VAMS_LLVM_ASKED "${VAMS_LLVM_REAL}" CACHE INTERNAL "the library VAMS_LLVM_LIBRARY_MAJOR is the version of")
  set(VAMS_LLVM_LIBRARY_MAJOR "${VAMS_LLVM_SAYS}" CACHE INTERNAL "")
endif()
message(STATUS "vera: LLVM version ${VAMS_LLVM_LIBRARY_MAJOR}")
get_filename_component(VAMS_LLVM_DIR ${VAMS_LLVM_REAL} DIRECTORY)
set(VAMS_LLVM_HEADERS "")
foreach(dir ${VAMS_LLVM_INCLUDEDIR} ${VAMS_LLVM_DIR}/llvm-${VAMS_LLVM_LIBRARY_MAJOR}/include ${VAMS_LLVM_DIR}/../llvm-${VAMS_LLVM_LIBRARY_MAJOR}/include ${VAMS_LLVM_DIR}/../include
            /usr/lib/llvm-${VAMS_LLVM_LIBRARY_MAJOR}/include)
  if(NOT VAMS_LLVM_HEADERS AND EXISTS ${dir}/llvm-c/Core.h AND EXISTS ${dir}/llvm/Config/llvm-config.h)
    file(STRINGS ${dir}/llvm/Config/llvm-config.h VAMS_LLVM_LINE REGEX "define LLVM_VERSION_MAJOR")
    string(REGEX MATCH "[0-9]+" VAMS_LLVM_HEADER_MAJOR "${VAMS_LLVM_LINE}")
    if(VAMS_LLVM_LIBRARY_MAJOR AND VAMS_LLVM_HEADER_MAJOR STREQUAL VAMS_LLVM_LIBRARY_MAJOR)
      set(VAMS_LLVM_HEADERS ${dir})
    endif()
  endif()
endforeach()
option(VAMS_LLVM_USE_HEADERS "Use the LLVM library's own headers when they are installed" ON)
if(VAMS_LLVM_HEADERS AND VAMS_LLVM_USE_HEADERS)
  message(STATUS "vera: LLVM headers ${VAMS_LLVM_HEADERS}")
  target_include_directories(vams SYSTEM PUBLIC ${VAMS_LLVM_HEADERS})
else()
  message(STATUS "vera: LLVM headers: none of version ${VAMS_LLVM_LIBRARY_MAJOR}, own declarations (include/vams/backend/llvm_c.h)")
  target_compile_definitions(vams PUBLIC VAMS_LLVM_FORCE_DECLS)
endif()

# --- the runtime linked into generated executables (plain C) -----------------
add_library(vamsrt STATIC runtime/vams_main.c)
set_target_properties(vamsrt PROPERTIES C_STANDARD 11 ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
target_compile_definitions(vamsrt PRIVATE _POSIX_C_SOURCE=200809L)
# (Of the one file that uses it: the objects of the others are the same in every build directory, and a compile cache can share them.)
set_property(SOURCE src/backend/link.cpp APPEND PROPERTY COMPILE_DEFINITIONS VAMS_RUNTIME_DIR="${VAMS_RUNTIME_DIR}")
add_dependencies(vams vamsrt)
# What lld needs to link programs and libraries without a C compiler, beside GCC's libraries (tools/release/stage.sh).
add_library(vamsunload OBJECT runtime/vams_unload.c)   # (in libvamscore.a too)
add_library(vamsstart STATIC runtime/vams_start.c $<TARGET_OBJECTS:vamsunload>)
set_target_properties(vamsunload vamsstart PROPERTIES C_STANDARD 11 ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} POSITION_INDEPENDENT_CODE ON)
target_compile_options(vamsunload PRIVATE -Wno-pedantic)   # a function pointer as void (*)(void*)
add_dependencies(vams vamsstart)
# The testbench of an executable built from a source with `//!` lines (C++: the reference
# runner of vamssim over the compiled model).
add_library(vamstb STATIC runtime/vams_tb.cpp runtime/vams_tb_lib.cpp)
target_include_directories(vamstb PRIVATE include runtime)
set_target_properties(vamstb PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_dependencies(vams vamstb vamssim)

target_include_directories(vams PRIVATE runtime)

# --- the OSDI callbacks linked into every `--emit=osdi` library (position-independent; --
# --- nothing but OSDI's own symbols is visible outside the library) -------------------------
add_library(vamsosdi STATIC runtime/vams_osdi.c)
set_target_properties(vamsosdi PROPERTIES C_STANDARD 11 ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
add_dependencies(vams vamsosdi)

# --- the device contract (runtime/vams_device.c), linked into every library and program -----
add_library(vamsdev STATIC runtime/vams_device.c runtime/vams_owned.c runtime/vams_limit.c runtime/vams_calls.c runtime/vams_batch.c $<TARGET_OBJECTS:vamsgm> $<TARGET_OBJECTS:vamspool>)
target_include_directories(vamsdev PRIVATE runtime)
set_target_properties(vamsdev PROPERTIES C_STANDARD 11 ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
target_compile_definitions(vamsdev PRIVATE _POSIX_C_SOURCE=200809L)
add_dependencies(vams vamsdev)
# --- the run-time libraries again, for link-time optimisation (src/backend/link.cpp) ---------
# <build>/lto/lib*.a: the same members, but the files whose functions the generated code calls
# in its inner loops are ThinLTO bitcode, which lld inlines into the kernels. Only those: a
# bitcode member is compiled in every link that takes it (measured in docs/backend.md).
# lto/symbols: the functions a call of which makes LTO worth it (--lto=auto).
# Needs clang (GCC writes no LLVM bitcode); without it, or with VAMS_RUNTIME_LTO=OFF, or in a
# sanitizer build, there is no such directory and vera links without LTO. The numbers must
# be GCC's to the last bit: no contraction (clang fuses a * b + c by default).
option(VAMS_RUNTIME_LTO "Build the run-time libraries as LLVM bitcode too, when clang is installed" ON)
set(VAMS_LTO_DIR ${CMAKE_BINARY_DIR}/lto)
set(VAMS_LTO_READY OFF)
if(VAMS_RUNTIME_LTO AND NOT VAMS_SANITIZE AND NOT CMAKE_VERSION VERSION_LESS 3.20)
  set(VAMS_LTO_CLANG_NAMES clang)
  if(VAMS_LLVM_LIBRARY_MAJOR)
    list(INSERT VAMS_LTO_CLANG_NAMES 0 clang-${VAMS_LLVM_LIBRARY_MAJOR})
  endif()
  find_program(VAMS_LTO_CLANG NAMES ${VAMS_LTO_CLANG_NAMES})
  if(VAMS_LTO_CLANG)
    execute_process(COMMAND ${VAMS_LTO_CLANG} --version OUTPUT_VARIABLE VAMS_LTO_CLANG_TEXT ERROR_QUIET)
    string(REGEX MATCH "clang version ([0-9]+)" _ "${VAMS_LTO_CLANG_TEXT}")
    set(VAMS_LTO_MAJOR "${CMAKE_MATCH_1}")
    get_filename_component(VAMS_LTO_BIN ${VAMS_LTO_CLANG} REALPATH)
    get_filename_component(VAMS_LTO_BIN ${VAMS_LTO_BIN} DIRECTORY)
    if(NOT "${VAMS_LTO_TOOLS_MAJOR}" STREQUAL "${VAMS_LTO_MAJOR}")   # another clang than last time: its own tools, an older one cannot read its bitcode
      unset(VAMS_LTO_AR CACHE)
      unset(VAMS_LTO_NM CACHE)
      set(VAMS_LTO_TOOLS_MAJOR "${VAMS_LTO_MAJOR}" CACHE INTERNAL "the version VAMS_LTO_AR and VAMS_LTO_NM were looked for")
    endif()
    find_program(VAMS_LTO_AR NAMES llvm-ar llvm-ar-${VAMS_LTO_MAJOR} HINTS ${VAMS_LTO_BIN})   # it indexes bitcode members
    find_program(VAMS_LTO_NM NAMES llvm-nm llvm-nm-${VAMS_LTO_MAJOR} HINTS ${VAMS_LTO_BIN})
    if(VAMS_LTO_MAJOR AND VAMS_LTO_AR AND VAMS_LTO_NM)
      set(VAMS_LTO_READY ON)
    endif()
  endif()
endif()
# vams_lto_library(<library target> <language standard flags> FILES <bitcode sources>)
function(vams_lto_library name)
  cmake_parse_arguments(L "" "" "FLAGS;FILES" ${ARGN})
  set(objects "")
  set(members "")
  foreach(src ${L_FILES})
    get_filename_component(base ${src} NAME)
    set(obj ${VAMS_LTO_DIR}/${name}.${base}.bc)
    add_custom_command(OUTPUT ${obj}
      COMMAND ${VAMS_LTO_CLANG} ${L_FLAGS} -O2 -DNDEBUG -fPIC -ffp-contract=off -flto=thin -w -I${CMAKE_SOURCE_DIR}/include -I${CMAKE_SOURCE_DIR}/runtime
              -MD -MT ${obj} -MF ${obj}.d -c ${CMAKE_SOURCE_DIR}/${src} -o ${obj}
      DEPENDS ${CMAKE_SOURCE_DIR}/${src} DEPFILE ${obj}.d
      COMMENT "LLVM bitcode of ${src}" VERBATIM)
    list(APPEND objects ${obj})
    list(APPEND members ${base}.o)
  endforeach()
  set(lib ${VAMS_LTO_DIR}/lib${name}.a)
  add_custom_command(OUTPUT ${lib}
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${name}> ${lib}
    COMMAND ${VAMS_LTO_AR} dD ${lib} ${members}
    COMMAND ${VAMS_LTO_AR} rcsD ${lib} ${objects}
    DEPENDS ${objects} ${name} VERBATIM
    COMMENT "Archiving lto/lib${name}.a")
  set_property(GLOBAL APPEND PROPERTY VAMS_LTO_LIBRARIES ${lib})
endfunction()
if(VAMS_LTO_READY)
  file(MAKE_DIRECTORY ${VAMS_LTO_DIR})
  file(WRITE ${VAMS_LTO_DIR}/llvm-version.tmp "${VAMS_LTO_MAJOR}\n")
  file(COPY_FILE ${VAMS_LTO_DIR}/llvm-version.tmp ${VAMS_LTO_DIR}/llvm-version ONLY_IF_DIFFERENT)
  set(VAMS_LTO_CXX --driver-mode=g++ -std=c++23)
  if(VAMS_LTO_MAJOR LESS 19)   # see the toolchain note above
    list(APPEND VAMS_LTO_CXX -D__cpp_concepts=202002L -Wno-builtin-macro-redefined)
  endif()
  vams_lto_library(vamssim FLAGS ${VAMS_LTO_CXX} FILES src/sim/analog_ops.cpp)
  vams_lto_library(vamsdig FLAGS ${VAMS_LTO_CXX} FILES src/dig/compiled.cpp)   # --lto=all only
  add_custom_command(OUTPUT ${VAMS_LTO_DIR}/symbols
    COMMAND ${VAMS_LTO_NM} --defined-only --extern-only --format=just-symbols ${VAMS_LTO_DIR}/vamssim.analog_ops.cpp.bc > ${VAMS_LTO_DIR}/symbols
    DEPENDS ${VAMS_LTO_DIR}/vamssim.analog_ops.cpp.bc VERBATIM)
  get_property(VAMS_LTO_ALL GLOBAL PROPERTY VAMS_LTO_LIBRARIES)
  add_custom_target(vams_runtime_lto DEPENDS ${VAMS_LTO_ALL} ${VAMS_LTO_DIR}/symbols)
  add_dependencies(vams vams_runtime_lto)
  message(STATUS "vera: run-time libraries for LTO with ${VAMS_LTO_CLANG} (LLVM ${VAMS_LTO_MAJOR})")
else()
  file(REMOVE_RECURSE ${VAMS_LTO_DIR})
  message(STATUS "vera: no run-time libraries for LTO (needs clang, llvm-ar and llvm-nm)")
endif()

# --- a C host of the device contract: loads a shared library and drives every concept (tests)
add_executable(vera-contract-host tests/host/contract_host.c)
set_target_properties(vera-contract-host PROPERTIES C_STANDARD 11)
target_compile_definitions(vera-contract-host PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(vera-contract-host PRIVATE ${CMAKE_DL_LIBS} m)

# --- a minimal OSDI host: loads a .osdi and drives it the way a simulator does (tests) -------
add_executable(vera-osdi-host tests/host/osdi_host.c)
set_target_properties(vera-osdi-host PROPERTIES C_STANDARD 11)
target_compile_definitions(vera-osdi-host PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(vera-osdi-host PRIVATE ${CMAKE_DL_LIBS} m)

foreach(tool vera vera-test vera-bench vera-gm)
  if(EXISTS ${CMAKE_SOURCE_DIR}/tools/${tool}/main.cpp)
    file(GLOB TOOL_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tools/${tool}/*.cpp)
    add_executable(${tool} ${TOOL_SOURCES})
    target_link_libraries(${tool} PRIVATE vams)
  endif()
endforeach()
target_link_libraries(vera-bench PRIVATE ${CMAKE_DL_LIBS})
add_dependencies(vera-bench vamsosdi vamsdev vamssim vamsrt)   # it links OSDI libraries (the speed gate)
target_include_directories(vera-gm PRIVATE runtime)
target_link_libraries(vera-gm PRIVATE ${CMAKE_DL_LIBS})
target_compile_definitions(vera-gm PRIVATE VAMS_RUNTIME_DIR="${CMAKE_BINARY_DIR}")
add_dependencies(vera-gm vamsdev)
# `check: osdi` tests run the host on the libraries they build.
target_compile_definitions(vera-test PRIVATE VAMS_OSDI_HOST="${CMAKE_BINARY_DIR}/vera-osdi-host" VAMS_VERA="${CMAKE_BINARY_DIR}/vera")
add_dependencies(vera-test vera-osdi-host vera)
# The driver finds disciplines.vams / constants.vams without -I.
target_compile_definitions(vera PRIVATE VAMS_STDLIB_DIR="${VAMS_STDLIB_DIR}" VAMS_VERSION="${PROJECT_VERSION}")
target_include_directories(vera PRIVATE ${GEN_DIR})
add_dependencies(vera vams_commit)
# The speed gate (tools/vera-bench/gate.h) has a baseline per build type, compiler and LLVM.
target_compile_definitions(vera-bench PRIVATE VAMS_STDLIB_DIR="${CMAKE_SOURCE_DIR}/stdlib" VAMS_BUILD_TYPE="${CMAKE_BUILD_TYPE}"
  $<$<BOOL:${VAMS_SANITIZE}>:VAMS_SANITIZE>)

file(GLOB UNITTEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/unittests/*.cpp)
if(UNITTEST_SOURCES)
  add_executable(vera-unittests ${UNITTEST_SOURCES})
  vams_pch(vera-unittests)
  target_link_libraries(vera-unittests PRIVATE vams)
  # the device-contract tests build libraries and drive them with the C host
  add_dependencies(vera-unittests vera vera-gm vera-contract-host vamsdev vamsosdi vamsrt vamssim vamstb)
  target_compile_definitions(vera-unittests PRIVATE VAMS_CONTRACT_HOST="${CMAKE_BINARY_DIR}/vera-contract-host" VAMS_OSDI_HOST="${CMAKE_BINARY_DIR}/vera-osdi-host" VAMS_VERA="${CMAKE_BINARY_DIR}/vera" VAMS_GM="${CMAKE_BINARY_DIR}/vera-gm")
  target_include_directories(vera-unittests PRIVATE runtime)
endif()

# Fuzzing: the same entry point is built twice. `vera-fuzz-smoke` drives it with a
# deterministic built-in mutator (runs everywhere, part of check.sh); with -DVAMS_FUZZ=ON
# and clang it is also built as a real coverage-guided libFuzzer target.
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/fuzz/fuzz_frontend.cpp)
  add_executable(vera-fuzz-smoke tests/fuzz/fuzz_frontend.cpp)
  target_compile_definitions(vera-fuzz-smoke PRIVATE VAMS_FUZZ_STANDALONE)
  target_link_libraries(vera-fuzz-smoke PRIVATE vams)
  if(VAMS_FUZZ)
    # vera-fuzz lets the input choose the stage; the others pin it (lexer, preprocessor,
    # parser, full pipeline, `--run` and RTLIL) so each stage can be fuzzed on its own corpus.
    set(FUZZ_STAGES "" lex pp parse full run)
    set(stage_index -1)
    foreach(stage IN LISTS FUZZ_STAGES)
      if(stage STREQUAL "")
        set(target vera-fuzz)
      else()
        set(target vera-fuzz-${stage})
      endif()
      add_executable(${target} tests/fuzz/fuzz_frontend.cpp)
      if(stage_index GREATER -1)
        target_compile_definitions(${target} PRIVATE VAMS_FUZZ_STAGE=${stage_index})
      endif()
      target_compile_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined)
      target_link_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined)
      target_link_libraries(${target} PRIVATE vams)
      math(EXPR stage_index "${stage_index} + 1")
    endforeach()
  endif()
endif()

# VPI applications (--vpi=<lib.so>, src/vpi) resolve the vpi_* routines from the program
# that loads them: those are exported from vera and vera-test.
foreach(tool vera vera-test)
  if(TARGET ${tool})
    target_link_options(${tool} PRIVATE "LINKER:--dynamic-list=${CMAKE_SOURCE_DIR}/src/vpi/vpi.dynlist")
    target_link_libraries(${tool} PRIVATE ${CMAKE_DL_LIBS})
  endif()
endforeach()

# --- installation: `cmake --install` (configured with -DVAMS_INSTALL=ON); the packages of a release: tools/release/ ------
install(TARGETS vera vera-osdi-host RUNTIME)
install(TARGETS vamsrt vamsstart vamssim vamsdig vamsvpi vamstb vamsosdi vamsdev ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/vera)
if(VAMS_LTO_READY)
  install(DIRECTORY ${VAMS_LTO_DIR} DESTINATION ${CMAKE_INSTALL_LIBDIR}/vera PATTERN "*.bc*" EXCLUDE PATTERN "*.tmp" EXCLUDE)
endif()
install(DIRECTORY stdlib DESTINATION ${CMAKE_INSTALL_DATADIR}/vera)
install(FILES LICENSE NOTICE DESTINATION ${CMAKE_INSTALL_DOCDIR})
if(VAMS_CORE_LIBRARY)
  install(FILES ${VAMS_CORE_LIBRARY} DESTINATION ${CMAKE_INSTALL_LIBDIR}/vera)
endif()
install(FILES runtime/vams_model.h runtime/vams_core.h include/vams/vpi/vpi_user.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vera)
