#include "Driver.h"

// Not an error: the image loader aborts the open on one.
NTSTATUS BlorgQueryEa(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    const NTSTATUS result = (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject)) ?
        STATUS_NO_EAS_ON_FILE :
        STATUS_INVALID_DEVICE_REQUEST;

    Irp->IoStatus.Information = 0;

    return BlorgCompleteDispatched(Irp, result, IO_NO_INCREMENT);
}
