add_executable(pendulum-tests
  main.cpp
  test_leb.cpp
)
target_include_directories(pendulum-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/tools/spectest)
target_link_libraries(pendulum-tests PRIVATE pendulum)
if(MINGW)
  target_link_options(pendulum-tests PRIVATE -static)
endif()
add_test(NAME unit COMMAND pendulum-tests)
