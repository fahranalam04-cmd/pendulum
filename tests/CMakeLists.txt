add_executable(pendulum-tests
  main.cpp
  test_leb.cpp
  test_numeric.cpp
  test_simd.cpp
  test_module.cpp
  test_interp.cpp
  test_fast.cpp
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
if(PENDULUM_PLANTED_BUGS)
  target_sources(pendulum-tests PRIVATE test_planted.cpp)
endif()
add_test(NAME unit COMMAND pendulum-tests)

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
