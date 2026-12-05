// Deliberately wrong behaviour for negative controls.
//
// A correctness checker that has never failed proves nothing, so each checker
// in this repository is run against a build of the engine with a known bug
// switched on, and must report it. The bugs are compiled in only when
// PENDULUM_PLANTED_BUGS is defined and are off unless a test turns one on.
#pragma once

#include <cstdint>

namespace pendulum::planted {

#if defined(PENDULUM_PLANTED_BUGS)
// How often an execution could have told each planted bug apart from correct
// behaviour, whether or not the bug is switched on. A checker that never
// reaches these situations cannot find the bug, however many inputs it runs;
// the counters let that be measured instead of guessed.
struct Observability {
  std::uint64_t load16_s_executed = 0;
  std::uint64_t load16_s_top_bit_set = 0;    // the only case where the bug changes the result
  std::uint64_t min_executed = 0;
  std::uint64_t min_zeros_of_opposite_sign = 0;  // likewise
  std::uint64_t br_table_executed = 0;
  std::uint64_t br_table_index_out_of_range = 0;  // likewise (with at least two entries)
};
extern Observability observed;

// f32.min / f64.min return the first operand when the operands compare equal,
// so min(+0, -0) is +0 instead of -0.
extern bool min_ignores_zero_sign;
// i32.load16_s zero-extends instead of sign-extending.
extern bool load16_s_zero_extends;
// br_table with an out-of-range index takes the last listed label instead of
// the default label.
extern bool br_table_wrong_default;
// The next two exist only in the fast engine, so only a comparison of the
// fast engine with something else can find them.
// A fused "i32.lt_u; br_if" compares as signed. Wrong results.
extern bool fast_branch_signedness;
// A fused compare-and-branch counts one step instead of two. Right results,
// wrong step count: only the step-count comparison can see it.
extern bool fast_fused_branch_steps;
// The next two are bugs in time travel, for the reverse-execution property
// test (docs/DESIGN.md section 9.3).
// A write that crosses a 4 KiB page boundary marks only its first page
// dirty, so a checkpoint misses the second.
extern bool dirty_page_not_tracked;
// The memory a host function writes is left out of the input log, so a
// replay does not get what the program read.
extern bool host_writes_not_logged;
// When an old checkpoint is thinned out, the pages only it held are thrown
// away instead of being folded into its successor.
extern bool thinning_drops_pages;
#else
inline constexpr bool min_ignores_zero_sign = false;
inline constexpr bool load16_s_zero_extends = false;
inline constexpr bool br_table_wrong_default = false;
inline constexpr bool fast_branch_signedness = false;
inline constexpr bool fast_fused_branch_steps = false;
inline constexpr bool dirty_page_not_tracked = false;
inline constexpr bool host_writes_not_logged = false;
inline constexpr bool thinning_drops_pages = false;
#endif

// Switches a planted bug on by name. Returns false if the name is unknown or
// planted bugs are not compiled in.
bool enable(const char* name);

}  // namespace pendulum::planted
