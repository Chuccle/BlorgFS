#pragma once

#define IRP_CONTEXT_FLAG_WAIT                       0x00000002
#define IRP_CONTEXT_FLAG_RECURSIVE_CALL             0x00000010
#define IRP_CONTEXT_FLAG_IN_FSP                     0x00000200

#define IRP_CONTEXT_FLAG_NET_DONE                   0x00004000

// Taken at dispatch: the top-level IRP is overwritten after it.
#define IRP_CONTEXT_FLAG_SPECULATIVE_READ           0x00008000

#define IRP_CONTEXT_FLAG_FETCH_ADMITTED             0x00010000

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
