#pragma once

#include <gtest/gtest.h>

extern "C" {
#include "KernelModel.h"
#include "plait/plait.h"
}

struct Gone
{
    long Marked;
    long UsedAfter;

    void MarkReturned()
    {
        PlaitNoteAccess(&Marked, 1);
        Marked = 1;
    }

    void Mark()
    {
        MarkReturned();
        KmRetireLocks();
    }

    void Use()
    {
        PlaitNoteAccess(&Marked, 0);
        UsedAfter += Marked;
    }
};

inline void Prove(PLAIT_BODY Setup, PLAIT_BODY Teardown, void* Context)
{
    const int cap = 2000000;

    const PLAIT_RESULT result = PlaitProve(Setup, Teardown, Context, cap);

    ASSERT_EQ(0, result.Deadlocks);
    EXPECT_EQ(0, result.Truncated) << "a schedule hit the depth cap";
    EXPECT_LT(result.Schedules, cap) << "hit the schedule cap -- sampled, not exhausted";
    EXPECT_EQ(0, result.Races);
    EXPECT_TRUE(result.Proved);

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}
