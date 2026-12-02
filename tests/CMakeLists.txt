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
