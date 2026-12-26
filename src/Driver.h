#pragma once

#ifdef BLORGFS_SANDBOX_BUILD
#include "SandboxPrelude.h"
#else
#include <ntifs.h>
#include <ntstrsafe.h>
#include <wdmsec.h>
#include <wsk.h>
#include <usermode_accessors.h>
#endif

#include <limits.h>
#define C_CAST(T, expr) ((T)(expr))

#define BLORGFS_REG_TAG 'GRBT'

#ifdef __cplusplus
#define BLORGFS_COMMON_CONTEXT_BASE : COMMON_CONTEXT
#define BLORGFS_COMMON_CONTEXT_MEMBER
#else
#define BLORGFS_COMMON_CONTEXT_BASE
#define BLORGFS_COMMON_CONTEXT_MEMBER COMMON_CONTEXT DUMMYSTRUCTNAME;
#endif

#define CACHE_LINE_SIZE 64

#include "Tls.h"

#define READ_AHEAD_GRANULARITY (PAGE_SIZE * 32)

#define READ_AHEAD_MAX_GRANULARITY (PAGE_SIZE * 512)

#define READ_FAIR_BUDGET (PAGE_SIZE * 512)

#define READ_FAIR_MAX_FETCHES 32

#define SUBTREE_ENTRIES 2048u

#include "Structs.h"
#include "DiskCache.h"
#include "Util.h"
#include "Client.h"
#include "ChangeFeed.h"
#include "Statistics.h"
#include "CacheManager.h"
#include "FspWorkQueue.h"

#define BLORGFS_FSDO_STRING  L"\\BlorgFS"
#define BLORGFS_FSDO_DEVICE_SDDL_STRING L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;WD)"

#define BLORGFS_VDO_STRING  L"\\Device\\BlorgVolume"

#define BLORGFS_VDO_DEVICE_SDDL_STRING L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGX;;;WD)"

#define BLORGFS_DDO_STRING  L"\\Device\\BlorgDrive"

#define BLORGFS_DDO_DEVICE_SDDL_STRING L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGX;;;WD)"
#define BLORGFS_DOS_DRIVELETTER_FORMAT_STRING L"\\DosDevices\\%C:"

#define BLORGFS_REG_HOST_MAX_CHARS 128
#define BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS 260
#define BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES (BLORGFS_REG_HOST_MAX_CHARS + 8)

// GetDiskFreeSpace callers divide by the product.
#define BLORGFS_DISK_BYTES_PER_SECTOR 512ULL
#define BLORGFS_SECTORS_PER_ALLOCATION_UNIT (PAGE_SIZE / BLORGFS_DISK_BYTES_PER_SECTOR)

#ifdef DBG

#define BLORGFS_PRINT(...)                                                     \
do                                                                             \
{                                                                              \
    if (global.LogLevel >= 1)                                                 \
    {                                                                          \
        DbgPrintEx(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL, "BLORGFS: " __VA_ARGS__); \
    }                                                                          \
} while(0)

#define BLORGFS_LOG(...)                                                       \
do                                                                             \
{                                                                              \
    DbgPrintEx(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL, "BLORGFS: " __VA_ARGS__); \
} while(0)

#else

#define BLORGFS_PRINT(...)
#define BLORGFS_LOG(...)

#endif

_Dispatch_type_(IRP_MJ_CREATE)                   DRIVER_DISPATCH BlorgCreate;

VOID BlorgCountCreate(NTSTATUS Status);

_Dispatch_type_(IRP_MJ_CLOSE)                    DRIVER_DISPATCH BlorgClose;
_Dispatch_type_(IRP_MJ_READ)                     DRIVER_DISPATCH BlorgRead;

BOOLEAN BlorgFastIoRead(
    PFILE_OBJECT FileObject,
    PLARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN Wait,
    ULONG LockKey,
    PVOID Buffer,
    PIO_STATUS_BLOCK IoStatus,
    PDEVICE_OBJECT DeviceObject);

VOID BlorgReadInit(VOID);

ULONG BlorgReadFetchesInFlight(VOID);

_Dispatch_type_(IRP_MJ_WRITE)                    DRIVER_DISPATCH BlorgWrite;
_Dispatch_type_(IRP_MJ_QUERY_INFORMATION)        DRIVER_DISPATCH BlorgQueryInformation;
_Dispatch_type_(IRP_MJ_SET_INFORMATION)          DRIVER_DISPATCH BlorgSetInformation;
_Dispatch_type_(IRP_MJ_QUERY_EA)                 DRIVER_DISPATCH BlorgQueryEa;
_Dispatch_type_(IRP_MJ_SET_EA)                   DRIVER_DISPATCH BlorgSetEa;
_Dispatch_type_(IRP_MJ_FLUSH_BUFFERS)            DRIVER_DISPATCH BlorgFlushBuffers;
_Dispatch_type_(IRP_MJ_QUERY_VOLUME_INFORMATION) DRIVER_DISPATCH BlorgQueryVolumeInformation;
_Dispatch_type_(IRP_MJ_SET_VOLUME_INFORMATION)   DRIVER_DISPATCH BlorgSetVolumeInformation;
_Dispatch_type_(IRP_MJ_DIRECTORY_CONTROL)        DRIVER_DISPATCH BlorgDirectoryControl;
_Dispatch_type_(IRP_MJ_FILE_SYSTEM_CONTROL)      DRIVER_DISPATCH BlorgFileSystemControl;
_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)           DRIVER_DISPATCH BlorgDeviceControl;

_Dispatch_type_(IRP_MJ_SHUTDOWN)                 DRIVER_DISPATCH BlorgShutdown;
_Dispatch_type_(IRP_MJ_LOCK_CONTROL)             DRIVER_DISPATCH BlorgLockControl;
_Dispatch_type_(IRP_MJ_CLEANUP)                  DRIVER_DISPATCH BlorgCleanup;

_Dispatch_type_(IRP_MJ_QUERY_SECURITY)           DRIVER_DISPATCH BlorgQuerySecurity;
_Dispatch_type_(IRP_MJ_SET_SECURITY)             DRIVER_DISPATCH BlorgSetSecurity;

NTSTATUS BlorgInitializeSecurityDescriptor(VOID);
VOID BlorgFreeSecurityDescriptor(VOID);

NTSTATUS BlorgCreateVolumeDeviceObject(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT* VolumeDeviceObject);

extern struct GLOBAL
{
    PDRIVER_OBJECT DriverObject;
    PDEVICE_OBJECT FileSystemDeviceObject;
    PDEVICE_OBJECT DiskDeviceObject;

    PDEVICE_OBJECT VolumeDeviceObject;
    PADDRINFOEXW   RemoteAddressInfo;
    PSTR RemoteHostAnsi;

    PSTR RemoteHostSniAnsi;

    CACHE_MANAGER_CALLBACKS CacheManagerCallbacks;
    PVOID LazyWriteThread;

    ULONG ReadAheadGranularity;

    BOOLEAN ReadAheadSlackGrowth;

    BOOLEAN ReadAheadAdapt;

    BOOLEAN ChangeFeed;

    volatile BOOLEAN TlsEnabled;

    ULONG ReadAheadMaxGranularity;

    ULONG ReadFairBudget;

    PSECURITY_DESCRIPTOR FileSecurityDescriptor;

    LONG ChangeFeedLive;

    ULONG SubtreeEntries;

    ULONG DiskCacheMb;

#ifdef DBG
    ULONG LogLevel;
#endif
} global;

// By pointer, never through the extension: a mount can offer another driver's
// device.
typedef enum _BLORGFS_DEVICE_KIND
{
    BlorgDeviceUnknown = 0,
    BlorgDeviceVolume,
    BlorgDeviceDisk,
    BlorgDeviceFileSystem
} BLORGFS_DEVICE_KIND;

inline BLORGFS_DEVICE_KIND BlorgDeviceKind(const DEVICE_OBJECT* DeviceObject)
{
    if (!DeviceObject)
    {
        return BlorgDeviceUnknown;
    }

    if (DeviceObject == global.VolumeDeviceObject)
    {
        return BlorgDeviceVolume;
    }

    if (DeviceObject == global.DiskDeviceObject)
    {
        return BlorgDeviceDisk;
    }

    if (DeviceObject == global.FileSystemDeviceObject)
    {
        return BlorgDeviceFileSystem;
    }

    return BlorgDeviceUnknown;
}
