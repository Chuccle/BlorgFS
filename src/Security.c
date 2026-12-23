#include "Driver.h"

//
//  Global security descriptor setup/teardown, and IRP_MJ_QUERY_SECURITY
//  handling. All files/directories share one self-relative SD; setting it
//  has no handler.
//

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

//
// Frees the shared self-relative security descriptor, if allocated. Called
// at driver unload.
//
VOID BlorgFreeSecurityDescriptor(VOID)
{
    if (global.FileSecurityDescriptor)
    {
        ExFreePool(global.FileSecurityDescriptor);
        global.FileSecurityDescriptor = NULL;
    }
}

//
// Volume IRP_MJ_QUERY_SECURITY handler: returns the requested components of
// the single shared security descriptor into the IRP's user buffer via
// SeQuerySecurityDescriptorInfo, guarded by SEH since the buffer is
// user-supplied.
//
// A buffer too small for them is answered with the warning
// STATUS_BUFFER_OVERFLOW and the length needed, as fastfat does. The I/O
// manager passes Information back for a warning but not for the error
// SeQuerySecurityDescriptorInfo returns, so NtQuerySecurityObject's
// caller would otherwise never learn the length to retry with.
//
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

//
// IRP_MJ_QUERY_SECURITY dispatch entry point: only the volume device
// answers. Always completes the IRP synchronously.
//
NTSTATUS BlorgQuerySecurity(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    if (BlorgDeviceVolume == BlorgDeviceKind(DeviceObject))
    {
        result = SecurityQueryVolume(Irp, IoGetCurrentIrpStackLocation(Irp));
    }

    Irp->IoStatus.Status = result;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return result;
}
