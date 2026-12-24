#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define FILE_DEVICE_DISK_FILE_SYSTEM 0x00000008
#define FILE_DEVICE_SECURE_OPEN      0x00000100
#define DO_DEVICE_INITIALIZING       0x00000080

#ifndef STATUS_FAILED_DRIVER_ENTRY
#define STATUS_FAILED_DRIVER_ENTRY   ((NTSTATUS)0xC0000365L)
#endif

typedef BOOLEAN FAST_IO_READ(PFILE_OBJECT FileObject, PLARGE_INTEGER FileOffset, ULONG Length, BOOLEAN Wait,
    ULONG LockKey, PVOID Buffer, PIO_STATUS_BLOCK IoStatus, PDEVICE_OBJECT DeviceObject);

typedef struct _FAST_IO_DISPATCH
{
    ULONG SizeOfFastIoDispatch;
    BOOLEAN (*FastIoCheckIfPossible)(PFILE_OBJECT, PLARGE_INTEGER, ULONG, BOOLEAN, ULONG, BOOLEAN, PIO_STATUS_BLOCK, PDEVICE_OBJECT);
    FAST_IO_READ* FastIoRead;
} FAST_IO_DISPATCH, * PFAST_IO_DISPATCH;

VOID ExInitializeDriverRuntime(ULONG Flags);
NTSTATUS WdmlibIoCreateDeviceSecure(PDRIVER_OBJECT DriverObject, ULONG DeviceExtensionSize, PUNICODE_STRING DeviceName,
    DEVICE_TYPE DeviceType, ULONG DeviceCharacteristics, BOOLEAN Exclusive, PCUNICODE_STRING DefaultSDDLString,
    const GUID* DeviceClassGuid, PDEVICE_OBJECT* DeviceObject);
VOID IoDeleteDevice(PDEVICE_OBJECT DeviceObject);
NTSTATUS IoCreateSymbolicLink(PUNICODE_STRING SymbolicLinkName, PUNICODE_STRING DeviceName);
NTSTATUS IoDeleteSymbolicLink(PUNICODE_STRING SymbolicLinkName);
VOID IoRegisterFileSystem(PDEVICE_OBJECT DeviceObject);
VOID IoUnregisterFileSystem(PDEVICE_OBJECT DeviceObject);
NTSTATUS IoGetDeviceObjectPointer(PUNICODE_STRING ObjectName, ACCESS_MASK DesiredAccess, PFILE_OBJECT* FileObject, PDEVICE_OBJECT* DeviceObject);
PIRP IoBuildDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT DeviceObject, PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength, BOOLEAN InternalDeviceIoControl, PKEVENT Event, PIO_STATUS_BLOCK IoStatusBlock);
VOID FsRtlNotifyInitializeSync(PNOTIFY_SYNC* NotifySync);
VOID FsRtlNotifyUninitializeSync(PNOTIFY_SYNC* NotifySync);

DRIVER_INITIALIZE DriverEntry;
DRIVER_UNLOAD BlorgDriverUnload;

typedef struct _DRIVER_MODEL_COUNTS
{
    LONG Devices;
    LONG SymbolicLinks;
    LONG FileSystems;
    LONG NotifySyncs;
} DRIVER_MODEL_COUNTS;

DRIVER_MODEL_COUNTS DriverModelCounts(VOID);

VOID DriverModelFailDeviceAt(LONG Index);

VOID DriverModelOnRegister(VOID (*Routine)(VOID));

VOID DriverModelMountManager(BOOLEAN Present, NTSTATUS Status);
PCWSTR DriverModelArrival(VOID);

BOOLEAN DriverModelOwnsDevice(PDEVICE_OBJECT DeviceObject);
NTSTATUS DriverModelCallMountManager(PIRP Irp);

#ifdef __cplusplus
}
#endif
