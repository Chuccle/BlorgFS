#include "Driver.h"
#include "Registry.h"
#include "Socket.h"
#include "TlsHandshake.h"
#include <mountmgr.h>

FAST_IO_DISPATCH  BlorgFsFastDispatch;
DRIVER_INITIALIZE DriverEntry;
DRIVER_UNLOAD     BlorgDriverUnload;

struct GLOBAL global;

static const GUID BLORGFS_FSDO_GUID = { 0x2ef343c, 0x413d, 0x4932, { 0xbb, 0xce, 0x15, 0x62, 0x4a, 0xac, 0xe5, 0xd9 } };
static const GUID BLORGFS_VDO_GUID = { 0xa6e07401, 0xf24e, 0x443e, { 0xa4, 0x7c, 0xd9, 0xbd, 0x21, 0x9b, 0x9e, 0x68 } };
static const GUID BLORGFS_DDO_GUID = { 0xcc6e9f4d, 0x1968, 0x4d95, { 0x91, 0xaf, 0xff, 0xd7, 0x2f, 0x35, 0xf6, 0xda } };

// Until this, process creation cannot resolve an image's volume.
static NTSTATUS DriverNotifyMountManagerVolumeArrival(PCUNICODE_STRING DeviceName)
{
    UNICODE_STRING mountMgrName = RTL_CONSTANT_STRING(MOUNTMGR_DEVICE_NAME);
    PFILE_OBJECT mountMgrFileObject = NULL;
    PDEVICE_OBJECT mountMgrDeviceObject = NULL;

    NTSTATUS status = IoGetDeviceObjectPointer(
        &mountMgrName,
        FILE_READ_ATTRIBUTES,
        &mountMgrFileObject,
        &mountMgrDeviceObject);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    ULONG targetSize = UFIELD_OFFSET(MOUNTMGR_TARGET_NAME, DeviceName) + DeviceName->Length;
    PMOUNTMGR_TARGET_NAME target = ExAllocatePoolZero(NonPagedPoolNx, targetSize, 'MMlB');

    if (!target)
    {
        ObDereferenceObject(mountMgrFileObject);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    target->DeviceNameLength = DeviceName->Length;
    RtlCopyMemory(target->DeviceName, DeviceName->Buffer, DeviceName->Length);

    KEVENT event;
    KeInitializeEvent(&event, NotificationEvent, FALSE);

    IO_STATUS_BLOCK iosb = { 0 };
    PIRP irp = IoBuildDeviceIoControlRequest(
        IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION,
        mountMgrDeviceObject,
        target,
        targetSize,
        NULL,
        0,
        FALSE,
        &event,
        &iosb);

    if (!irp)
    {
        ExFreePool(target);
        ObDereferenceObject(mountMgrFileObject);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = IoCallDriver(mountMgrDeviceObject, irp);

    if (STATUS_PENDING == status)
    {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }

    ExFreePool(target);
    ObDereferenceObject(mountMgrFileObject);

    return status;
}

static NTSTATUS DriverCreateDiskDeviceObject(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT* DiskDeviceObject)
{
    BLORGFS_PRINT("Entering Drive Creation\n");
    *DiskDeviceObject = NULL;
    UNICODE_STRING vdoString = RTL_CONSTANT_STRING(BLORGFS_DDO_STRING);
    UNICODE_STRING sddlString = RTL_CONSTANT_STRING(BLORGFS_DDO_DEVICE_SDDL_STRING);
    PDEVICE_OBJECT diskDeviceObject = NULL;
    NTSTATUS       result = STATUS_UNSUCCESSFUL;

    result = WdmlibIoCreateDeviceSecure(DriverObject,
        0,
        &vdoString,
        FILE_DEVICE_DISK,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &sddlString,
        &BLORGFS_DDO_GUID,
        &diskDeviceObject);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    ClearFlag(diskDeviceObject->Flags, DO_DEVICE_INITIALIZING);

    *DiskDeviceObject = diskDeviceObject;

    return result;
}

static VOID DriverDeleteDiskDeviceObject(PDEVICE_OBJECT DiskDeviceObject)
{
    if (DiskDeviceObject)
    {
        IoDeleteDevice(DiskDeviceObject);
    }
}

NTSTATUS BlorgCreateVolumeDeviceObject(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT* VolumeDeviceObject)
{
    BLORGFS_PRINT("Entering Volume Creation\n");
    *VolumeDeviceObject = NULL;
    UNICODE_STRING vdoString = RTL_CONSTANT_STRING(BLORGFS_VDO_STRING);
    UNICODE_STRING sddlString = RTL_CONSTANT_STRING(BLORGFS_VDO_DEVICE_SDDL_STRING);
    PDEVICE_OBJECT volumeDeviceObject = NULL;

    NTSTATUS result = WdmlibIoCreateDeviceSecure(DriverObject,
        sizeof(BLORGFS_VDO_DEVICE_EXTENSION),
        &vdoString,
        FILE_DEVICE_DISK_FILE_SYSTEM,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &sddlString,
        &BLORGFS_VDO_GUID,
        &volumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    PBLORGFS_VDO_DEVICE_EXTENSION devExt = volumeDeviceObject->DeviceExtension;

    RtlZeroMemory(devExt, sizeof(BLORGFS_VDO_DEVICE_EXTENSION));

    ExInitializeNPagedLookasideList(&devExt->NonPagedNodeLookasideList, NULL, NULL, POOL_NX_ALLOCATION, sizeof(NON_PAGED_NODE), 'NPN', 0);
    ExInitializePagedLookasideList(&devExt->FcbLookasideList, NULL, NULL, 0, sizeof(FCB), 'FCB', 0);
    ExInitializePagedLookasideList(&devExt->DcbLookasideList, NULL, NULL, 0, sizeof(DCB), 'DCB', 0);
    ExInitializePagedLookasideList(&devExt->CcbLookasideList, NULL, NULL, 0, sizeof(CCB), 'CCB', 0);

    UNICODE_STRING rootDcbPath = RTL_CONSTANT_STRING(L"\\");

    result = BlorgCreateDCB(&devExt->RootDcb, BLORGFS_ROOT_DCB_SIGNATURE, &rootDcbPath, volumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExDeleteNPagedLookasideList(&devExt->NonPagedNodeLookasideList);
        ExDeletePagedLookasideList(&devExt->FcbLookasideList);
        ExDeletePagedLookasideList(&devExt->DcbLookasideList);
        ExDeletePagedLookasideList(&devExt->CcbLookasideList);
        IoDeleteDevice(volumeDeviceObject);
        return result;
    }

    result = BlorgCreateFCB(&devExt->Vcb, BLORGFS_VCB_SIGNATURE, NULL, volumeDeviceObject, 0);

    if (!NT_SUCCESS(result))
    {
        BlorgFreeFileContext(devExt->RootDcb, volumeDeviceObject);
        ExDeleteNPagedLookasideList(&devExt->NonPagedNodeLookasideList);
        ExDeletePagedLookasideList(&devExt->FcbLookasideList);
        ExDeletePagedLookasideList(&devExt->DcbLookasideList);
        ExDeletePagedLookasideList(&devExt->CcbLookasideList);
        IoDeleteDevice(volumeDeviceObject);
        return result;
    }

    result = BlorgNodeTableInit(volumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        BlorgFreeFileContext(devExt->Vcb, volumeDeviceObject);
        BlorgFreeFileContext(devExt->RootDcb, volumeDeviceObject);
        ExDeleteNPagedLookasideList(&devExt->NonPagedNodeLookasideList);
        ExDeletePagedLookasideList(&devExt->FcbLookasideList);
        ExDeletePagedLookasideList(&devExt->DcbLookasideList);
        ExDeletePagedLookasideList(&devExt->CcbLookasideList);
        IoDeleteDevice(volumeDeviceObject);
        return result;
    }

    result = BlorgCreateWorkQueue();

    if (!NT_SUCCESS(result))
    {
        BlorgNodeTableTeardown();
        BlorgFreeFileContext(devExt->Vcb, volumeDeviceObject);
        BlorgFreeFileContext(devExt->RootDcb, volumeDeviceObject);
        ExDeleteNPagedLookasideList(&devExt->NonPagedNodeLookasideList);
        ExDeletePagedLookasideList(&devExt->FcbLookasideList);
        ExDeletePagedLookasideList(&devExt->DcbLookasideList);
        ExDeletePagedLookasideList(&devExt->CcbLookasideList);
        IoDeleteDevice(volumeDeviceObject);
        return result;
    }

    FsRtlNotifyInitializeSync(&devExt->NotifySync);
    InitializeListHead(&devExt->NotifyList);

    BlorgChangeFeedStart(volumeDeviceObject);

    ClearFlag(volumeDeviceObject->Flags, DO_DEVICE_INITIALIZING);

    *VolumeDeviceObject = volumeDeviceObject;
    return STATUS_SUCCESS;
}

static VOID DriverFreeFileContextTree(PDCB RootDcb, PDEVICE_OBJECT VolumeDeviceObject)
{
    while (!IsListEmpty(&RootDcb->ChildrenList))
    {
        PCOMMON_CONTEXT node = CONTAINING_RECORD(RootDcb->ChildrenList.Flink, COMMON_CONTEXT, Links);

        while ((BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(node)) &&
               !IsListEmpty(&C_CAST(PDCB, node)->ChildrenList))
        {
            node = CONTAINING_RECORD(C_CAST(PDCB, node)->ChildrenList.Flink, COMMON_CONTEXT, Links);
        }

        BlorgFreeFileContext(node, VolumeDeviceObject);
    }
}

static VOID DriverDeleteVolumeDeviceObject(PDEVICE_OBJECT VolumeDeviceObject)
{
    if (VolumeDeviceObject)
    {
        PBLORGFS_VDO_DEVICE_EXTENSION pDevExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);

        BlorgChangeFeedStop();
        FsRtlNotifyUninitializeSync(&pDevExt->NotifySync);

        BlorgDestroyWorkQueue();
        BlorgNodeTableTeardown();
        BlorgFreeFileContext(pDevExt->Vcb, VolumeDeviceObject);
        DriverFreeFileContextTree(pDevExt->RootDcb, VolumeDeviceObject);
        BlorgFreeFileContext(pDevExt->RootDcb, VolumeDeviceObject);
        ExDeleteNPagedLookasideList(&pDevExt->NonPagedNodeLookasideList);
        ExDeletePagedLookasideList(&pDevExt->FcbLookasideList);
        ExDeletePagedLookasideList(&pDevExt->DcbLookasideList);
        ExDeletePagedLookasideList(&pDevExt->CcbLookasideList);
        IoDeleteDevice(VolumeDeviceObject);
    }
}

static NTSTATUS DriverCreateFileSystemDeviceObject(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT* FileSystemDeviceObject)
{
    BLORGFS_PRINT("Entering Filesystem Creation\n");
    *FileSystemDeviceObject = NULL;

    UNICODE_STRING fsdoString = RTL_CONSTANT_STRING(BLORGFS_FSDO_STRING);
    UNICODE_STRING sddlString = RTL_CONSTANT_STRING(BLORGFS_FSDO_DEVICE_SDDL_STRING);
    PDEVICE_OBJECT fileSystemDeviceObject = NULL;
    NTSTATUS       result = STATUS_UNSUCCESSFUL;

    result = WdmlibIoCreateDeviceSecure(DriverObject,
        0,
        &fsdoString,
        FILE_DEVICE_DISK_FILE_SYSTEM,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &sddlString,
        &BLORGFS_FSDO_GUID,
        &fileSystemDeviceObject);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    UNICODE_STRING symlinkString = RTL_CONSTANT_STRING(BLORGFS_FSDO_SYMLINK_STRING);

    C_CAST(VOID, IoCreateSymbolicLink(&symlinkString, &fsdoString));

    IoRegisterFileSystem(fileSystemDeviceObject);

    ClearFlag(fileSystemDeviceObject->Flags, DO_DEVICE_INITIALIZING);

    *FileSystemDeviceObject = fileSystemDeviceObject;

    return result;
}

static VOID DriverDeleteFileSystemDeviceObject(PDEVICE_OBJECT FileSystemDeviceObject)
{
    if (FileSystemDeviceObject)
    {
        UNICODE_STRING symlinkString = RTL_CONSTANT_STRING(BLORGFS_FSDO_SYMLINK_STRING);

        C_CAST(VOID, IoDeleteSymbolicLink(&symlinkString));

        PDEVICE_OBJECT volumeDeviceObject = global.VolumeDeviceObject;

        if (volumeDeviceObject)
        {
            ObDereferenceObject(volumeDeviceObject);
            DriverDeleteVolumeDeviceObject(volumeDeviceObject);
            global.VolumeDeviceObject = NULL;
        }

        IoUnregisterFileSystem(FileSystemDeviceObject);
        IoDeleteDevice(FileSystemDeviceObject);
    }
}

VOID BlorgDriverUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    BlorgDrainHttpClient();
    BlorgDrainWskSocketPrewarm();
    BlorgDiskCacheCleanup();

    ObDereferenceObject(global.FileSystemDeviceObject);
    DriverDeleteFileSystemDeviceObject(global.FileSystemDeviceObject);
    global.FileSystemDeviceObject = NULL;

    ObDereferenceObject(global.DiskDeviceObject);
    DriverDeleteDiskDeviceObject(global.DiskDeviceObject);
    global.DiskDeviceObject = NULL;

    BlorgFreeHttpAddrInfo(global.RemoteAddressInfo);

    BlorgCleanupHttpClient();

    if (global.RemoteHostAnsi)
    {
        ExFreePool(global.RemoteHostAnsi);
        global.RemoteHostAnsi = NULL;
    }

    if (global.RemoteHostSniAnsi)
    {
        ExFreePool(global.RemoteHostSniAnsi);
        global.RemoteHostSniAnsi = NULL;
    }

    BlorgPathCacheCleanup();

    BlorgTlsGlobalCleanup();

    BlorgStatisticsCleanup();

    BlorgFreeSecurityDescriptor();
}

// Must match DefaultRemoteHost in BlorgFS.inf.
#define BLORGFS_DEFAULT_REMOTE_HOST L"10.0.50.17"

static_assert(
    BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES == BLORGFS_REG_HOST_MAX_CHARS + BLORGFS_REG_PORT_MAX_CHARS,
    "BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES must track the registry host and port caps");

static PSTR DriverBuildRemoteHostAnsiString(PCUNICODE_STRING HostString, PCUNICODE_STRING PortString)
{
    USHORT hostChars = HostString->Length / sizeof(WCHAR);
    USHORT portChars = PortString ? PortString->Length / sizeof(WCHAR) : 0;
    SIZE_T ansiSize = C_CAST(SIZE_T, hostChars) + (PortString ? C_CAST(SIZE_T, portChars) + 1 : 0) + 1;

    NT_ASSERT(ansiSize <= BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES);

    PSTR ansiHost = ExAllocatePoolZero(NonPagedPoolNx, ansiSize, BLORGFS_REG_TAG);

    if (!ansiHost)
    {
        return NULL;
    }

    PSTR dst = ansiHost;
    PWCH src = HostString->Buffer;

    for (USHORT i = 0; i < hostChars; ++i)
    {
        *dst++ = C_CAST(CHAR, *src++);
    }

    if (PortString)
    {
        *dst++ = ':';
        src = PortString->Buffer;

        for (USHORT i = 0; i < portChars; ++i)
        {
            *dst++ = C_CAST(CHAR, *src++);
        }
    }

    return ansiHost;
}

// RFC 6066 forbids address literals in SNI.
static BOOLEAN DriverHostStringIsIpLiteral(PCUNICODE_STRING HostString)
{
    BOOLEAN digitsAndDotsOnly = TRUE;

    for (USHORT i = 0; i < HostString->Length / sizeof(WCHAR); ++i)
    {
        WCHAR c = HostString->Buffer[i];

        if (L':' == c)
        {
            return TRUE;
        }

        if ((c < L'0' || c > L'9') && (L'.' != c))
        {
            digitsAndDotsOnly = FALSE;
        }
    }

    return digitsAndDotsOnly;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    ExInitializeDriverRuntime(0);

    BlorgPathCacheInit();

    BlorgReadInit();

    NTSTATUS statisticsInitStatus = BlorgStatisticsInitialize();
    if (!NT_SUCCESS(statisticsInitStatus))
    {
        BLORGFS_LOG("DriverEntry() - BlorgStatisticsInitialize failed: 0x%X (counters unavailable)\n", statisticsInitStatus);
    }

    NTSTATUS tlsInitStatus = BlorgTlsGlobalInit();
    if (!NT_SUCCESS(tlsInitStatus))
    {
        BLORGFS_LOG("DriverEntry() - BlorgTlsGlobalInit failed: 0x%X (TLS unavailable if enabled)\n", tlsInitStatus);
    }

    BlorgTlsHandshakeGlobalInit();

    global.DriverObject = DriverObject;

    DriverObject->DriverUnload = BlorgDriverUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = BlorgCreate;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = BlorgClose;
    DriverObject->MajorFunction[IRP_MJ_READ] = BlorgRead;
    DriverObject->MajorFunction[IRP_MJ_WRITE] = BlorgWrite;
    DriverObject->MajorFunction[IRP_MJ_QUERY_INFORMATION] = BlorgQueryInformation;
    DriverObject->MajorFunction[IRP_MJ_SET_INFORMATION] = BlorgSetInformation;
    DriverObject->MajorFunction[IRP_MJ_QUERY_EA] = BlorgQueryEa;
    DriverObject->MajorFunction[IRP_MJ_SET_EA] = BlorgSetEa;
    DriverObject->MajorFunction[IRP_MJ_FLUSH_BUFFERS] = BlorgFlushBuffers;
    DriverObject->MajorFunction[IRP_MJ_QUERY_VOLUME_INFORMATION] = BlorgQueryVolumeInformation;
    DriverObject->MajorFunction[IRP_MJ_SET_VOLUME_INFORMATION] = BlorgSetVolumeInformation;
    DriverObject->MajorFunction[IRP_MJ_DIRECTORY_CONTROL] = BlorgDirectoryControl;
    DriverObject->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL] = BlorgFileSystemControl;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = BlorgDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN] = BlorgShutdown;
    DriverObject->MajorFunction[IRP_MJ_LOCK_CONTROL] = BlorgLockControl;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = BlorgCleanup;
    DriverObject->MajorFunction[IRP_MJ_QUERY_SECURITY] = BlorgQuerySecurity;
    DriverObject->MajorFunction[IRP_MJ_SET_SECURITY] = BlorgSetSecurity;

    RtlZeroMemory(&BlorgFsFastDispatch, sizeof(FAST_IO_DISPATCH));

#pragma warning(suppress: 28175)
    DriverObject->FastIoDispatch = &BlorgFsFastDispatch;

    global.CacheManagerCallbacks.AcquireForLazyWrite = BlorgAcquireNodeForLazyWrite;
    global.CacheManagerCallbacks.ReleaseFromLazyWrite = BlorgReleaseNodeFromLazyWrite;
    global.CacheManagerCallbacks.AcquireForReadAhead = BlorgAcquireNodeForReadAhead;
    global.CacheManagerCallbacks.ReleaseFromReadAhead = BlorgReleaseNodeFromReadAhead;

    BlorgFsFastDispatch.SizeOfFastIoDispatch = sizeof(FAST_IO_DISPATCH);
    BlorgFsFastDispatch.FastIoCheckIfPossible = BlorgFastIoCheckIfPossible;
    BlorgFsFastDispatch.FastIoRead = BlorgFastIoRead;
    BlorgFsFastDispatch.MdlRead = FsRtlMdlReadDev;
    BlorgFsFastDispatch.MdlReadComplete = FsRtlMdlReadCompleteDev;

    NTSTATUS result = BlorgInitialiseHttpClient();

    if (!NT_SUCCESS(result))
    {
        BlorgStatisticsCleanup();
        BlorgTlsGlobalCleanup();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    result = BlorgInitializeSecurityDescriptor();

    if (!NT_SUCCESS(result))
    {
        BlorgCleanupHttpClient();
        BlorgStatisticsCleanup();
        BlorgTlsGlobalCleanup();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    PDEVICE_OBJECT fileSystemDeviceObject;
    result = DriverCreateFileSystemDeviceObject(DriverObject, &fileSystemDeviceObject);

    if (!NT_SUCCESS(result))
    {
        BlorgFreeSecurityDescriptor();
        BlorgCleanupHttpClient();
        BlorgStatisticsCleanup();
        BlorgTlsGlobalCleanup();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    ObReferenceObject(fileSystemDeviceObject);
    global.FileSystemDeviceObject = fileSystemDeviceObject;

    PDEVICE_OBJECT diskDeviceObject;
    result = DriverCreateDiskDeviceObject(DriverObject, &diskDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ObDereferenceObject(global.FileSystemDeviceObject);
        DriverDeleteFileSystemDeviceObject(global.FileSystemDeviceObject);
        global.FileSystemDeviceObject = NULL;
        BlorgFreeSecurityDescriptor();
        BlorgCleanupHttpClient();
        BlorgStatisticsCleanup();
        BlorgTlsGlobalCleanup();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    ObReferenceObject(diskDeviceObject);
    global.DiskDeviceObject = diskDeviceObject;

    WCHAR portBuffer[BLORGFS_REG_PORT_MAX_CHARS];
    UNICODE_STRING portString;
    portString.Length = 0;
    portString.MaximumLength = sizeof(portBuffer);
    portString.Buffer = portBuffer;

    WCHAR hostBuffer[BLORGFS_REG_HOST_MAX_CHARS];
    UNICODE_STRING hostString;
    hostString.Length = 0;
    hostString.MaximumLength = sizeof(hostBuffer);
    hostString.Buffer = hostBuffer;

    global.ReadAheadGranularity = READ_AHEAD_GRANULARITY;
    global.ReadAheadSlackGrowth = TRUE;
    global.ReadAheadAdapt = TRUE;
    global.ReadAheadMaxGranularity = READ_AHEAD_MAX_GRANULARITY;
    global.ReadFairBudget = READ_FAIR_BUDGET;
    global.ChangeFeed = TRUE;
    global.SubtreeEntries = SUBTREE_ENTRIES;
    global.DiskCacheMb = 0;

    WCHAR diskCachePathBuffer[BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS];
    UNICODE_STRING diskCachePath;
    diskCachePath.Length = 0;
    diskCachePath.MaximumLength = sizeof(diskCachePathBuffer);
    diskCachePath.Buffer = diskCachePathBuffer;

    BlorgReadRegistryConfig(RegistryPath, &portString, &hostString, &diskCachePath);

    if (0 == diskCachePath.Length)
    {
        UNICODE_STRING defaultDiskCachePath = RTL_CONSTANT_STRING(DISK_CACHE_DEFAULT_PATH);
        RtlCopyUnicodeString(&diskCachePath, &defaultDiskCachePath);
    }

    if (0 == portString.Length)
    {
        if (global.TlsEnabled)
        {
            UNICODE_STRING defaultPort = RTL_CONSTANT_STRING(L"443");
            RtlCopyUnicodeString(&portString, &defaultPort);
        }
        else
        {
            UNICODE_STRING defaultPort = RTL_CONSTANT_STRING(L"8080");
            RtlCopyUnicodeString(&portString, &defaultPort);
        }
    }

    if (0 == hostString.Length)
    {
        UNICODE_STRING defaultHost = RTL_CONSTANT_STRING(BLORGFS_DEFAULT_REMOTE_HOST);
        RtlCopyUnicodeString(&hostString, &defaultHost);
    }

    ADDRINFOEXW hints = { .ai_flags = AI_CANONNAME, .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };

    result = BlorgGetHttpAddrInfo(&hostString, &portString, &hints, &global.RemoteAddressInfo);

    if (!NT_SUCCESS(result))
    {
        BlorgCleanupHttpClient();
        ObDereferenceObject(global.FileSystemDeviceObject);
        DriverDeleteFileSystemDeviceObject(global.FileSystemDeviceObject);
        global.FileSystemDeviceObject = NULL;
        ObDereferenceObject(global.DiskDeviceObject);
        DriverDeleteDiskDeviceObject(global.DiskDeviceObject);
        global.DiskDeviceObject = NULL;
        BlorgFreeSecurityDescriptor();
        BlorgStatisticsCleanup();
        BlorgTlsGlobalCleanup();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    UNICODE_STRING schemeDefaultPort;

    if (global.TlsEnabled)
    {
        UNICODE_STRING tlsDefaultPort = RTL_CONSTANT_STRING(L"443");
        schemeDefaultPort = tlsDefaultPort;
    }
    else
    {
        UNICODE_STRING plaintextDefaultPort = RTL_CONSTANT_STRING(L"80");
        schemeDefaultPort = plaintextDefaultPort;
    }

    BOOLEAN portIsSchemeDefault = RtlEqualUnicodeString(&portString, &schemeDefaultPort, FALSE);

    global.RemoteHostAnsi = DriverBuildRemoteHostAnsiString(&hostString, portIsSchemeDefault ? NULL : &portString);

    if (!global.RemoteHostAnsi)
    {
        BlorgFreeHttpAddrInfo(global.RemoteAddressInfo);
        BlorgCleanupHttpClient();
        ObDereferenceObject(global.FileSystemDeviceObject);
        DriverDeleteFileSystemDeviceObject(global.FileSystemDeviceObject);
        global.FileSystemDeviceObject = NULL;
        ObDereferenceObject(global.DiskDeviceObject);
        DriverDeleteDiskDeviceObject(global.DiskDeviceObject);
        global.DiskDeviceObject = NULL;
        BlorgFreeSecurityDescriptor();
        BlorgStatisticsCleanup();
        BlorgTlsGlobalCleanup();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    if (global.TlsEnabled && !DriverHostStringIsIpLiteral(&hostString))
    {
        global.RemoteHostSniAnsi = DriverBuildRemoteHostAnsiString(&hostString, NULL);

        if (!global.RemoteHostSniAnsi)
        {
            BLORGFS_LOG("DriverEntry() - SNI host string allocation failed; ClientHello will omit SNI\n");
        }
    }

    BlorgDiskCacheInitialize(&diskCachePath, global.DiskCacheMb);

    BlorgPrewarmSocketPool(
        C_CAST(const SOCKADDR*, global.RemoteAddressInfo->ai_addr),
        BLORGFS_SOCKET_PREWARM_COUNT);

    {
        UNICODE_STRING diskDeviceName = RTL_CONSTANT_STRING(BLORGFS_DDO_STRING);
        NTSTATUS mountMgrStatus = DriverNotifyMountManagerVolumeArrival(&diskDeviceName);

        if (!NT_SUCCESS(mountMgrStatus))
        {
            BLORGFS_LOG("DriverEntry() - mount manager volume-arrival notification failed: 0x%X\n", mountMgrStatus);
        }
    }

    return STATUS_SUCCESS;
}
