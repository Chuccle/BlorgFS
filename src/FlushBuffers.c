#include "Driver.h"

NTSTATUS BlorgFlushBuffers(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result =
        (BlorgDeviceUnknown == BlorgDeviceKind(DeviceObject))
            ? STATUS_INVALID_DEVICE_REQUEST
            : STATUS_SUCCESS;

    Irp->IoStatus.Status = result;
    Irp->IoStatus.Information = 0;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return result;
}
