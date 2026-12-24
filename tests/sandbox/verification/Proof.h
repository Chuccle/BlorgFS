#pragma once

// Run again with this defined, every REACHED must fail: one that passes was
// proved of nothing.
#ifdef BLORGFS_PROOF_REACHABILITY_PROBE
#define REACHED(What) __CPROVER_assert(0, "reached: " What)
#else
#define REACHED(What)
#endif
