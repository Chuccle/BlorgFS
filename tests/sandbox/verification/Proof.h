#pragma once

//
// Vacuity guard. Invoke-BlorgProofs.ps1 runs every harness a second time
// with this defined and requires each REACHED to FAIL: an assert(0) that
// passes marks code nothing reaches, and every property "proved" there was
// proved of nothing. A truncated loop or an over-strong assumption
// produces exactly that, silently. Every branch that asserts has one.
//
#ifdef BLORGFS_PROOF_REACHABILITY_PROBE
#define REACHED(What) __CPROVER_assert(0, "reached: " What)
#else
#define REACHED(What)
#endif
