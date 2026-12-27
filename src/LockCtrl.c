#include "Driver.h"

// Exclusive, or two answers could reach IsFastIoPossible in the wrong order.
// The package owns the IRP from FsRtlProcessFileLock on.
NTSTATUS BlorgVolumeLockControl(PIRP Irp, PIO_STACK_LOCATION IrpSp, PBOOLEAN TakenOver)
{
    PFCB fcb = IrpSp->FileObject->FsContext;

    if (!fcb || BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(fcb))
    {
        return STATUS_INVALID_PARAMETER;
    }

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, TRUE);

    NTSTATUS result = FsRtlCheckOplock(&fcb->Header.Oplock, Irp, NULL, BlorgOplockComplete, BlorgOplockPrePostIrp);

    *TakenOver = (STATUS_PENDING == result);

    if (STATUS_SUCCESS == result)
    {
        result = FsRtlProcessFileLock(&fcb->FileLock, Irp, NULL);
        *TakenOver = TRUE;

        BlorgUpdateFastIoPossible(C_CAST(PCOMMON_CONTEXT, fcb));
    }

    ExReleaseResourceLite(fcb->Header.Resource);

    return result;
}

NTSTATUS BlorgLockControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;
    BOOLEAN takenOver = FALSE;

    FsRtlEnterFileSystem();

    if (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject))
    {
        BlorgSetupIrpContext(Irp, TRUE);
        result = BlorgVolumeLockControl(Irp, IoGetCurrentIrpStackLocation(Irp), &takenOver);
    }

    FsRtlExitFileSystem();

    return takenOver ? result : BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}
