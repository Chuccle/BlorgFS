//
// The I/O manager under Driver.c's load and unload: see DriverModel.h.
//

//
// This is scaffolding, not driver code: its atomics must not become
// scheduling points (see NtShim.h).
//
#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"
#include <mountmgr.h>

static struct
{
    DRIVER_MODEL_COUNTS Counts;
    LONG FailDeviceAt;
    VOID (*OnRegister)(VOID);
    BOOLEAN MountManagerAbsent;
    NTSTATUS MountManagerStatus;
    WCHAR Arrival[64];
    DEVICE_OBJECT MountManagerDevice;
    FILE_OBJECT MountManagerFile;
    PKEVENT RequestEvent;
    PIO_STATUS_BLOCK RequestStatus;
} Model = { .FailDeviceAt = -1 };

DRIVER_MODEL_COUNTS DriverModelCounts(VOID)
{
    return Model.Counts;
}

VOID DriverModelFailDeviceAt(LONG Index)
{
    Model.FailDeviceAt = Index;
}

VOID DriverModelOnRegister(VOID (*Routine)(VOID))
{
    Model.OnRegister = Routine;
}

VOID DriverModelMountManager(BOOLEAN Present, NTSTATUS Status)
{
    Model.MountManagerAbsent = !Present;
    Model.MountManagerStatus = Status;
    memset(Model.Arrival, 0, sizeof(Model.Arrival));
}

PCWSTR DriverModelArrival(VOID)
{
    return Model.Arrival;
}

VOID ExInitializeDriverRuntime(ULONG Flags) { (void)Flags; }

NTSTATUS WdmlibIoCreateDeviceSecure(PDRIVER_OBJECT DriverObject, ULONG DeviceExtensionSize, PUNICODE_STRING DeviceName,
    DEVICE_TYPE DeviceType, ULONG DeviceCharacteristics, BOOLEAN Exclusive, PCUNICODE_STRING DefaultSDDLString,
    const GUID* DeviceClassGuid, PDEVICE_OBJECT* DeviceObject)
{
    (void)DriverObject; (void)DeviceName; (void)Exclusive; (void)DefaultSDDLString; (void)DeviceClassGuid;

    KmRequireIrqlAtMost(PASSIVE_LEVEL, "WdmlibIoCreateDeviceSecure");

    if (0 <= Model.FailDeviceAt && 0 == Model.FailDeviceAt--)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PDEVICE_OBJECT device = (PDEVICE_OBJECT)calloc(1, sizeof(DEVICE_OBJECT) + DeviceExtensionSize);

    device->DeviceExtension = DeviceExtensionSize ? device + 1 : NULL;
    device->DeviceType = DeviceType;
    device->Characteristics = DeviceCharacteristics;
    device->Flags = DO_DEVICE_INITIALIZING;
    device->StackSize = 1;
    Model.Counts.Devices++;

    *DeviceObject = device;
    return STATUS_SUCCESS;
}

VOID IoDeleteDevice(PDEVICE_OBJECT DeviceObject)
{
    Model.Counts.Devices--;
    free(DeviceObject);
}

NTSTATUS IoCreateSymbolicLink(PUNICODE_STRING SymbolicLinkName, PUNICODE_STRING DeviceName)
{
    (void)SymbolicLinkName; (void)DeviceName;
    Model.Counts.SymbolicLinks++;
    return STATUS_SUCCESS;
}

NTSTATUS IoDeleteSymbolicLink(PUNICODE_STRING SymbolicLinkName)
{
    (void)SymbolicLinkName;
    Model.Counts.SymbolicLinks--;
    return STATUS_SUCCESS;
}

VOID IoRegisterFileSystem(PDEVICE_OBJECT DeviceObject)
{
    (void)DeviceObject;
    Model.Counts.FileSystems++;

    if (Model.OnRegister)
    {
        Model.OnRegister();
    }
}

VOID IoUnregisterFileSystem(PDEVICE_OBJECT DeviceObject)
{
    (void)DeviceObject;
    Model.Counts.FileSystems--;
}

NTSTATUS IoGetDeviceObjectPointer(PUNICODE_STRING ObjectName, ACCESS_MASK DesiredAccess, PFILE_OBJECT* FileObject, PDEVICE_OBJECT* DeviceObject)
{
    (void)ObjectName; (void)DesiredAccess;

    if (Model.MountManagerAbsent)
    {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    *FileObject = &Model.MountManagerFile;
    *DeviceObject = &Model.MountManagerDevice;
    return STATUS_SUCCESS;
}

PIRP IoBuildDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT DeviceObject, PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength, BOOLEAN InternalDeviceIoControl, PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock)
{
    (void)DeviceObject; (void)OutputBuffer; (void)OutputBufferLength; (void)InternalDeviceIoControl;

    PIRP irp = IoAllocateIrp(1, FALSE);

    if (irp)
    {
        irp->StackLocation->MajorFunction = IRP_MJ_DEVICE_CONTROL;
        irp->StackLocation->Parameters.DeviceIoControl.IoControlCode = IoControlCode;
        irp->StackLocation->Parameters.DeviceIoControl.InputBufferLength = InputBufferLength;
        irp->AssociatedIrp.SystemBuffer = InputBuffer;
        Model.RequestEvent = Event;
        Model.RequestStatus = IoStatusBlock;
    }

    return irp;
}

BOOLEAN DriverModelOwnsDevice(PDEVICE_OBJECT DeviceObject)
{
    return &Model.MountManagerDevice == DeviceObject;
}

NTSTATUS DriverModelCallMountManager(PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = Irp->StackLocation;
    PMOUNTMGR_TARGET_NAME target = (PMOUNTMGR_TARGET_NAME)Irp->AssociatedIrp.SystemBuffer;

    if (IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION != irpSp->Parameters.DeviceIoControl.IoControlCode ||
        irpSp->Parameters.DeviceIoControl.InputBufferLength != UFIELD_OFFSET(MOUNTMGR_TARGET_NAME, DeviceName) + target->DeviceNameLength)
    {
        KmReportViolation(KmViolationLifetime, "a malformed volume-arrival notification");
    }

    memcpy(Model.Arrival, target->DeviceName, min(target->DeviceNameLength, sizeof(Model.Arrival) - sizeof(WCHAR)));

    Model.RequestStatus->Status = Model.MountManagerStatus;
    KeSetEvent(Model.RequestEvent, 0, FALSE);
    IoFreeIrp(Irp);

    return STATUS_PENDING;
}

VOID FsRtlNotifyInitializeSync(PNOTIFY_SYNC* NotifySync)
{
    *NotifySync = NULL;
    Model.Counts.NotifySyncs++;
}

VOID FsRtlNotifyUninitializeSync(PNOTIFY_SYNC* NotifySync)
{
    (void)NotifySync;
    Model.Counts.NotifySyncs--;
}

BOOLEAN FsRtlMdlReadDev(PFILE_OBJECT F, PLARGE_INTEGER O, ULONG L, ULONG K, PMDL* M, PIO_STATUS_BLOCK S, PDEVICE_OBJECT D)
{
    (void)F; (void)O; (void)L; (void)K; (void)M; (void)S; (void)D;
    return FALSE;
}

BOOLEAN FsRtlMdlReadCompleteDev(PFILE_OBJECT F, PMDL M, PDEVICE_OBJECT D)
{
    (void)F; (void)M; (void)D;
    return FALSE;
}
