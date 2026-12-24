#pragma once

//
//  IRP context flags, and running a request's later passes at PASSIVE_LEVEL
//  (Fsp.c).
//

#define IRP_CONTEXT_FLAG_WAIT                       0x00000002
#define IRP_CONTEXT_FLAG_RECURSIVE_CALL             0x00000010
#define IRP_CONTEXT_FLAG_IN_FSP                     0x00000200

//
//  Set by the completion of a lookup the IRP waited for, just before it runs
//  the IRP's next pass, so that pass uses the answer rather than asking again.
//
#define IRP_CONTEXT_FLAG_NET_DONE                   0x00004000

//
//  This paging read is Cc's read-ahead rather than a demand fault: nobody
//  is blocked on it. Set in BlorgRead from the top-level IRP, which the
//  cache-manager callbacks stamp with FSRTL_CACHE_TOP_LEVEL_IRP before Cc
//  enters the file system (CacheManager.c) -- the same signal FastFat uses
//  to tell recursion from a genuine top-level request.
//
//  It has to be captured at dispatch and carried, not re-derived later:
//  BlorgIsIrpTopLevel overwrites the top-level IRP a few lines further on,
//  and a posted request re-enters on a worker whose top-level is the IRP
//  itself or FSRTL_FSP_TOP_LEVEL_IRP, by which point the distinction is gone.
//
//  The distinction matters because the two are not the same request. A
//  demand read has an application waiting inside CcCopyRead and its
//  latency is what a viewer feels; a read-ahead is speculative and its
//  latency costs nothing unless it delays a demand read behind it.
//
#define IRP_CONTEXT_FLAG_SPECULATIVE_READ           0x00008000

//
//  This read's fetch is counted in the bytes in flight on the link
//  (Read.c, ReadFair). Set when the fetch is admitted and cleared by
//  whichever of ReadComplete or a failed issue settles it, so each
//  admitted fetch is uncounted exactly once.
//
#define IRP_CONTEXT_FLAG_FETCH_ADMITTED             0x00010000

//
// Initializes the WAIT and RECURSIVE_CALL flags in an IRP's driver-context
// flags word from a clean (zeroed) state.
//
inline VOID BlorgSetupIrpContext(PIRP Irp, BOOLEAN Wait)
{
    ULONG_PTR flags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);

    NT_ASSERT(0 == flags);

    if (Wait)
    {
        SetFlag(flags, IRP_CONTEXT_FLAG_WAIT);
    }

    if (IoGetTopLevelIrp() != Irp)
    {
        SetFlag(flags, IRP_CONTEXT_FLAG_RECURSIVE_CALL);
    }

    Irp->Tail.Overlay.DriverContext[0] = C_CAST(PVOID, flags);
}

NTSTATUS BlorgFsdPostRequest(PIRP Irp);

VOID BlorgFspDispatch(PIRP Irp);

NTSTATUS BlorgPrePostIrp(PVOID Context, PIRP Irp);

VOID BlorgOplockPrePostIrp(PVOID Context, PIRP Irp);

VOID BlorgOplockComplete(PVOID Context, PIRP Irp);
