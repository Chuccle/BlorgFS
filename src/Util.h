#pragma once

//
// Small shared helpers used across dispatch routines: IRP user-buffer
// locking, IRP context flag access,
// request completion, and top-level IRP tracking.
//

//
// Builds and probes/locks an MDL for the IRP's user buffer if one isn't
// already present, returning the outcome so callers can refuse to post a
// request whose buffer could not be locked (posting it would later have a
// worker thread dereference a raw user VA in the wrong process context).
// A zero-length buffer or an MDL that already exists is success with
// nothing to do; IoAllocateMdl failure is STATUS_INSUFFICIENT_RESOURCES;
// a probe fault propagates its exception code (e.g. STATUS_ACCESS_VIOLATION)
// after tearing the half-built MDL back down.
//
inline NTSTATUS BlorgLockUserBuffer(PIRP Irp, LOCK_OPERATION Operation, ULONG BufferLength)
{
    if (Irp->MdlAddress || 0 == BufferLength)
    {
        return STATUS_SUCCESS;
    }

    PMDL mdl = IoAllocateMdl(Irp->UserBuffer, BufferLength, FALSE, FALSE, Irp);

    if (!mdl)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try
    {
        MmProbeAndLockPages(mdl,
            Irp->RequestorMode,
            Operation);
    }
    __except(EXCEPTION_EXECUTE_HANDLER)
    {
        IoFreeMdl(mdl);
        Irp->MdlAddress = NULL;
        return GetExceptionCode();
    }

    return STATUS_SUCCESS;
}

//
// Irp->Tail.Overlay.DriverContext[0] carries the per-request context
// flags (IRP_CONTEXT_FLAG_*) as a raw PVOID -- setting one requires the
// same read-as-ULONG_PTR / SetFlag / write-back-as-PVOID dance at every
// call site (Create.c, DirCtrl.c), since DriverContext[0] can't be
// SetFlag'd directly (wrong type/width). Small enough to inline, shared
// so the cast dance exists in exactly one place.
//
inline VOID BlorgSetIrpContextFlag(PIRP Irp, ULONG_PTR Flag)
{
    ULONG_PTR flags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    SetFlag(flags, Flag);
    Irp->Tail.Overlay.DriverContext[0] = C_CAST(PVOID, flags);
}

//
// Counterpart to BlorgSetIrpContextFlag, for flags that must be single-shot
// across passes of the same IRP: a flag whose payload is consumed
// on one pass (e.g. IRP_CONTEXT_FLAG_NET_DONE and its DriverContext[1]
// answer, BlorgVolumeCreate) is cleared at consumption so a later pass
// of the IRP -- an oplock break posts it through BlorgOplockComplete --
// cannot act on the flag with the payload already gone.
//
inline VOID BlorgClearIrpContextFlag(PIRP Irp, ULONG_PTR Flag)
{
    ULONG_PTR flags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    ClearFlag(flags, Flag);
    Irp->Tail.Overlay.DriverContext[0] = C_CAST(PVOID, flags);
}

//
// Copies as much of a name as fits to the end of an information reply whose
// name starts at NameOffset. One that does not fit is truncated and answered
// with STATUS_BUFFER_OVERFLOW: the I/O manager copies back only BytesWritten
// bytes on that status, so the caller puts the whole length in the reply's
// own length field for the requester to size its retry with. The reply holds
// at least NameOffset bytes.
//
inline NTSTATUS BlorgAppendReplyName(PVOID Reply, ULONG ReplyBytes, ULONG NameOffset, const WCHAR* Name, ULONG NameBytes, PULONG_PTR BytesWritten)
{
    const ULONG available = ReplyBytes - NameOffset;
    const ULONG copied = (available < NameBytes) ? available : NameBytes;

    RtlCopyMemory(C_CAST(PUCHAR, Reply) + NameOffset, Name, copied);
    *BytesWritten = C_CAST(ULONG_PTR, NameOffset) + copied;

    return (copied < NameBytes) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

//
// Completes Irp with Status, the only way this driver completes a request
// it was sent. The IRP is gone on return. On an error status for an
// input operation Information is zeroed first, since IopCompleteRequest
// would otherwise copy that many bytes to the caller's buffer.
//
inline VOID BlorgCompleteRequest(
    PIRP Irp,
    NTSTATUS Status,
    CCHAR PriorityBoost
)
{
    NT_ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
    NT_ASSERT(STATUS_PENDING != Status);

    if (NT_ERROR(Status) &&
        FlagOn(Irp->Flags, IRP_INPUT_OPERATION))
    {
        Irp->IoStatus.Information = 0;
    }

    Irp->IoStatus.Status = Status;

    IoCompleteRequest(Irp, PriorityBoost);
}

//
// Whether Irp has been marked pending. It must be before anything that may
// complete it from another thread is started, and it is no longer this
// thread's to look at once that has been.
//
inline BOOLEAN BlorgIsIrpMarkedPending(PIRP Irp)
{
    return BooleanFlagOn(IoGetCurrentIrpStackLocation(Irp)->Control, SL_PENDING_RETURNED);
}

//
// Completes an IRP a dispatch routine still owns and gives what the routine
// must return. That is Status, unless the IRP was marked pending on the way
// to a step that then failed to start: the I/O manager has to be told
// STATUS_PENDING for every IRP so marked, or it finishes the request a
// second time.
//
inline NTSTATUS BlorgCompleteDispatched(PIRP Irp, NTSTATUS Status, CCHAR PriorityBoost)
{
    const BOOLEAN pended = BlorgIsIrpMarkedPending(Irp);

    BlorgCompleteRequest(Irp, Status, PriorityBoost);

    return pended ? STATUS_PENDING : Status;
}

//
// Makes Irp the top-level IRP if there is none and returns TRUE, which
// means no file system resources are held above this request and a
// verify or pop-up is safe; returns FALSE otherwise.
//
inline BOOLEAN BlorgIsIrpTopLevel(PIRP Irp)
{
    if (!IoGetTopLevelIrp())
    {
        IoSetTopLevelIrp(Irp);

        return TRUE;
    }
    else
    {
        return FALSE;
    }
}
