#include "Driver.h"

//
//  IRP_MJ_CLEANUP handling: removes share access, finishes pending directory
//  notify IRPs for the handle, and settles oplock state before the handle's
//  final close.
//

//
// Completes any NOTIFY_CHANGE_DIRECTORY IRPs this handle left pending in the
// notify package (see BlorgVolumeDirectoryControl) -- keyed on the CCB we
// registered with, so it is a no-op and safe to call unconditionally for
// handles that never registered a watch (e.g. plain files). Also coordinates
// cleanup with the oplock state under the node resource (as fastfat holds
// the FCB here): a cleanup always proceeds immediately (NULL callbacks,
// never pends), releasing any oplock this handle held and advancing a break
// that was waiting on this handle to close, then refreshes Fast I/O.
// For files, every byte-range lock the closing handle still holds is
// released first (FsRtlFastUnlockAll, the fastfat cleanup order) -- a
// no-op while lock control is unimplemented, but the read path and
// shared-oplock grants already consult FileLock, so a dead handle's
// locks must not outlive it once IRP_MJ_LOCK_CONTROL lands.
//
// The handle's cache map goes only once no read is using it, and none can
// start to (ReadAcquireCacheMap, Read.c). That is waited for before the
// resource is taken, so only this close waits, and not other handles' opens
// and closes of the file. The map is torn down under the resource, which is
// what fast I/O holds while it uses one.
//
static NTSTATUS CleanupVolume(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject)
{
    PFILE_OBJECT fileObject = IrpSp->FileObject;
    PCOMMON_CONTEXT node = fileObject->FsContext;
    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);

    FsRtlNotifyCleanup(devExt->NotifySync, &devExt->NotifyList, fileObject->FsContext2);

    switch (GET_NODE_TYPE(node))
    {
        case BLORGFS_FCB_SIGNATURE:
        case BLORGFS_DCB_SIGNATURE:
        case BLORGFS_ROOT_DCB_SIGNATURE:
        {
            if (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(node))
            {
                ExWaitForRundownProtectionRelease(&C_CAST(PCCB, fileObject->FsContext2)->CacheMapRundown);
            }

            ExAcquireResourceExclusiveLite(node->Header.Resource, TRUE);
            IoRemoveShareAccess(fileObject, &node->ShareAccess);

            if (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(node))
            {
                if (fileObject->PrivateCacheMap)
                {
                    CcUninitializeCacheMap(fileObject, NULL, NULL);
                }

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

//
//  IRP_MJ_CLEANUP dispatch entry: dispatches by device type to the
//  per-node cleanup handler, then completes the IRP.
//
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

    return BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}
