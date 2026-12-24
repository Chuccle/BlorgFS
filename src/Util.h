#pragma once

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

inline VOID BlorgSetIrpContextFlag(PIRP Irp, ULONG_PTR Flag)
{
    ULONG_PTR flags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    SetFlag(flags, Flag);
    Irp->Tail.Overlay.DriverContext[0] = C_CAST(PVOID, flags);
}

inline VOID BlorgClearIrpContextFlag(PIRP Irp, ULONG_PTR Flag)
{
    ULONG_PTR flags = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    ClearFlag(flags, Flag);
    Irp->Tail.Overlay.DriverContext[0] = C_CAST(PVOID, flags);
}

inline NTSTATUS BlorgAppendReplyName(PVOID Reply, ULONG ReplyBytes, ULONG NameOffset, const WCHAR* Name, ULONG NameBytes, PULONG_PTR BytesWritten)
{
    const ULONG available = ReplyBytes - NameOffset;
    const ULONG copied = (available < NameBytes) ? available : NameBytes;

    RtlCopyMemory(C_CAST(PUCHAR, Reply) + NameOffset, Name, copied);
    *BytesWritten = C_CAST(ULONG_PTR, NameOffset) + copied;

    return (copied < NameBytes) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

// Zeroed on error: the I/O manager would copy that many bytes.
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

inline BOOLEAN BlorgIsIrpMarkedPending(PIRP Irp)
{
    return BooleanFlagOn(IoGetCurrentIrpStackLocation(Irp)->Control, SL_PENDING_RETURNED);
}

// An IRP marked pending must be answered STATUS_PENDING.
inline NTSTATUS BlorgCompleteDispatched(PIRP Irp, NTSTATUS Status, CCHAR PriorityBoost)
{
    const BOOLEAN pended = BlorgIsIrpMarkedPending(Irp);

    BlorgCompleteRequest(Irp, Status, PriorityBoost);

    return pended ? STATUS_PENDING : Status;
}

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
