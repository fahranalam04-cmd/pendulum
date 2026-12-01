#include <cstring>

#include "test.h"

// Usage: pendulum-tests [substring]   runs the tests whose name contains it.
int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : "";
  int ran = 0, failed_tests = 0;
  for (const test::Case& c : test::registry()) {
    if (!std::strstr(c.name, filter)) continue;
    const int before = test::failures();
    c.fn();
    ++ran;
    if (test::failures() != before) {
      ++failed_tests;
      std::printf("FAIL %s\n", c.name);
    }
  }
  std::printf("%d tests, %d checks, %d failed tests\n", ran, test::checks(), failed_tests);
  return failed_tests == 0 && ran > 0 ? 0 : 1;
}
