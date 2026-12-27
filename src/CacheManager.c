#include "Driver.h"

_Requires_lock_held_(_Global_critical_region_)
BOOLEAN BlorgAcquireNodeForLazyWrite(PVOID Context, BOOLEAN Wait)
{
    if (!ExAcquireResourceSharedLite(C_CAST(PFCB, Context)->Header.PagingIoResource, Wait))
    {
        return FALSE;
    }

    NT_ASSERT(BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(Context));
    NT_ASSERT(NULL != PsGetCurrentThread());
    NT_ASSERT(NULL == C_CAST(PFCB, Context)->LazyWriteThread);

    C_CAST(PFCB, Context)->LazyWriteThread = PsGetCurrentThread();

    InterlockedCompareExchangePointer(&global.LazyWriteThread, PsGetCurrentThread(), NULL);

    NT_ASSERT(NULL == IoGetTopLevelIrp());

    IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP));

    return TRUE;
}

_Requires_lock_held_(_Global_critical_region_)
VOID BlorgReleaseNodeFromLazyWrite(PVOID Context)
{
    NT_ASSERT(BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(Context));
    NT_ASSERT(NULL != PsGetCurrentThread());
    NT_ASSERT(PsGetCurrentThread() == C_CAST(PFCB, Context)->LazyWriteThread);

    C_CAST(PFCB, Context)->LazyWriteThread = NULL;

    ExReleaseResourceLite(C_CAST(PFCB, Context)->Header.PagingIoResource);

    NT_ASSERT(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP) == IoGetTopLevelIrp());

    IoSetTopLevelIrp(NULL);
}

// The main resource, not the paging one, so read-ahead synchronises with
// purges.
_Requires_lock_held_(_Global_critical_region_)
BOOLEAN BlorgAcquireNodeForReadAhead(PVOID Context, BOOLEAN Wait)
{
    if (!ExAcquireResourceSharedLite(C_CAST(PFCB, Context)->Header.Resource,
        Wait))
    {
        return FALSE;
    }

    NT_ASSERT(NULL == IoGetTopLevelIrp());

    IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP));

    return TRUE;
}

_Requires_lock_held_(_Global_critical_region_)
VOID BlorgReleaseNodeFromReadAhead(PVOID Context)
{
    NT_ASSERT(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP) == IoGetTopLevelIrp());

    IoSetTopLevelIrp(NULL);

    ExReleaseResourceLite(C_CAST(PFCB, Context)->Header.Resource);
}

_Function_class_(FAST_IO_CHECK_IF_POSSIBLE)
BOOLEAN BlorgFastIoCheckIfPossible(
    PFILE_OBJECT FileObject,
    PLARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN Wait,
    ULONG LockKey,
    BOOLEAN CheckForReadOperation,
    PIO_STATUS_BLOCK IoStatus,
    PDEVICE_OBJECT DeviceObject
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(IoStatus);
    UNREFERENCED_PARAMETER(Wait);

    if (BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(FileObject->FsContext))
    {
        return FALSE;
    }

    PFCB fcb = FileObject->FsContext;

    LARGE_INTEGER largeLength =
    {
        .QuadPart = Length
    };

    if (CheckForReadOperation &&
        FsRtlFastCheckLockForRead(&fcb->FileLock,
            FileOffset,
            &largeLength,
            LockKey,
            FileObject,
            PsGetCurrentProcess()))
    {
        return TRUE;
    }

    return FALSE;
}
