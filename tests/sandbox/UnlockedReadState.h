#pragma once

extern "C" {
#include "Driver.h"
#include "plait/plait.h"
}

// Unlocked in the driver on purpose: a lost update costs a wrong read-ahead
// guess.
inline void AllowUnlockedReadState(PFCB Fcb)
{
    PlaitAllowRaces(&Fcb->Streams, offsetof(FCB, UncleanCount) - offsetof(FCB, Streams), 1);
    PlaitAllowRaces(&Fcb->Header.IsFastIoPossible, sizeof(Fcb->Header.IsFastIoPossible), 0);
}

inline void AllowUnlockedReadState(PCCB Ccb)
{
    PlaitAllowRaces(&Ccb->ReadAheadGranularity,
        offsetof(CCB, CacheMapLock) - offsetof(CCB, ReadAheadGranularity), 1);
}
