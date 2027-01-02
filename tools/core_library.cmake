# libvamscore.a: one object with the digital kernel, the C++ library and the unwinder in it, and no name to be seen but those that
# the text of --emit=core --digital calls. So a C compiler links it, also one whose C++ library is another one (`zig cc`); it needs
# libc and libm. One in C++ has a library with the same names, so the unique ones are hidden too (tools/gen/no_unique.cpp).
# No --gc-sections: with it ld 2.38 writes an .eh_frame that no linker can make a table of, and it saves 3 KB.
#
#     cmake -DCXX= -DLD= -DNM= -DOBJCOPY= -DAR= -DNO_UNIQUE= -DLIBS=a,b -DOUT=libvamscore.a -P core_library.cmake
string(REPLACE "," ";" LIBS "${LIBS}")
foreach(part libstdc++.a libgcc_eh.a libgcc.a)
  execute_process(COMMAND ${CXX} -print-file-name=${part} OUTPUT_VARIABLE at OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT IS_ABSOLUTE "${at}")
    message(FATAL_ERROR "${CXX} has no ${part}")
  endif()
  list(APPEND LIBS "${at}")
endforeach()
list(GET LIBS 0 kernel)
execute_process(COMMAND ${NM} --defined-only --extern-only ${kernel} OUTPUT_VARIABLE names ERROR_QUIET)
string(REGEX MATCHALL "[^ \n]+\n" names "${names}")
set(roots "")
set(keep "")
foreach(name ${names})
  string(STRIP "${name}" name)
  if(name MATCHES "^(vd_[a-z]|vams_turn|_ZN4vams3dig10ProgramAbi)" AND NOT name MATCHES "^vd_(lib|mixed)_")
    list(APPEND roots -u ${name})
    string(APPEND keep "${name}\n")
  endif()
endforeach()
file(WRITE ${OUT}.names "${keep}")
get_filename_component(dir ${OUT} DIRECTORY)
foreach(step "${LD};-r;--force-group-allocation;${roots};-o;${OUT}.o;--start-group;${LIBS};--end-group" "${NO_UNIQUE};${OUT}.o"
             "${OBJCOPY};--keep-global-symbols=${OUT}.names;--strip-debug;${OUT}.o"
             "${CMAKE_COMMAND};-E;rm;-f;${OUT}" "${AR};rcsD;${OUT};${OUT}.o" "${CMAKE_COMMAND};-E;rm;-f;${OUT}.o;${OUT}.names")
  execute_process(COMMAND ${step} RESULT_VARIABLE bad ERROR_VARIABLE why)
  if(bad)
    message(FATAL_ERROR "${step}: ${why}")
  endif()
endforeach()
