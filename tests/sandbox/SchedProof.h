#pragma once

#include <gtest/gtest.h>

extern "C" {
#include "KernelModel.h"
#include "Scheduler.h"
}

//
// Whether the teardown under proof has returned. One plain variable, so that
// race detection covers it.
//
struct Gone
{
    long Marked;
    long UsedAfter;

    void Mark()
    {
        KmSchedNoteAccess(&Marked, 1);
        Marked = 1;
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
inline void Prove(KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context)
{
    const int cap = 1000000;

    KmSchedSetAtomicYields(1);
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
