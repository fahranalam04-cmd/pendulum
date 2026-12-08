cmake_minimum_required(VERSION 3.20)
project(pendulum VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Sanitizers. "address,undefined" needs a runtime library (Linux CI);
# "trap" uses -fsanitize-trap, which needs none and works with MinGW GCC.
set(PENDULUM_SANITIZE "" CACHE STRING "Sanitizers: empty, 'address,undefined' or 'trap'")
option(PENDULUM_WERROR "Treat warnings as errors" OFF)
# Test-only: compiles in deliberately wrong behaviour that negative-control
# tests switch on at run time. Off by default; the numbers in reports/ come
# from builds without it.
option(PENDULUM_PLANTED_BUGS "Compile in planted bugs for negative controls" OFF)
option(PENDULUM_PORTABLE_DISPATCH_ONLY
       "Build the fast engine with switch dispatch only, as a compiler without computed goto or guaranteed tail calls (MSVC) does"
       OFF)

add_library(pendulum_options INTERFACE)
if(MSVC)
  target_compile_options(pendulum_options INTERFACE /W4 /fp:precise /utf-8 /permissive-)
  if(PENDULUM_WERROR)
    target_compile_options(pendulum_options INTERFACE /WX)
  endif()
else()
  # Exact IEEE semantics: no contraction into fused multiply-add, no fast-math.
  target_compile_options(pendulum_options INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion
    -ffp-contract=off -fno-fast-math)
  if(PENDULUM_WERROR)
    target_compile_options(pendulum_options INTERFACE -Werror)
  endif()
  if(PENDULUM_SANITIZE STREQUAL "trap")
    # float-cast-overflow is not part of -fsanitize=undefined but is the
    # undefined behaviour a wasm engine is most exposed to.
    target_compile_options(pendulum_options INTERFACE
      -fsanitize=undefined,float-cast-overflow
      -fsanitize-trap=undefined,float-cast-overflow -fno-omit-frame-pointer)
  elseif(PENDULUM_SANITIZE)
    target_compile_options(pendulum_options INTERFACE
      -fsanitize=${PENDULUM_SANITIZE},float-cast-overflow -fno-sanitize-recover=all
      -fno-omit-frame-pointer)
    target_link_options(pendulum_options INTERFACE -fsanitize=${PENDULUM_SANITIZE})
  endif()
endif()
if(PENDULUM_PORTABLE_DISPATCH_ONLY)
  target_compile_definitions(pendulum_options INTERFACE PENDULUM_PORTABLE_DISPATCH_ONLY=1)
endif()

# The same engine compiled to WebAssembly with Emscripten (docs/DESIGN.md
# section 11; web/API.md). scripts/build_web.sh configures it.
if(EMSCRIPTEN)
  # The decoder and validator report errors with C++ exceptions; WebAssembly
  # exception handling makes them work without a JavaScript trampoline on
  # every call. The engine never recurses on the host stack for WebAssembly
  # calls, but the validator's frames are more than Emscripten's default
  # 64 KiB stack holds.
  target_compile_options(pendulum_options INTERFACE -fwasm-exceptions)
  target_link_options(pendulum_options INTERFACE -fwasm-exceptions -sALLOW_MEMORY_GROWTH=1
                      -sMAXIMUM_MEMORY=4GB -sSTACK_SIZE=4MB)
  # Tail-call dispatch exists in WebAssembly only with the tail-call feature.
  # Without it Clang ignores [[clang::musttail]] with a warning and the
  # chain of handlers overflows the stack at run time, so that warning is an
  # error.
  option(PENDULUM_WASM_TAIL_CALL "Emscripten: enable the tail-call feature (tail-call dispatch)" OFF)
  if(PENDULUM_WASM_TAIL_CALL)
    target_compile_options(pendulum_options INTERFACE -mtail-call -Werror=unknown-attributes)
    target_link_options(pendulum_options INTERFACE -mtail-call)
  endif()
endif()
if(PENDULUM_PLANTED_BUGS)
  target_compile_definitions(pendulum_options INTERFACE PENDULUM_PLANTED_BUGS=1)
endif()

add_library(pendulum STATIC
  src/base/utf8.cpp
  src/base/vmem.cpp
  src/wasm/opcodes.cpp
  src/wasm/decoder.cpp
  src/wasm/validator.cpp
  src/runtime/memory.cpp
  src/runtime/store.cpp
  src/runtime/linker.cpp
  src/runtime/interp.cpp
  src/runtime/fast_translate.cpp
  src/runtime/fast_run.cpp
  src/runtime/exec.cpp
  src/debug/session.cpp
  src/wasi/hostfs_win.cpp
  src/wasi/hostfs_posix.cpp
  src/wasi/hostfs_names.cpp
  src/wasi/wasi.cpp
)
target_include_directories(pendulum PUBLIC src)
target_link_libraries(pendulum PUBLIC pendulum_options)

add_executable(pendulum-cli tools/pendulum/main.cpp tools/pendulum/debugger.cpp)
set_target_properties(pendulum-cli PROPERTIES OUTPUT_NAME pendulum)
target_link_libraries(pendulum-cli PRIVATE pendulum)

add_executable(pendulum-spectest
  tools/spectest/main.cpp
  tools/spectest/json.cpp
  tools/spectest/compare.cpp)
target_link_libraries(pendulum-spectest PRIVATE pendulum)

# Differential fuzzing: Pendulum's side always builds; the wasmtime oracle
# needs an unpacked wasmtime C API release (include/ and lib/).
add_executable(pendulum-fuzz-run tools/fuzz/pendulum_side.cpp)
target_link_libraries(pendulum-fuzz-run PRIVATE pendulum)

# The reverse-execution property test (docs/DESIGN.md section 9.3).
add_executable(pendulum-ttcheck tools/ttcheck/main.cpp)
target_include_directories(pendulum-ttcheck PRIVATE tools/fuzz)
target_link_libraries(pendulum-ttcheck PRIVATE pendulum)
set(PENDULUM_WASMTIME_C_API "" CACHE PATH "Root of an unpacked wasmtime C API release, for the fuzz oracle")
if(PENDULUM_WASMTIME_C_API)
  add_executable(wasmtime-fuzz-run tools/fuzz/wasmtime_side.cpp)
  target_include_directories(wasmtime-fuzz-run PRIVATE ${PENDULUM_WASMTIME_C_API}/include)
  if(WIN32)
    target_link_libraries(wasmtime-fuzz-run PRIVATE ${PENDULUM_WASMTIME_C_API}/lib/libwasmtime.dll.a)
    add_custom_command(TARGET wasmtime-fuzz-run POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PENDULUM_WASMTIME_C_API}/lib/wasmtime.dll
              $<TARGET_FILE_DIR:wasmtime-fuzz-run>)
  else()
    target_link_libraries(wasmtime-fuzz-run PRIVATE ${PENDULUM_WASMTIME_C_API}/lib/libwasmtime.so)
    set_target_properties(wasmtime-fuzz-run PROPERTIES BUILD_RPATH ${PENDULUM_WASMTIME_C_API}/lib)
  endif()
endif()

# libFuzzer harness for the decoder and validator (Clang only).
option(PENDULUM_LIBFUZZER "Build the libFuzzer harness (needs Clang)" OFF)
if(PENDULUM_LIBFUZZER)
  add_executable(pendulum-libfuzzer tools/fuzz/libfuzzer_load.cpp)
  target_link_libraries(pendulum-libfuzzer PRIVATE pendulum)
  target_compile_options(pendulum-libfuzzer PRIVATE -fsanitize=fuzzer)
  target_link_options(pendulum-libfuzzer PRIVATE -fsanitize=fuzzer)
endif()

if(MINGW)
  # Self-contained binaries: no dependency on the toolchain's runtime DLLs.
  foreach(t pendulum-cli pendulum-spectest pendulum-fuzz-run pendulum-ttcheck)
    target_link_options(${t} PRIVATE -static)
  endforeach()
endif()
if(EMSCRIPTEN)
  # The command-line tools run under Node with the real file system, so the
  # harnesses drive the WebAssembly build exactly as they drive the native
  # one (node build-wasm/pendulum.js run ...).
  # src/wasi/noderawfs.cpp tells the WASI layer when that file system is a
  # Windows one, so that Windows' path rules apply to guest paths.
  foreach(t pendulum-cli pendulum-spectest pendulum-fuzz-run pendulum-ttcheck)
    target_link_options(${t} PRIVATE -sNODERAWFS=1 -sEXIT_RUNTIME=1 -sENVIRONMENT=node)
    target_sources(${t} PRIVATE src/wasi/noderawfs.cpp)
  endforeach()
  add_subdirectory(web)
endif()

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
