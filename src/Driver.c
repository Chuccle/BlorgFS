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

static VOID DriverDeleteVolumeNodes(PDEVICE_OBJECT VolumeDeviceObject)
{
    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);

    if (devExt->Vcb)
    {
        BlorgFreeFileContext(devExt->Vcb, VolumeDeviceObject);
    }

    if (devExt->RootDcb)
    {
        DriverFreeFileContextTree(devExt->RootDcb, VolumeDeviceObject);
        BlorgFreeFileContext(devExt->RootDcb, VolumeDeviceObject);
    }

    BlorgDeleteNodeLookasides(VolumeDeviceObject);
    IoDeleteDevice(VolumeDeviceObject);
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

    BlorgInitializeNodeLookasides(volumeDeviceObject);

    UNICODE_STRING rootDcbPath = RTL_CONSTANT_STRING(L"\\");

    result = BlorgCreateDCB(&devExt->RootDcb, BLORGFS_ROOT_DCB_SIGNATURE, &rootDcbPath, volumeDeviceObject);

    if (NT_SUCCESS(result))
    {
        result = BlorgCreateFCB(&devExt->Vcb, BLORGFS_VCB_SIGNATURE, NULL, volumeDeviceObject, 0);
    }

    if (NT_SUCCESS(result))
    {
        result = BlorgNodeTableInit(volumeDeviceObject);
    }

    if (!NT_SUCCESS(result))
    {
        DriverDeleteVolumeNodes(volumeDeviceObject);
        return result;
    }

    FsRtlNotifyInitializeSync(&devExt->NotifySync);
    InitializeListHead(&devExt->NotifyList);
    ExInitializePushLock(&devExt->NotifyLock);
    devExt->NotifyLosses = 1;

    BlorgChangeFeedStart(volumeDeviceObject);

    ClearFlag(volumeDeviceObject->Flags, DO_DEVICE_INITIALIZING);

    *VolumeDeviceObject = volumeDeviceObject;
    return STATUS_SUCCESS;
}

// The caller clears global.VolumeDeviceObject first, so parked IRPs are failed,
// not posted.
static VOID DriverDeleteVolumeDeviceObject(PDEVICE_OBJECT VolumeDeviceObject)
{
    if (VolumeDeviceObject)
    {
        BlorgChangeFeedStop();
        FsRtlNotifyUninitializeSync(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NotifySync);

        BlorgNodeTableTeardown();
        DriverDeleteVolumeNodes(VolumeDeviceObject);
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
            global.VolumeDeviceObject = NULL;
            ObDereferenceObject(volumeDeviceObject);
            DriverDeleteVolumeDeviceObject(volumeDeviceObject);
        }

        IoUnregisterFileSystem(FileSystemDeviceObject);
        IoDeleteDevice(FileSystemDeviceObject);
    }
}

// The drains come first, while the device object exists. The host strings go
// after WSK.
static VOID DriverTeardown(VOID)
{
    BlorgDrainHttpClient();
    BlorgDrainWskSocketPrewarm();
    BlorgDiskCacheCleanup();

    if (global.FileSystemDeviceObject)
    {
        ObDereferenceObject(global.FileSystemDeviceObject);
        DriverDeleteFileSystemDeviceObject(global.FileSystemDeviceObject);
        global.FileSystemDeviceObject = NULL;
    }

    if (global.DiskDeviceObject)
    {
        ObDereferenceObject(global.DiskDeviceObject);
        IoDeleteDevice(global.DiskDeviceObject);
        global.DiskDeviceObject = NULL;
    }

    BlorgCleanupWskClient();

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

VOID BlorgDriverUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    DriverTeardown();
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

static NTSTATUS DriverConfigure(PUNICODE_STRING RegistryPath, PUNICODE_STRING DiskCachePath)
{
    WCHAR portBuffer[BLORGFS_REG_PORT_MAX_CHARS];
    UNICODE_STRING portString = { 0, sizeof(portBuffer), portBuffer };
    WCHAR hostBuffer[BLORGFS_REG_HOST_MAX_CHARS];
    UNICODE_STRING hostString = { 0, sizeof(hostBuffer), hostBuffer };

    global.ReadAheadGranularity = READ_AHEAD_GRANULARITY;
    global.ReadAheadSlackGrowth = TRUE;
    global.ReadAheadAdapt = TRUE;
    global.ReadAheadMaxGranularity = READ_AHEAD_MAX_GRANULARITY;
    global.ReadFairBudget = READ_FAIR_BUDGET;
    global.ReadFairFetches = READ_FAIR_FETCHES;
    global.ChangeFeed = TRUE;
    global.SubtreeEntries = SUBTREE_ENTRIES;
    global.DiskCacheMb = 0;

    BlorgReadRegistryConfig(RegistryPath, &portString, &hostString, DiskCachePath);

    if (0 == DiskCachePath->Length)
    {
        RtlInitUnicodeString(DiskCachePath, DISK_CACHE_DEFAULT_PATH);
    }

    if (0 == portString.Length)
    {
        RtlInitUnicodeString(&portString, global.TlsEnabled ? L"443" : L"8080");
    }

    if (0 == hostString.Length)
    {
        RtlInitUnicodeString(&hostString, BLORGFS_DEFAULT_REMOTE_HOST);
    }

    ADDRINFOEXW hints = { .ai_flags = AI_CANONNAME, .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };

    NTSTATUS result = BlorgResolveWskAddress(&hostString, &portString, &hints, &global.RemoteAddress);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    UNICODE_STRING schemeDefaultPort;
    RtlInitUnicodeString(&schemeDefaultPort, global.TlsEnabled ? L"443" : L"80");

    BOOLEAN portIsSchemeDefault = RtlEqualUnicodeString(&portString, &schemeDefaultPort, FALSE);

    global.RemoteHostAnsi = DriverBuildRemoteHostAnsiString(&hostString, portIsSchemeDefault ? NULL : &portString);

    if (!global.RemoteHostAnsi)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (global.TlsEnabled && !DriverHostStringIsIpLiteral(&hostString))
    {
        global.RemoteHostSniAnsi = DriverBuildRemoteHostAnsiString(&hostString, NULL);

        if (!global.RemoteHostSniAnsi)
        {
            BLORGFS_LOG("DriverConfigure() - SNI host string allocation failed; ClientHello will omit SNI\n");
        }
    }

    return STATUS_SUCCESS;
}

#ifndef BLORGFS_SANDBOX_BUILD
#define AB_N 20000
#define AB_LIVE 8
static NPAGED_LOOKASIDE_LIST AbCtx, AbAsync, AbDisk;
static PAGED_LOOKASIDE_LIST AbScratch;
static KEVENT AbGo;
static volatile LONG AbReady;
static ULONG AbCase;

#define AB_CASES 25
static const char* const AbNames[AB_CASES] = { "nothing", "ctx2470z", "np2048", "np4096", "np16384", "np67584", "workitem", "np700",
    "look4080z300", "np4080z300", "irp", "irpinplace", "mdllock", "mdlbuild", "np120z", "look120z", "np48z_np100", "np148",
    "pg620", "pglook620", "np500z", "look500z", "fill3", "np65536", "ctx2470z_np2048_wi" };

static PVOID AbGet(ULONG Case, PVOID Page, PVOID* Second)
{
    PVOID p = NULL;
    switch (Case)
    {
    case 1: return ExAllocatePoolZero(NonPagedPoolNx, 2470, 'hcnB');
    case 2: return ExAllocatePoolUninitialized(NonPagedPoolNx, 2048, 'hcnB');
    case 3: return ExAllocatePoolUninitialized(NonPagedPoolNx, 4096, 'hcnB');
    case 4: return ExAllocatePoolUninitialized(NonPagedPoolNx, 16384, 'hcnB');
    case 5: return ExAllocatePoolUninitialized(NonPagedPoolNx, 67584, 'hcnB');
    case 6: return IoAllocateWorkItem(global.FileSystemDeviceObject);
    case 7: return ExAllocatePoolUninitialized(NonPagedPoolNx, 700, 'hcnB');
    case 8: p = ExAllocateFromNPagedLookasideList(&AbCtx); if (p) RtlZeroMemory(p, 300); return p;
    case 9: p = ExAllocatePoolUninitialized(NonPagedPoolNx, 4080, 'hcnB'); if (p) RtlZeroMemory(p, 300); return p;
    case 10: return IoAllocateIrp(1, FALSE);
    case 11: IoInitializeIrp(Page, IoSizeOfIrp(1), 1); return Page;
    case 12: p = IoAllocateMdl(Page, 2048, FALSE, FALSE, NULL); if (p) MmProbeAndLockPages(p, KernelMode, IoWriteAccess); return p;
    case 13: p = IoAllocateMdl(Page, 2048, FALSE, FALSE, NULL); if (p) MmBuildMdlForNonPagedPool(p); return p;
    case 14: return ExAllocatePoolZero(NonPagedPoolNx, 120, 'hcnB');
    case 15: p = ExAllocateFromNPagedLookasideList(&AbAsync); if (p) RtlZeroMemory(p, 120); return p;
    case 16: *Second = ExAllocatePoolUninitialized(NonPagedPoolNx, 100, 'hcnB'); return ExAllocatePoolZero(NonPagedPoolNx, 48, 'hcnB');
    case 17: p = ExAllocatePoolUninitialized(NonPagedPoolNx, 148, 'hcnB'); if (p) RtlZeroMemory(p, 48); return p;
    case 18: return ExAllocatePoolUninitialized(PagedPool, 620, 'hcnB');
    case 19: return ExAllocateFromPagedLookasideList(&AbScratch);
    case 20: return ExAllocatePoolZero(NonPagedPoolNx, 500, 'hcnB');
    case 21: p = ExAllocateFromNPagedLookasideList(&AbDisk); if (p) RtlZeroMemory(p, 500); return p;
    case 22: *Second = ExAllocatePoolUninitialized(NonPagedPoolNx, 65536, 'hcnB'); IoFreeMdl(IoAllocateMdl(*Second, 65536, FALSE, FALSE, NULL)); return ExAllocatePoolZero(NonPagedPoolNx, 40, 'hcnB');
    case 23: return ExAllocatePoolUninitialized(NonPagedPoolNx, 65536, 'hcnB');
    case 24: *Second = ExAllocatePoolUninitialized(NonPagedPoolNx, 2048, 'hcnB'); IoFreeWorkItem(IoAllocateWorkItem(global.FileSystemDeviceObject)); return ExAllocatePoolZero(NonPagedPoolNx, 2470, 'hcnB');
    }
    return NULL;
}

static VOID AbPut(ULONG Case, PVOID P, PVOID Second)
{
    if (Second) ExFreePool(Second);
    if (!P) return;
    switch (Case)
    {
    case 6: IoFreeWorkItem(P); break;
    case 8: ExFreeToNPagedLookasideList(&AbCtx, P); break;
    case 10: IoFreeIrp(P); break;
    case 11: break;
    case 12: MmUnlockPages(P); IoFreeMdl(P); break;
    case 13: IoFreeMdl(P); break;
    case 15: ExFreeToNPagedLookasideList(&AbAsync, P); break;
    case 19: ExFreeToPagedLookasideList(&AbScratch, P); break;
    case 21: ExFreeToNPagedLookasideList(&AbDisk, P); break;
    default: ExFreePool(P); break;
    }
}

static VOID AbThread(PVOID Context)
{
    PVOID live[AB_LIVE] = { 0 }, second[AB_LIVE] = { 0 };
    const ULONG which = AbCase;
    LARGE_INTEGER f, a, b;
    PVOID page = ExAllocatePoolZero(NonPagedPoolNx, PAGE_SIZE, 'hcnB');

    InterlockedIncrement(&AbReady);
    KeWaitForSingleObject(&AbGo, Executive, KernelMode, FALSE, NULL);

    for (ULONG i = 0; i < AB_LIVE * 64; ++i) { const ULONG s = i % AB_LIVE; AbPut(which, live[s], second[s]); second[s] = NULL; live[s] = AbGet(which, page, &second[s]); }
    a = KeQueryPerformanceCounter(&f);
    for (ULONG i = 0; i < AB_N; ++i) { const ULONG s = i % AB_LIVE; AbPut(which, live[s], second[s]); second[s] = NULL; live[s] = AbGet(which, page, &second[s]); }
    b = KeQueryPerformanceCounter(NULL);
    for (ULONG s = 0; s < AB_LIVE; ++s) AbPut(which, live[s], second[s]);

    ExFreePool(page);
    *C_CAST(PLONG64, Context) = (b.QuadPart - a.QuadPart) * 1000000000 / f.QuadPart / AB_N;
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID AllocBench(PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING sub = RTL_CONSTANT_STRING(L"\\AllocBench");
    UNICODE_STRING path = { 0, C_CAST(USHORT, RegistryPath->Length + sub.Length + sizeof(WCHAR)), NULL };
    path.Buffer = ExAllocatePoolZero(PagedPool, path.MaximumLength, 'hcnB');
    RtlCopyUnicodeString(&path, RegistryPath);
    RtlAppendUnicodeStringToString(&path, &sub);
    RtlCreateRegistryKey(RTL_REGISTRY_ABSOLUTE, path.Buffer);

    ExInitializeNPagedLookasideList(&AbCtx, NULL, NULL, POOL_NX_ALLOCATION, 4080, 'hcnB', 0);
    ExInitializeNPagedLookasideList(&AbAsync, NULL, NULL, POOL_NX_ALLOCATION, 120, 'hcnB', 0);
    ExInitializeNPagedLookasideList(&AbDisk, NULL, NULL, POOL_NX_ALLOCATION, 500, 'hcnB', 0);
    ExInitializePagedLookasideList(&AbScratch, NULL, NULL, 0, 620, 'hcnB', 0);
    KeInitializeEvent(&AbGo, NotificationEvent, FALSE);

    for (ULONG round = 0; round < 5; ++round)
    for (ULONG threads = 1; threads <= 3; threads += 2)
    for (AbCase = 0; AbCase < AB_CASES; ++AbCase)
    {
        LONG64 ns[3] = { 0 };
        PVOID objects[3];
        HANDLE handle;

        KeClearEvent(&AbGo);
        AbReady = 0;

        for (ULONG t = 0; t < threads; ++t)
        {
            PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL, AbThread, &ns[t]);
            ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &objects[t], NULL);
            ZwClose(handle);
        }

        LARGE_INTEGER ms = { .QuadPart = -10000 };
        while (AbReady != C_CAST(LONG, threads)) KeDelayExecutionThread(KernelMode, FALSE, &ms);
        KeSetEvent(&AbGo, 0, FALSE);

        for (ULONG t = 0; t < threads; ++t) { KeWaitForSingleObject(objects[t], Executive, KernelMode, FALSE, NULL); ObDereferenceObject(objects[t]); }

        WCHAR name[64], value[64];
        RtlStringCbPrintfW(name, sizeof(name), L"%hs t%lu r%lu", AbNames[AbCase], threads, round);
        RtlStringCbPrintfW(value, sizeof(value), L"%I64d", (ns[0] + ns[1] + ns[2]) / threads);
        RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, path.Buffer, name, REG_SZ, value, C_CAST(ULONG, (wcslen(value) + 1) * sizeof(WCHAR)));
    }

    ExDeleteNPagedLookasideList(&AbCtx);
    ExDeleteNPagedLookasideList(&AbAsync);
    ExDeleteNPagedLookasideList(&AbDisk);
    ExDeletePagedLookasideList(&AbScratch);
    ExFreePool(path.Buffer);
}
#endif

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
    DriverObject->MajorFunction[IRP_MJ_QUERY_INFORMATION] = BlorgQueryInformation;
    DriverObject->MajorFunction[IRP_MJ_SET_INFORMATION] = BlorgSetInformation;
    DriverObject->MajorFunction[IRP_MJ_QUERY_EA] = BlorgQueryEa;
    DriverObject->MajorFunction[IRP_MJ_FLUSH_BUFFERS] = BlorgFlushBuffers;
    DriverObject->MajorFunction[IRP_MJ_QUERY_VOLUME_INFORMATION] = BlorgQueryVolumeInformation;
    DriverObject->MajorFunction[IRP_MJ_DIRECTORY_CONTROL] = BlorgDirectoryControl;
    DriverObject->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL] = BlorgFileSystemControl;
    DriverObject->MajorFunction[IRP_MJ_LOCK_CONTROL] = BlorgLockControl;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = BlorgDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = BlorgCleanup;
    DriverObject->MajorFunction[IRP_MJ_QUERY_SECURITY] = BlorgQuerySecurity;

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

    NTSTATUS result = BlorgInitialiseHttpClient();

    if (!NT_SUCCESS(result))
    {
        BlorgStatisticsCleanup();
        BlorgTlsGlobalCleanup();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    WCHAR diskCachePathBuffer[BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS];
    UNICODE_STRING diskCachePath = { 0, sizeof(diskCachePathBuffer), diskCachePathBuffer };

    result = DriverConfigure(RegistryPath, &diskCachePath);

    if (!NT_SUCCESS(result))
    {
        DriverTeardown();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    result = BlorgInitializeSecurityDescriptor();

    if (!NT_SUCCESS(result))
    {
        DriverTeardown();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    PDEVICE_OBJECT fileSystemDeviceObject;
    result = DriverCreateFileSystemDeviceObject(DriverObject, &fileSystemDeviceObject);

    if (!NT_SUCCESS(result))
    {
        DriverTeardown();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    ObReferenceObject(fileSystemDeviceObject);
    global.FileSystemDeviceObject = fileSystemDeviceObject;

    PDEVICE_OBJECT diskDeviceObject;
    result = DriverCreateDiskDeviceObject(DriverObject, &diskDeviceObject);

    if (!NT_SUCCESS(result))
    {
        DriverTeardown();
        return STATUS_FAILED_DRIVER_ENTRY;
    }

    ObReferenceObject(diskDeviceObject);
    global.DiskDeviceObject = diskDeviceObject;

#ifndef BLORGFS_SANDBOX_BUILD
    AllocBench(RegistryPath);
#endif

    BlorgDiskCacheInitialize(&diskCachePath, global.DiskCacheMb);

    BlorgPrewarmSocketPool(
        C_CAST(const SOCKADDR*, &global.RemoteAddress),
        BLORGFS_SOCKET_PREWARM_COUNT);

    UNICODE_STRING diskDeviceName = RTL_CONSTANT_STRING(BLORGFS_DDO_STRING);
    result = DriverNotifyMountManagerVolumeArrival(&diskDeviceName);

    if (!NT_SUCCESS(result))
    {
        BLORGFS_LOG("DriverEntry() - mount manager volume-arrival notification failed: 0x%X\n", result);
    }

    return STATUS_SUCCESS;
}
