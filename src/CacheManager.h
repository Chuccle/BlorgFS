#pragma once

_Requires_lock_held_(_Global_critical_region_)
BOOLEAN BlorgAcquireNodeForLazyWrite(
    PVOID Context,
    BOOLEAN Wait
);

_Requires_lock_held_(_Global_critical_region_)
VOID BlorgReleaseNodeFromLazyWrite(
    PVOID Context
);

_Requires_lock_held_(_Global_critical_region_)
BOOLEAN BlorgAcquireNodeForReadAhead(
    PVOID Context,
    BOOLEAN Wait
);

_Requires_lock_held_(_Global_critical_region_)
VOID BlorgReleaseNodeFromReadAhead(
    PVOID Context
);

VOID BlorgUpdateFastIoPossible(struct _COMMON_CONTEXT* Node);

_Function_class_(FAST_IO_CHECK_IF_POSSIBLE)
BOOLEAN
BlorgFastIoCheckIfPossible(
    PFILE_OBJECT FileObject,
    PLARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN Wait,
    ULONG LockKey,
    BOOLEAN CheckForReadOperation,
    PIO_STATUS_BLOCK IoStatus,
    PDEVICE_OBJECT DeviceObject
);
