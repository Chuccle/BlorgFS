#include "Driver.h"

//
// IRP_MJ_FILE_SYSTEM_CONTROL dispatch: user FSCTLs (oplock request/
// acknowledge, ported from fastfat's FatOplockRequest) and volume mount
// handling.
//

//
//  Handles every user FSCTL -- in practice the oplock request/acknowledge
//  family, adapted from fastfat's FatOplockRequest. A single switch on the
//  control code routes and validates in one pass: each oplock code states
//  the node types it is legal on (the legacy codes are file-only; a
//  directory takes its Read/Read-Handle oplock solely through the unified,
//  METHOD_BUFFERED FSCTL_REQUEST_OPLOCK), then falls through to the common
//  handoff. Returns STATUS_PENDING once the IRP has been handed to the
//  FsRtl oplock package (which then owns it -- held pending a break, or
//  already completed), telling BlorgFileSystemControl to leave the IRP
//  alone; validation failures return the error and let the dispatcher
//  complete the IRP with it.
//
//  The handoff takes only the node resource exclusive: the handle behind
//  this FSCTL keeps RefCount nonzero (so the node cannot be reaped), and
//  opens and cleanups move the FCB's UncleanCount under this same node
//  resource, so the count cannot change during the grant. OpenCount only
//  steers a grant -- FsRtl ignores it on an acknowledge: a shared (Read)
//  grant is denied by a conflicting byte-range lock (files only), while an
//  exclusive grant, which only a file can ask for, needs the sole open
//  handle, which UncleanCount counts as fastfat's does. RefCount would
//  not do: it drops at close, and Cc keeps a cleaned-up file object open
//  for its cache map long after the handle is gone.
//
//  Every oplock code tests the node for NULL before reading its type, and
//  that check is load-bearing rather than defensive. BlorgFileSystemControl
//  routes the FSDO down this same IRP_MN_USER_FS_REQUEST arm as the volume,
//  and a handle on the control device has no node behind it --
//  BlorgCreate reports FILE_OPENED and leaves FsContext NULL. The
//  oplock FSCTLs are all FILE_ANY_ACCESS, so reaching them needs only the
//  GENERIC_READ the FSDO's SDDL grants World (BLORGFS_FSDO_DEVICE_SDDL_STRING,
//  Driver.h); without the check, GET_NODE_TYPE dereferences NULL and any
//  local caller can bugcheck the machine with one FSCTL. They answer
//  STATUS_INVALID_DEVICE_REQUEST rather than STATUS_INVALID_PARAMETER: the
//  request is not malformed, it is aimed at a device that has no such
//  operation.
//
//  FSCTL_FILESYSTEM_GET_STATISTICS(_EX) is handled first and separately: it
//  is a volume-wide query with no node to validate, so it must not fall
//  through the FCB/DCB type checks the oplock codes need. Answering it in the
//  documented FILESYSTEM_STATISTICS shape (Statistics.h) lets a caller that
//  knows only the standard query read it. STATUS_BUFFER_OVERFLOW from the
//  fill is a success outcome for these FSCTLs, not an error -- callers are
//  expected to probe with a short buffer and resize -- so the status is
//  returned as-is alongside the byte count. FsRtlOplockFsctrl takes the IRP
//  over, which TakenOver reports: it holds it until a break, or has already
//  completed it, and the status it returns is the dispatch routine's answer.
//  Answering STATUS_PENDING for one it refused left the caller waiting for
//  good on a request that had finished. The call may have broken
//  conflicting oplocks, so IsFastIoPossible is refreshed before releasing
//  the lock.
//
static NTSTATUS FsCtrlUser(PIRP Irp, PIO_STACK_LOCATION IrpSp, PBOOLEAN TakenOver)
{
    PCOMMON_CONTEXT node = IrpSp->FileObject->FsContext;
    BOOLEAN sharedRequest = FsRtlOplockIsSharedRequest(Irp);
    BOOLEAN isFile = FALSE;

    switch (IrpSp->Parameters.FileSystemControl.FsControlCode)
    {
        case FSCTL_FILESYSTEM_GET_STATISTICS:
        case FSCTL_FILESYSTEM_GET_STATISTICS_EX:
        {
            ULONG bytesReturned = 0;

            NTSTATUS statisticsStatus = BlorgStatisticsFillFsctlBuffer(
                Irp->AssociatedIrp.SystemBuffer,
                IrpSp->Parameters.FileSystemControl.OutputBufferLength,
                C_CAST(BOOLEAN, FSCTL_FILESYSTEM_GET_STATISTICS_EX == IrpSp->Parameters.FileSystemControl.FsControlCode),
                &bytesReturned);

            Irp->IoStatus.Information = bytesReturned;
            return statisticsStatus;
        }

        case FSCTL_REQUEST_OPLOCK_LEVEL_1:
        case FSCTL_REQUEST_OPLOCK_LEVEL_2:
        case FSCTL_REQUEST_BATCH_OPLOCK:
        case FSCTL_REQUEST_FILTER_OPLOCK:
        case FSCTL_OPLOCK_BREAK_ACKNOWLEDGE:
        case FSCTL_OPBATCH_ACK_CLOSE_PENDING:
        case FSCTL_OPLOCK_BREAK_NOTIFY:
        case FSCTL_OPLOCK_BREAK_ACK_NO_2:
        {
            if (!node || BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(node))
            {
                return STATUS_INVALID_DEVICE_REQUEST;
            }

            isFile = TRUE;
            break;
        }

        case FSCTL_REQUEST_OPLOCK:
        {
            if (!node)
            {
                return STATUS_INVALID_DEVICE_REQUEST;
            }

            USHORT nodeType = GET_NODE_TYPE(node);
            PREQUEST_OPLOCK_INPUT_BUFFER inputBuffer = Irp->AssociatedIrp.SystemBuffer;

            isFile = (BLORGFS_FCB_SIGNATURE == nodeType);
            BOOLEAN isDirectory = (BLORGFS_DCB_SIGNATURE == nodeType) || (BLORGFS_ROOT_DCB_SIGNATURE == nodeType);

            if (!isFile && !isDirectory)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if ((IrpSp->Parameters.FileSystemControl.InputBufferLength < sizeof(REQUEST_OPLOCK_INPUT_BUFFER)) ||
                (IrpSp->Parameters.FileSystemControl.OutputBufferLength < sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)))
            {
                return STATUS_BUFFER_TOO_SMALL;
            }

            if (!FlagOn(inputBuffer->Flags, REQUEST_OPLOCK_INPUT_FLAG_REQUEST | REQUEST_OPLOCK_INPUT_FLAG_ACK))
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (isDirectory && !sharedRequest)
            {
                return STATUS_INVALID_PARAMETER;
            }

            break;
        }

        default:
        {
            BLORGFS_LOG("UNHANDLED user FSCTL minor=%u code=0x%08x -> STATUS_INVALID_DEVICE_REQUEST\n",
                IrpSp->MinorFunction, IrpSp->Parameters.FileSystemControl.FsControlCode);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }

    ExAcquireResourceExclusiveLite(node->Header.Resource, TRUE);

    ULONG oplockCount = sharedRequest
        ? C_CAST(ULONG, isFile && !FsRtlCheckLockForOplockRequest(&C_CAST(PFCB, node)->FileLock, &node->Header.AllocationSize))
        : C_CAST(PFCB, node)->UncleanCount;

    const NTSTATUS result = FsRtlOplockFsctrl(&node->Header.Oplock, Irp, oplockCount);
    *TakenOver = TRUE;

    node->Header.IsFastIoPossible =
        FsRtlOplockIsFastIoPossible(&node->Header.Oplock) ? FastIoIsPossible : FastIoIsNotPossible;

    ExReleaseResourceLite(node->Header.Resource);

    return result;
}

//
// Handles IRP_MN_MOUNT_VOLUME: validates the target device is our DDO,
// creates the volume device object, publishes it as
// global.VolumeDeviceObject and in the mount IRP's VPB (marking it mounted),
// and releases the DDO
// reference the I/O manager took for the mount attempt.
//
// Ownership is settled by pointer identity against global.DiskDeviceObject,
// not by reading a magic out of the target's extension. This is the one
// device object that reaches this driver without having been created by
// it: once IoRegisterFileSystem has run, the I/O manager offers every
// arriving volume to every registered file system until one claims it, so
// a disc or a USB stick going in delivers another driver's storage device
// here. Its extension is not ours to interpret -- it can be NULL outright
// (IoCreateDevice with DeviceExtensionSize 0), or shorter than the
// ULONG64 a magic check reads out of it, and a value that happened to
// match would make this driver claim a volume it does not back. A pointer
// comparison dereferences nothing and cannot be imitated. It also stays
// correct in the window DriverEntry opens between IoRegisterFileSystem
// and the DDO existing: global.DiskDeviceObject is still NULL there, and
// the explicit NULL test below keeps a NULL target from matching it.
//
static NTSTATUS FsCtrlMountVolume(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    PDEVICE_OBJECT targetDeviceObject = IrpSp->Parameters.MountVolume.DeviceObject;

    if (!targetDeviceObject || (targetDeviceObject != global.DiskDeviceObject))
    {
        return STATUS_UNRECOGNIZED_VOLUME;
    }

    PDEVICE_OBJECT volumeDeviceObject;
    NTSTATUS status = BlorgCreateVolumeDeviceObject(global.DriverObject, &volumeDeviceObject);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    ObReferenceObject(volumeDeviceObject);
    global.VolumeDeviceObject = volumeDeviceObject;

    PVPB vpb = IrpSp->Parameters.MountVolume.Vpb;
    KIRQL irql;

    IoAcquireVpbSpinLock(&irql);
    vpb->DeviceObject = volumeDeviceObject;
    vpb->VolumeLabelLength = 0;
    SetFlag(vpb->Flags, VPB_MOUNTED);
    IoReleaseVpbSpinLock(irql);

    ObDereferenceObject(targetDeviceObject);

    Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
}

//
// IRP_MJ_FILE_SYSTEM_CONTROL dispatch entry point: for the volume/FSDO
// devices, routes IRP_MN_USER_FS_REQUEST to FsCtrlUser (oplock
// requests) and IRP_MN_MOUNT_VOLUME to FsCtrlMountVolume; the disk device
// has no handling. Completes the IRP unless the oplock package took it over.
//
NTSTATUS BlorgFileSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;
    BOOLEAN takenOver = FALSE;

    FsRtlEnterFileSystem();

    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        case BlorgDeviceFileSystem:
        {
            switch (irpSp->MinorFunction)
            {
                case IRP_MN_USER_FS_REQUEST:
                {
                    result = FsCtrlUser(Irp, irpSp, &takenOver);
                    break;
                }
                case IRP_MN_MOUNT_VOLUME:
                {
                    result = FsCtrlMountVolume(Irp, irpSp);
                    break;
                }
                default:
                {
                    BLORGFS_LOG("UNHANDLED FSCTL minor=%u code=0x%08x -> STATUS_INVALID_DEVICE_REQUEST\n",
                        irpSp->MinorFunction, irpSp->Parameters.FileSystemControl.FsControlCode);
                    result = STATUS_INVALID_DEVICE_REQUEST;
                    break;
                }
            }

            break;
        }
        case BlorgDeviceDisk:
        {
            break;
        }
    }

    FsRtlExitFileSystem();

    return takenOver ? result : BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}
