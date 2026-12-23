#include "Driver.h"

//
// IRP_MJ_QUERY_EA dispatch. BlorgFS has no extended attribute store, and
// setting them has no handler.
//
// Reports "no EAs" for a volume file rather than a hard error: some
// callers (e.g. the image loader activating an executable) query EAs as
// part of open, and a hard failure there aborts the open entirely.
//
NTSTATUS BlorgQueryEa(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    const NTSTATUS result = (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject)) ?
        STATUS_NO_EAS_ON_FILE :
        STATUS_INVALID_DEVICE_REQUEST;

    Irp->IoStatus.Status = result;
    Irp->IoStatus.Information = 0;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
