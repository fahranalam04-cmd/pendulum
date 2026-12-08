add_executable(pendulum-tests
  main.cpp
  test_leb.cpp
  test_numeric.cpp
  test_simd.cpp
  test_module.cpp
  test_interp.cpp
  test_fast.cpp
  test_session.cpp
  test_linker.cpp
  test_exceptions.cpp
  test_limits.cpp
  test_wasi.cpp
  test_harness.cpp
  test_hostile.cpp
  ${PROJECT_SOURCE_DIR}/tools/spectest/json.cpp
  ${PROJECT_SOURCE_DIR}/tools/spectest/compare.cpp
)
target_include_directories(pendulum-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/tools/spectest)
target_link_libraries(pendulum-tests PRIVATE pendulum)
if(MINGW)
  target_link_options(pendulum-tests PRIVATE -static)
endif()
if(EMSCRIPTEN)
  target_link_options(pendulum-tests PRIVATE -sNODERAWFS=1 -sEXIT_RUNTIME=1 -sENVIRONMENT=node)
  target_sources(pendulum-tests PRIVATE ${PROJECT_SOURCE_DIR}/src/wasi/noderawfs.cpp)
endif()
if(PENDULUM_PLANTED_BUGS)
  target_sources(pendulum-tests PRIVATE test_planted.cpp)
endif()
add_test(NAME unit COMMAND pendulum-tests)

# Scripted debugger sessions (docs/DESIGN.md section 9.4): a command file
# and the transcript it must produce, on both engines. The program is
# tests/debugger/demo.wasm, built from demo.c.
file(GLOB PENDULUM_DEBUGGER_SCRIPTS ${CMAKE_CURRENT_SOURCE_DIR}/debugger/*.script)
foreach(script ${PENDULUM_DEBUGGER_SCRIPTS})
  get_filename_component(name ${script} NAME_WE)
  foreach(engine reference fast)
    add_test(NAME debugger-${name}-${engine}
             COMMAND ${CMAKE_COMMAND} "-DRUNNER=${CMAKE_CROSSCOMPILING_EMULATOR}" -DPENDULUM=$<TARGET_FILE:pendulum-cli> -DENGINE=${engine}
                     -DPROGRAM=${CMAKE_CURRENT_SOURCE_DIR}/debugger/demo.wasm -DSCRIPT=${script}
                     -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/debugger/${name}.expected
                     -DACTUAL=${CMAKE_CURRENT_BINARY_DIR}/debugger-${name}-${engine}.actual
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/debugger/run.cmake)
  endforeach()
endforeach()

# The portability check: every source and test through a second compiler,
# once more with Linux's integer types (scripts/clang_syntax_check.sh). It
# needs the Clang of a wasi-sdk, so it is a test only where one is known:
# -DPENDULUM_WASI_SDK=<dir>, or WASI_SDK_PATH in the environment at configure
# time. On the Windows development machine this is what stands in for the
# Linux compilers between CI runs.
set(PENDULUM_WASI_SDK "$ENV{WASI_SDK_PATH}" CACHE PATH "wasi-sdk directory, for the portability check")
if(PENDULUM_WASI_SDK)
  find_program(PENDULUM_BASH bash)
  find_program(PENDULUM_WASI_CLANG clang++ PATHS "${PENDULUM_WASI_SDK}/bin" NO_DEFAULT_PATH)
  if(PENDULUM_BASH AND PENDULUM_WASI_CLANG)
    add_test(NAME portability
             COMMAND ${PENDULUM_BASH} ${PROJECT_SOURCE_DIR}/scripts/clang_syntax_check.sh ${PENDULUM_WASI_CLANG})
    set_tests_properties(portability PROPERTIES TIMEOUT 1800)
  endif()
endif()

# No machine-specific paths, host names or e-mail addresses in tracked files
# (scripts/public_paths.py; it checks that it can see a planted one first).
find_package(Python3 COMPONENTS Interpreter QUIET)
find_program(PENDULUM_GIT git)
# --fuel with and without a session (--record, --replay, --hashes): the same
# stop, the same state, the same report.
if(Python3_Interpreter_FOUND AND NOT EMSCRIPTEN)
  add_test(NAME cli-fuel COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/cli/fuel.py
           $<TARGET_FILE:pendulum-cli> ${CMAKE_CURRENT_SOURCE_DIR}/debugger/demo.wasm)
endif()
if(Python3_Interpreter_FOUND AND PENDULUM_GIT)
  add_test(NAME public-paths COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/public_paths.py --check
           WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
endif()
# Every number in RESUME_BULLETS.md is the value the cited report key holds
# (scripts/check_bullets.py), and the checker reports each planted error.
if(Python3_Interpreter_FOUND AND NOT EMSCRIPTEN)
  add_test(NAME resume-bullets COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check_bullets.py
           WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  add_test(NAME resume-bullets-self-test COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check_bullets.py
           --self-test WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
endif()
