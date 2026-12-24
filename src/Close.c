#include "Driver.h"

static NTSTATUS CloseVolume(const FILE_OBJECT* FileObject, const DEVICE_OBJECT* VolumeDeviceObject)
{
    PCOMMON_CONTEXT node = FileObject->FsContext;

    switch (GET_NODE_TYPE(node))
    {
        case BLORGFS_ROOT_DCB_SIGNATURE:
        {
            BlorgFreeFileContext(FileObject->FsContext2, VolumeDeviceObject);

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
            return STATUS_SUCCESS;
        }
        default:
        {
            BLORGFS_PRINT("CloseVolume: Unknown Node type\n");
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
}

NTSTATUS BlorgClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    FsRtlEnterFileSystem();

    if (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject))
    {
        result = CloseVolume(IoGetCurrentIrpStackLocation(Irp)->FileObject, DeviceObject);
    }

    FsRtlExitFileSystem();

    return BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}
