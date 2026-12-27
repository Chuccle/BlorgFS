#include "Driver.h"

NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject);
NTSTATUS BlorgVolumeDirectoryControl(PIRP Irp, PIO_STACK_LOCATION IrpSp);
NTSTATUS BlorgVolumeLockControl(PIRP Irp, PIO_STACK_LOCATION IrpSp, PBOOLEAN TakenOver);
NTSTATUS BlorgFspRead(PIRP Irp, PIO_STACK_LOCATION IrpSp);

static VOID FspCompleteRequest(PIRP Irp, NTSTATUS Status, CCHAR PriorityBoost)
{
    if (IRP_MJ_CREATE == IoGetCurrentIrpStackLocation(Irp)->MajorFunction)
    {
        BlorgCountCreate(Status);
    }

    BlorgCompleteRequest(Irp, Status, PriorityBoost);
}

VOID BlorgFspDispatch(PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PIRP outerIrp = IoGetTopLevelIrp();
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;
    BOOLEAN takenOver = FALSE;

    BLORGFS_PRINT("BlorgFspDispatch: Irp = %p\n", Irp);

    NT_ASSERT(KeAreApcsDisabled());
    NT_ASSERT(BlorgIsIrpMarkedPending(Irp));

    BlorgSetIrpContextFlag(Irp, IRP_CONTEXT_FLAG_WAIT | IRP_CONTEXT_FLAG_IN_FSP);

    if (FlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_RECURSIVE_CALL))
    {
        IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_FSP_TOP_LEVEL_IRP));
    }
    else
    {
        IoSetTopLevelIrp(Irp);
    }

    switch (irpSp->MajorFunction)
    {
        case IRP_MJ_CREATE:
        {
            result = BlorgVolumeCreate(Irp, irpSp, irpSp->DeviceObject);
            break;
        }
        case IRP_MJ_READ:
        {
            result = BlorgFspRead(Irp, irpSp);
            break;
        }
        case IRP_MJ_DIRECTORY_CONTROL:
        {
            result = BlorgVolumeDirectoryControl(Irp, irpSp);
            break;
        }
        case IRP_MJ_LOCK_CONTROL:
        {
            result = BlorgVolumeLockControl(Irp, irpSp, &takenOver);
            break;
        }
        default:
        {
            break;
        }
    }

    if (STATUS_PENDING != result && !takenOver)
    {
        FspCompleteRequest(Irp, result, IO_DISK_INCREMENT);
    }

    IoSetTopLevelIrp(outerIrp);
}

static VOID FspWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIRP irp = Context;

    IoFreeWorkItem(C_CAST(PIO_WORKITEM, irp->Tail.Overlay.DriverContext[2]));
    irp->Tail.Overlay.DriverContext[2] = NULL;

    FsRtlEnterFileSystem();
    BlorgFspDispatch(irp);
    FsRtlExitFileSystem();
}

static NTSTATUS FspPost(PIRP Irp)
{
    PIO_WORKITEM workItem = IoAllocateWorkItem(IoGetCurrentIrpStackLocation(Irp)->DeviceObject);

    if (!workItem)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    BLORGFS_STAT_INC(FspPosts);

    Irp->Tail.Overlay.DriverContext[2] = workItem;
    IoMarkIrpPending(Irp);
    IoQueueWorkItem(workItem, FspWorker, DelayedWorkQueue, Irp);

    return STATUS_PENDING;
}

NTSTATUS BlorgPrePostIrp(
    PVOID Context,
    PIRP Irp
)
{
    UNREFERENCED_PARAMETER(Context);

    if (!Irp)
    {
        return STATUS_SUCCESS;
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);

    if (IRP_MJ_READ == irpSp->MajorFunction)
    {
        return BlorgLockUserBuffer(Irp, IoWriteAccess, irpSp->Parameters.Read.Length);
    }

    if (IRP_MJ_DIRECTORY_CONTROL == irpSp->MajorFunction && IRP_MN_QUERY_DIRECTORY == irpSp->MinorFunction)
    {
        return BlorgLockUserBuffer(Irp, IoWriteAccess, irpSp->Parameters.QueryDirectory.Length);
    }

    return STATUS_SUCCESS;
}

// Marked here: the package can complete the IRP before FsRtlCheckOplock
// returns.
VOID BlorgOplockPrePostIrp(PVOID Context, PIRP Irp)
{
    BlorgPrePostIrp(Context, Irp);

    if (Irp)
    {
        IoMarkIrpPending(Irp);
    }
}

NTSTATUS BlorgFsdPostRequest(PIRP Irp)
{
    const NTSTATUS lockStatus = BlorgPrePostIrp(NULL, Irp);

    return NT_SUCCESS(lockStatus) ? FspPost(Irp) : lockStatus;
}

// BlorgOplockPrePostIrp cannot fail, so a read whose buffer it could not lock
// ends here: a worker has no way to the caller's address.
VOID BlorgOplockComplete(PVOID Context, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Context);

    const PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = Irp->IoStatus.Status;

    if (NT_SUCCESS(result) && IRP_MJ_READ == irpSp->MajorFunction &&
        0 != irpSp->Parameters.Read.Length && !Irp->MdlAddress)
    {
        result = STATUS_INVALID_USER_BUFFER;
    }

    if (NT_SUCCESS(result))
    {
        result = (STATUS_SUCCESS == result && global.VolumeDeviceObject) ? FspPost(Irp) : STATUS_DEVICE_REMOVED;
    }

    if (STATUS_PENDING != result)
    {
        FspCompleteRequest(Irp, result, IO_DISK_INCREMENT);
    }
}
