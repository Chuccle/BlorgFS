#pragma once

extern "C" {
#include "Driver.h"
#include "Scheduler.h"
}

// Unlocked in the driver on purpose: a lost update costs a wrong read-ahead
// guess.
inline void AllowUnlockedReadState(PFCB Fcb)
{
    KmSchedAllowRaces(&Fcb->Streams, offsetof(FCB, UncleanCount) - offsetof(FCB, Streams), 1);
    KmSchedAllowRaces(&Fcb->Header.IsFastIoPossible, sizeof(Fcb->Header.IsFastIoPossible), 0);
}

inline void AllowUnlockedReadState(PCCB Ccb)
{
    KmSchedAllowRaces(&Ccb->ReadAheadGranularity,
        offsetof(CCB, CacheMapLock) - offsetof(CCB, ReadAheadGranularity), 1);
}

inline void AllowUnlockedReadState(PFILE_OBJECT FileObject)
{
    KmSchedAllowRaces(&FileObject->Flags, sizeof(FileObject->Flags), 1);
}
