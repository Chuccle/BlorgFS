#include "Driver.h"

static NTSTATUS FsCtrlUser(PIRP Irp, PIO_STACK_LOCATION IrpSp)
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

    C_CAST(VOID, FsRtlOplockFsctrl(&node->Header.Oplock, Irp, oplockCount));

    node->Header.IsFastIoPossible =
        FsRtlOplockIsFastIoPossible(&node->Header.Oplock) ? FastIoIsPossible : FastIoIsNotPossible;

    ExReleaseResourceLite(node->Header.Resource);

    return STATUS_PENDING;
}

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

NTSTATUS BlorgFileSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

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
                    result = FsCtrlUser(Irp, irpSp);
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

    if (STATUS_PENDING == result)
    {
        return STATUS_PENDING;
    }

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
