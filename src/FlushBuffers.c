#include "Driver.h"

NTSTATUS BlorgFlushBuffers(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result =
        (BlorgDeviceUnknown == BlorgDeviceKind(DeviceObject))
            ? STATUS_INVALID_DEVICE_REQUEST
            : STATUS_SUCCESS;

    Irp->IoStatus.Information = 0;

    return BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}
