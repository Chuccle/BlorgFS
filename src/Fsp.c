#include "Driver.h"

//
// Second passes. A create, read or directory query that cannot finish on
// the thread that brought it is run again from the top at PASSIVE_LEVEL,
// where it may wait for a lock.
//
// A server answer arrives at PASSIVE_LEVEL and its completion runs the pass
// itself (BlorgFspDispatch). A query that met a held resource, a read at
// raised IRQL and a request a broken oplock lets go are posted to the
// system's worker threads (BlorgFsdPostRequest). No pass waits for the
// network.
//

NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject);
NTSTATUS BlorgVolumeDirectoryControl(PIRP Irp, PIO_STACK_LOCATION IrpSp);
NTSTATUS BlorgFspRead(PIRP Irp, PIO_STACK_LOCATION IrpSp);

//
// Completes an IRP that pended, counting it first if it is a create: a
// create that pends is finished here or by CreateComplete, never by
// BlorgCreate, which counts only those finished in the FSD pass
// (BlorgCountCreate).
//
static VOID FspCompleteRequest(PIRP Irp, NTSTATUS Status, CCHAR PriorityBoost)
{
    if (IRP_MJ_CREATE == IoGetCurrentIrpStackLocation(Irp)->MajorFunction)
    {
        BlorgCountCreate(Status);
    }

    BlorgCompleteRequest(Irp, Status, PriorityBoost);
}

//
// Runs a pended IRP's next pass on this thread, and completes the IRP unless
// the pass pends it again. PASSIVE_LEVEL, holding no resource, with kernel
// APCs disabled by the caller. The IRP may be gone on return.
//
// A major function with no case here is completed with
// STATUS_INVALID_DEVICE_REQUEST rather than left pending; only these three
// are ever posted.
//
// The thread may be the requester's own, if its lookup completed before the
// call that issued it returned, so the thread's top-level IRP is put back.
//
VOID BlorgFspDispatch(PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PIRP outerIrp = IoGetTopLevelIrp();
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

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
        default:
        {
            break;
        }
    }

    if (STATUS_PENDING != result)
    {
        FspCompleteRequest(Irp, result, IO_DISK_INCREMENT);
    }

    IoSetTopLevelIrp(outerIrp);
}

//
// The work item FspPost queued, which the IRP carries in DriverContext[2]. A
// read stamps that slot only when it issues a fetch, and nothing else a
// posted request passes through uses it.
//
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

//
// Marks Irp pending, hands it to a system worker for its next pass and
// returns STATUS_PENDING. Without the memory for a work item it fails with
// the IRP untouched, for the caller to complete. <= DISPATCH_LEVEL.
//
// The work item holds a reference on the volume, so the driver cannot be
// unloaded under one.
//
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

//
// Locks the caller's buffer in the caller's context, for the requests that
// have one, since a worker runs in another process. Also the PrePostIrp
// shape the oplock package wants, hence the unused Context and the NULL Irp.
//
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

    if (IRP_MJ_READ == irpSp->MajorFunction && !FlagOn(irpSp->MinorFunction, IRP_MN_MDL))
    {
        return BlorgLockUserBuffer(Irp, IoWriteAccess, irpSp->Parameters.Read.Length);
    }

    if (IRP_MJ_DIRECTORY_CONTROL == irpSp->MajorFunction && IRP_MN_QUERY_DIRECTORY == irpSp->MinorFunction)
    {
        return BlorgLockUserBuffer(Irp, IoWriteAccess, irpSp->Parameters.QueryDirectory.Length);
    }

    return STATUS_SUCCESS;
}

//
//  PostIrpRoutine handed to FsRtlCheckOplock / FsRtlOplockFsctrl. The
//  oplock package calls this, then parks the IRP in its own queue -- making
//  it eligible for asynchronous completion by a break acknowledgement on
//  another CPU -- before it returns STATUS_PENDING. Marking after
//  FsRtlCheckOplock returns would race that completion, so it is marked
//  here, before the package parks it.
//
//  Unlike BlorgFsdPostRequest, a buffer-lock failure cannot be turned into a
//  fail-fast here: by the time the package invokes this routine it has
//  already committed to parking the IRP and returning STATUS_PENDING, so
//  there is no return path to abort on. The lock status is therefore
//  discarded; if the lock failed, MdlAddress stays NULL and the worker-side
//  handler falls back to its SEH-guarded user-buffer path, which faults
//  safely rather than corrupting memory when run in the wrong context.
//
VOID BlorgOplockPrePostIrp(PVOID Context, PIRP Irp)
{
    BlorgPrePostIrp(Context, Irp);

    if (Irp)
    {
        IoMarkIrpPending(Irp);
    }
}

//
// Posts Irp for another pass on a system worker, locking its user buffer
// first (BlorgPrePostIrp), and returns STATUS_PENDING. On any other status
// it was not posted, and the caller completes it with that status.
//
NTSTATUS BlorgFsdPostRequest(PIRP Irp)
{
    const NTSTATUS lockStatus = BlorgPrePostIrp(NULL, Irp);

    return NT_SUCCESS(lockStatus) ? FspPost(Irp) : lockStatus;
}

//
// Called by the oplock package when a break lets go of the IRP it parked.
// Posts it for another pass, since this may be the thread of whoever
// acknowledged the break, or completes it with the reason the break failed.
//
// Freeing a node also completes what its oplock still parks through here.
// By then global.VolumeDeviceObject is NULL
// (DriverDeleteFileSystemDeviceObject) and there is no volume to run a pass
// against, so the IRP is completed.
//
VOID BlorgOplockComplete(PVOID Context, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Context);

    NTSTATUS result = Irp->IoStatus.Status;

    if (NT_SUCCESS(result))
    {
        result = (STATUS_SUCCESS == result && global.VolumeDeviceObject) ? FspPost(Irp) : STATUS_DEVICE_REMOVED;
    }

    if (STATUS_PENDING != result)
    {
        FspCompleteRequest(Irp, result, IO_DISK_INCREMENT);
    }
}
