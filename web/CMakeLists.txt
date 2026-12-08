# The browser build (web/API.md): the engine as an ES module for a Web
# Worker or Node, with a virtual file system for WASI. scripts/build_web.sh
# configures this with Emscripten and copies the result to web/dist.
add_executable(pendulum-web
  src/pendulum_web.cpp
  ${PROJECT_SOURCE_DIR}/tools/spectest/json.cpp)
target_include_directories(pendulum-web PRIVATE ${PROJECT_SOURCE_DIR}/tools/spectest)
target_link_libraries(pendulum-web PRIVATE pendulum)
set_target_properties(pendulum-web PROPERTIES SUFFIX ".mjs")
target_link_options(pendulum-web PRIVATE
  -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createPendulum
  -sENVIRONMENT=web,worker,node
  -sFORCE_FILESYSTEM=1
  -sEXIT_RUNTIME=0
  -sEXPORTED_FUNCTIONS=_malloc,_free
  -sEXPORTED_RUNTIME_METHODS=FS,HEAPU8,UTF8ToString,stringToUTF8,lengthBytesUTF8)
