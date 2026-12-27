#include "Driver.h"

static NTSTATUS CloseVolume(PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject)
{
    PFILE_OBJECT fileObject = IrpSp->FileObject;
    PVCB vcb = BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb;

    switch (GET_NODE_TYPE(fileObject->FsContext))
    {
        case BLORGFS_ROOT_DCB_SIGNATURE:
        {
            BlorgFreeFileContext(fileObject->FsContext2, VolumeDeviceObject);
            PDCB dcb = fileObject->FsContext;
            InterlockedDecrement64(&dcb->RefCount);

            return STATUS_SUCCESS;
        }
        case BLORGFS_DCB_SIGNATURE:
        {
            BlorgFreeFileContext(fileObject->FsContext2, VolumeDeviceObject);
            BlorgNodeDereference(fileObject->FsContext);

            return STATUS_SUCCESS;
        }
        case BLORGFS_FCB_SIGNATURE:
        {
            BlorgFreeFileContext(fileObject->FsContext2, VolumeDeviceObject);
            BlorgNodeDereference(fileObject->FsContext);

            return STATUS_SUCCESS;
        }
        case BLORGFS_VCB_SIGNATURE:
        {
            InterlockedDecrement64(&vcb->RefCount);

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
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    FsRtlEnterFileSystem();
    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            result = CloseVolume(irpSp, DeviceObject);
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