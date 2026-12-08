// Which path components are unsafe under Windows rules. Compiled on every
// platform: the Windows backend uses it, and so does the POSIX backend when
// it runs under Node on Windows (an Emscripten build with NODERAWFS, where
// Node hands POSIX-style paths to the Win32 API).
#include "wasi/hostfs.h"

namespace pendulum::hostfs {

bool windows_unsafe_component(const std::string& c) {
  if (c.empty()) return true;
  for (const char ch : c) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u < 0x20) return true;
    switch (ch) {
      case '/': case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|': return true;
      default: break;
    }
  }
  // Win32 silently strips trailing dots and spaces, so "name." would alias "name".
  if (c.back() == '.' || c.back() == ' ') return true;
  // Device names are reserved with or without an extension: NUL, nul.txt, COM1.log ...
  std::string stem = c.substr(0, c.find('.'));
  while (!stem.empty() && stem.back() == ' ') stem.pop_back();
  for (char& ch : stem) ch = static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
  static const char* const reserved[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
  for (const char* r : reserved)
    if (stem == r) return true;
  if (stem.size() == 4 && (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0) && stem[3] >= '0' &&
      stem[3] <= '9')
    return true;
  return false;
}

}  // namespace pendulum::hostfs
