// A minimal unit-test framework: TEST registers a function, CHECK records a
// failure and continues, REQUIRE records a failure and leaves the test.
#pragma once

#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace test {

struct Case {
  const char* name;
  void (*fn)();
};

inline std::vector<Case>& registry() {
  static std::vector<Case> cases;
  return cases;
}

inline int& failures() {
  static int n = 0;
  return n;
}

inline int& checks() {
  static int n = 0;
  return n;
}

struct Registrar {
  Registrar(const char* name, void (*fn)()) { registry().push_back({name, fn}); }
};

inline void report(const char* file, int line, const std::string& what) {
  ++failures();
  std::printf("  FAILED %s:%d: %s\n", file, line, what.c_str());
}

template <class A, class B>
void check_eq(const A& a, const B& b, const char* ea, const char* eb, const char* file, int line) {
  ++checks();
  if (a == b) return;
  std::ostringstream os;
  os << ea << " == " << eb << "  (left: " << +a << ", right: " << +b << ")";
  report(file, line, os.str());
}

}  // namespace test

#define TEST(name)                                              \
  static void test_##name();                                    \
  static test::Registrar registrar_##name(#name, test_##name);  \
  static void test_##name()

// Variadic so that conditions may contain template argument lists.
#define CHECK(...)                                                       do {                                                                     ++test::checks();                                                      if (!(__VA_ARGS__)) test::report(__FILE__, __LINE__, #__VA_ARGS__);   } while (0)

#define CHECK_EQ(a, b) test::check_eq((a), (b), #a, #b, __FILE__, __LINE__)

#define REQUIRE(...)                                      do {                                                      ++test::checks();                                       if (!(__VA_ARGS__)) {                                     test::report(__FILE__, __LINE__, #__VA_ARGS__);         return;                                               }                                                     } while (0)
