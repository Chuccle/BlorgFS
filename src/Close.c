#include "Driver.h"

//
//  IRP_MJ_CLOSE handling: drops the final reference on a node (FCB/DCB/VCB).
//  Never takes the VCB resource: FCB/DCB closes go through
//  BlorgNodeDereference (one interlocked decrement under the node's table
//  bucket lock shared), and a node whose last handle leaves is deferred to
//  the reap worker, which retires idle nodes and their newly empty
//  ancestors in batches under a single VCB-exclusive acquire. The root DCB
//  and VCB are never table-resident or reaped, so their counts are plain
//  interlocked drops.
//

static NTSTATUS CloseVolume(const FILE_OBJECT* FileObject, const DEVICE_OBJECT* VolumeDeviceObject)
{
    PCOMMON_CONTEXT node = FileObject->FsContext;

    switch (GET_NODE_TYPE(node))
    {
        case BLORGFS_ROOT_DCB_SIGNATURE:
        {
            BlorgFreeFileContext(FileObject->FsContext2, VolumeDeviceObject);
            InterlockedDecrement64(&node->RefCount);

            return STATUS_SUCCESS;
        }
        case BLORGFS_DCB_SIGNATURE:
        case BLORGFS_FCB_SIGNATURE:
        {
            BlorgFreeFileContext(FileObject->FsContext2, VolumeDeviceObject);
            BlorgNodeDereference(node);

            return STATUS_SUCCESS;
        }
        case BLORGFS_VCB_SIGNATURE:
        {
            InterlockedDecrement64(&node->RefCount);

            return STATUS_SUCCESS;
        }
        default:
        {
            BLORGFS_PRINT("CloseVolume: Unknown Node type\n");
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
}

//
//  IRP_MJ_CLOSE dispatch entry: only the volume device has nodes to drop a
//  reference on. Always completes the IRP synchronously.
//
NTSTATUS BlorgClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    FsRtlEnterFileSystem();

    if (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject))
    {
        result = CloseVolume(IoGetCurrentIrpStackLocation(Irp)->FileObject, DeviceObject);
    }

    FsRtlExitFileSystem();

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
