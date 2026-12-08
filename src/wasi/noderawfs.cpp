// Linked only into the Emscripten builds that run under Node with the real
// file system (NODERAWFS): the command-line tools and the unit tests. It
// tells the POSIX backend whether the file system behind Node is a Windows
// one, where Node interprets backslashes, drive letters, alternate data
// streams and device names (NUL, COM1) as Win32 does. The browser build
// (pendulum-web, Emscripten's in-memory file system) does not link it and
// gets the weak default in hostfs_posix.cpp: POSIX rules.
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>

EM_JS(int, pendulum_node_platform_is_windows, (), {
  return typeof process === 'object' && process.platform === 'win32' ? 1 : 0;
});

extern "C" int pendulum_host_paths_are_windows() { return pendulum_node_platform_is_windows(); }
#endif
