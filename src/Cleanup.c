#include "Driver.h"

static NTSTATUS CleanupVolume(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject)
{
    PFILE_OBJECT fileObject = IrpSp->FileObject;
    PCOMMON_CONTEXT node = fileObject->FsContext;
    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);

    FsRtlNotifyCleanup(devExt->NotifySync, &devExt->NotifyList, fileObject->FsContext2);

    switch (GET_NODE_TYPE(node))
    {
        case BLORGFS_FCB_SIGNATURE:
        {
            if (fileObject->PrivateCacheMap)
            {
                CcUninitializeCacheMap(fileObject, NULL, NULL);
            }

            __fallthrough;
        }
        case BLORGFS_DCB_SIGNATURE:
        case BLORGFS_ROOT_DCB_SIGNATURE:
        {
            ExAcquireResourceExclusiveLite(node->Header.Resource, TRUE);
            IoRemoveShareAccess(fileObject, &node->ShareAccess);

            if (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(node))
            {
                C_CAST(PFCB, node)->UncleanCount--;
                FsRtlFastUnlockAll(&C_CAST(PFCB, node)->FileLock, fileObject, IoGetRequestorProcess(Irp), NULL);
            }

            FsRtlCheckOplock(&node->Header.Oplock, Irp, NULL, NULL, NULL);
            node->Header.IsFastIoPossible =
                FsRtlOplockIsFastIoPossible(&node->Header.Oplock) ? FastIoIsPossible : FastIoIsNotPossible;

            ExReleaseResourceLite(node->Header.Resource);

            return STATUS_SUCCESS;
        }
        case BLORGFS_VCB_SIGNATURE:
        {
            ExAcquireResourceExclusiveLite(node->Header.Resource, TRUE);
            IoRemoveShareAccess(fileObject, &node->ShareAccess);
            ExReleaseResourceLite(node->Header.Resource);
            return STATUS_SUCCESS;
        }
        default:
        {
            BLORGFS_PRINT("CleanupVolume: Unknown node type\n");
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
}

NTSTATUS BlorgCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    FsRtlEnterFileSystem();
    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            result = CleanupVolume(Irp, irpSp, DeviceObject);
            break;
        }
        case BlorgDeviceDisk:
        {
            break;
        }
        case BlorgDeviceFileSystem:
        {
            break;
        }
    }
    FsRtlExitFileSystem();

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
