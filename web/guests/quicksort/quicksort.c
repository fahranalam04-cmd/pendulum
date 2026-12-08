// Quicksort, written to be watched: 32 numbers sorted in place by the
// textbook recursive algorithm (Lomuto partition), printing each partition.
// The page draws `values` from memory as bars, so every swap is visible and
// every bar can be asked "who wrote this?"; the recursion shows on the call
// stack. No input, no clock: every run takes exactly the same steps.
#include <stdio.h>

#define N 32

int values[N] = {
  23, 7, 30, 12, 3, 27, 18, 1, 29, 9, 15, 21, 5, 32, 11, 25,
  2, 19, 14, 28, 8, 31, 17, 4, 24, 10, 20, 6, 26, 13, 22, 16,
};
int swaps;
int depth, deepest;

__attribute__((noinline)) static void swap(int i, int j) {
  const int t = values[i];
  values[i] = values[j];
  values[j] = t;
  ++swaps;
}

// Puts values[hi] where it belongs; smaller values end up on its left.
__attribute__((noinline)) static int partition(int lo, int hi) {
  const int pivot = values[hi];
  int store = lo;
  for (int i = lo; i < hi; ++i)
    if (values[i] < pivot) swap(i, store++);
  swap(store, hi);
  return store;
}

__attribute__((noinline)) static void show(int lo, int hi, int at) {
  printf("%*s[%2d..%2d] pivot %2d ->", depth * 2, "", lo, hi, values[at]);
  for (int i = lo; i <= hi; ++i) printf(" %d", values[i]);
  printf("\n");
}

__attribute__((noinline)) static void quicksort(int lo, int hi) {
  if (lo >= hi) return;
  ++depth;
  if (depth > deepest) deepest = depth;
  const int p = partition(lo, hi);
  show(lo, hi, p);
  quicksort(lo, p - 1);
  quicksort(p + 1, hi);
  --depth;
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);  // a write per line, so the output timeline follows the sort
  printf("sorting %d numbers\n", N);
  quicksort(0, N - 1);
  printf("sorted with %d swaps, recursion %d deep:", swaps, deepest);
  for (int i = 0; i < N; ++i) printf(" %d", values[i]);
  printf("\n");
  return 0;
}
