/* Lua's standard library refers to two C functions that wasi-libc does not
   provide. They are defined here to fail, which Lua reports as an ordinary
   error from io.tmpfile() and os.execute(). */
#include <stdio.h>

FILE *tmpfile(void) { return NULL; }

int system(const char *command) {
  (void)command;
  return -1;
}
