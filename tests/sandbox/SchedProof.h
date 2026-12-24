#pragma once

#include <gtest/gtest.h>

extern "C" {
#include "KernelModel.h"
#include "Scheduler.h"
}

//
// Whether the teardown under proof has returned. One plain variable, so that
// race detection covers it. Marking it also has the model report any thread
// that takes a spin lock afterwards: a loop the teardown should have waited
// for touches nothing else on its way out.
//
struct Gone
{
    long Marked;
    long UsedAfter;

    // For a teardown that a caller may still be refused by.
    void MarkReturned()
    {
        KmSchedNoteAccess(&Marked, 1);
        Marked = 1;
    }

    void Mark()
    {
        MarkReturned();
        KmRetireLocks();
    }

    void Use()
    {
        KmSchedNoteAccess(&Marked, 0);
        UsedAfter += Marked;
    }
};

//
// Explores as every new proof should: a step for every interlocked and
// unlocked access as well as every lock and wait, weak memory, the reduction
// and race detection. It must exhaust, with no deadlock and no race. ASSERT
// on the deadlock, as an abandoned replay leaves state behind it.
//
// LocksOnly drops the steps for single accesses. It is for a proof that is
// past exhausting with them, of a protocol whose every access is under one
// lock.
//
inline void Prove(KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context, bool LocksOnly = false)
{
    const int cap = 2000000;

    KmSchedSetAtomicYields(LocksOnly ? 0 : 1);
    KmSchedSetWeakMemory(1);
    KmSchedSetReduction(1);
    KmSchedSetRaceDetection(1);

    const KM_SCHED_RESULT result = KmExploreInterleavings(Setup, Teardown, Context, cap);
    const long races = KmSchedRaceCount();

    KmSchedSetRaceDetection(0);
    KmSchedSetReduction(0);
    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);

    ASSERT_EQ(0, result.Deadlocks);
    EXPECT_EQ(0, result.Truncated) << "a schedule hit the depth cap";
    EXPECT_LT(result.Schedules, cap) << "hit the schedule cap -- sampled, not exhausted";
    EXPECT_EQ(0, races);

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}
