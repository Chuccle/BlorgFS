#pragma once

#include <gtest/gtest.h>

extern "C" {
#include "KernelModel.h"
#include "Scheduler.h"
}

struct Gone
{
    long Marked;
    long UsedAfter;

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
