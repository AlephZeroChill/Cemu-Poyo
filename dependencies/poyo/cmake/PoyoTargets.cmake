# Shared target defaults and the two helpers every module uses:
#   poyo_library(<name> SOURCES <files...> [DEPS <targets...>])
#   poyo_test(<name> SOURCES <files...> [DEPS <targets...>])   (registered with ctest; cross builds run it through
#                                                                CMAKE_CROSSCOMPILING_EMULATOR: qemu / wine)

set(POYO_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)

function(poyo_defaults target)
  target_compile_features(${target} PUBLIC cxx_std_20)
  target_include_directories(${target} PUBLIC ${POYO_ROOT}/include ${POYO_ROOT}/src)
  if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # Clang's /fp:precise enables contraction. Use Poyo's explicit floating-point flags instead.
    get_target_property(poyo_compile_options ${target} COMPILE_OPTIONS)
    if(poyo_compile_options)
      list(REMOVE_ITEM poyo_compile_options /fp:precise)
      set_property(TARGET ${target} PROPERTY COMPILE_OPTIONS "${poyo_compile_options}")
    endif()
    target_compile_options(${target} PRIVATE /clang:-Wall -Wextra -Wno-unused-parameter /EHs-c- /GR-
                                             -fno-strict-aliasing /clang:-ffp-contract=off /clang:-fno-fast-math)
    if(POYO_SANITIZE)
      message(FATAL_ERROR "POYO_SANITIZE is unsupported with clang-cl")
    endif()
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti
                                             -fno-strict-aliasing)
    # Bit-exact floating point: keep multiply and add separate and disable fast-math reassociation.
    target_compile_options(${target} PRIVATE -ffp-contract=off -fno-fast-math)
  endif()
  if(POYO_WERROR)
    target_compile_options(${target} PRIVATE -Werror)
  endif()
  if(POYO_SANITIZE)
    target_compile_options(${target} PUBLIC -fsanitize=${POYO_SANITIZE} -fno-omit-frame-pointer
                                            -fno-sanitize-recover=all)
    target_link_options(${target} PUBLIC -fsanitize=${POYO_SANITIZE})
  endif()
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    # One binary per architecture: baseline x86-64 (SSE2). Newer instructions only behind run-time CPUID checks.
    target_compile_options(${target} PRIVATE -march=x86-64 -mtune=generic)
  endif()
endfunction()

function(poyo_library name)
  cmake_parse_arguments(ARG "" "" "SOURCES;DEPS" ${ARGN})
  add_library(${name} STATIC ${ARG_SOURCES})
  poyo_defaults(${name})
  if(ARG_DEPS)
    target_link_libraries(${name} PUBLIC ${ARG_DEPS})
  endif()
endfunction()

function(poyo_test name)
  cmake_parse_arguments(ARG "" "" "SOURCES;DEPS" ${ARGN})
  add_executable(${name} ${ARG_SOURCES} ${POYO_ROOT}/tests/harness.cpp)
  poyo_defaults(${name})
  target_link_libraries(${name} PRIVATE ${ARG_DEPS})
  if(WIN32 AND NOT MSVC)
    target_link_options(${name} PRIVATE -static)
  endif()
  add_test(NAME ${name} COMMAND ${name})
endfunction()
