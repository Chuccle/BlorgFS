#include "Driver.h"

NTSTATUS BlorgInitializeSecurityDescriptor(VOID)
{
    SECURITY_DESCRIPTOR absolute;

    NTSTATUS status = RtlCreateSecurityDescriptor(&absolute, SECURITY_DESCRIPTOR_REVISION);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    RtlSetDaclSecurityDescriptor(&absolute, TRUE, NULL, FALSE);

    status = RtlSetOwnerSecurityDescriptor(&absolute, SeExports->SeLocalSystemSid, FALSE);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = RtlSetGroupSecurityDescriptor(&absolute, SeExports->SeLocalSystemSid, FALSE);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    ULONG length = 0;
    status = RtlAbsoluteToSelfRelativeSD(&absolute, NULL, &length);

    if (STATUS_BUFFER_TOO_SMALL != status)
    {
        return NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
    }

    PSECURITY_DESCRIPTOR selfRelative = ExAllocatePoolZero(NonPagedPoolNx, length, 'CESB');

    if (!selfRelative)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = RtlAbsoluteToSelfRelativeSD(&absolute, selfRelative, &length);

    if (!NT_SUCCESS(status))
    {
        ExFreePool(selfRelative);
        return status;
    }

    global.FileSecurityDescriptor = selfRelative;

    return STATUS_SUCCESS;
}

VOID BlorgFreeSecurityDescriptor(VOID)
{
    if (global.FileSecurityDescriptor)
    {
        ExFreePool(global.FileSecurityDescriptor);
        global.FileSecurityDescriptor = NULL;
    }
}

// A warning, not an error: the I/O manager passes the needed length back only
// for one.
static NTSTATUS SecurityQueryVolume(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    SECURITY_INFORMATION securityInformation = IrpSp->Parameters.QuerySecurity.SecurityInformation;
    ULONG length = IrpSp->Parameters.QuerySecurity.Length;
    PSECURITY_DESCRIPTOR objectSd = global.FileSecurityDescriptor;

    NTSTATUS status;

    __try
    {
        status = SeQuerySecurityDescriptorInfo(
            &securityInformation,
            Irp->UserBuffer,
            &length,
            &objectSd);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        status = GetExceptionCode();
        length = 0;
    }

    if (STATUS_BUFFER_TOO_SMALL == status)
    {
        status = STATUS_BUFFER_OVERFLOW;
    }

    Irp->IoStatus.Information = length;
    return status;
}

NTSTATUS BlorgQuerySecurity(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            result = SecurityQueryVolume(Irp, irpSp);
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

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}

NTSTATUS BlorgSetSecurity(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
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

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
