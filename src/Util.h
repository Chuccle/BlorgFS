#pragma once

inline
__drv_allocatesMem(Mem)
_When_((PoolType& PagedPool) != 0, _IRQL_requires_max_(APC_LEVEL))
_When_((PoolType& PagedPool) == 0, _IRQL_requires_max_(DISPATCH_LEVEL))
_When_((PoolType& NonPagedPoolMustSucceed) != 0,
    __drv_reportError("Must succeed pool allocations are forbidden. "
        "Allocation failures cause a system crash"))
    _When_((PoolType& (NonPagedPoolMustSucceed |
        POOL_RAISE_IF_ALLOCATION_FAILURE)) == 0,
        _Post_maybenull_ _Must_inspect_result_)
    _When_((PoolType& (NonPagedPoolMustSucceed |
        POOL_RAISE_IF_ALLOCATION_FAILURE)) != 0,
        _Post_notnull_)
    _Post_writable_byte_size_(NumberOfBytes)
    PVOID
    NTAPI
    BlorgReallocateBufferUninitialized(
        _In_ PVOID OldBuffer,
        _In_ SIZE_T OldNumberOfBytes,
        _In_ __drv_strictTypeMatch(__drv_typeExpr) POOL_TYPE PoolType,
        _In_ SIZE_T NumberOfBytes,
        _In_ ULONG Tag
    )
{
    PVOID newBuffer = ExAllocatePoolUninitialized(PoolType, NumberOfBytes, Tag);

    if (!newBuffer)
    {
        return OldBuffer;
    }

    RtlCopyMemory(newBuffer, OldBuffer, OldNumberOfBytes);

    ExFreePool(OldBuffer);

    return newBuffer;
}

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

inline VOID BlorgCompleteRequest(
    _In_opt_ PIRP Irp,
    NTSTATUS Status,
    CCHAR PriorityBoost
)
{
    if (Irp)
    {
        if (NT_ERROR(Status) &&
            FlagOn(Irp->Flags, IRP_INPUT_OPERATION))
        {
            Irp->IoStatus.Information = 0;
        }

        Irp->IoStatus.Status = Status;

        IoCompleteRequest(Irp, PriorityBoost);
    }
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
