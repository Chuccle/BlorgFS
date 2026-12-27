#pragma once

#ifdef __cplusplus
extern "C" {
#endif

VOID KdBreakPoint(VOID);

VOID ShimForceNextOplockCheck(NTSTATUS Status);
VOID ShimForceNextOplockRequestExclusive(VOID);
VOID ShimForceNextCcCopyReadMiss(VOID);
VOID ShimSetNextCcCopyReadInformation(ULONG Information);
VOID ShimSetCcCopyReadTicks(LONG64 Ticks);

LONG ShimCachePurges(VOID);
VOID ShimRefuseNextCachePurge(VOID);

ULONG ShimReadAheadGranularity(PFILE_OBJECT F);
VOID ShimReadAheadGranularityReset(VOID);
LONG ShimReadAheadGranularitySets(VOID);

BOOLEAN ExIsResourceAcquiredExclusiveLite(PERESOURCE Resource);
VOID ExConvertExclusiveToSharedLite(PERESOURCE Resource);

VOID IoAcquireVpbSpinLock(PKIRQL Irql);
VOID IoReleaseVpbSpinLock(KIRQL Irql);

VOID ObReferenceObject(PVOID Object);
VOID ObDereferenceObject(PVOID Object);

PVOID KeGetCurrentThread(VOID);
LONG KeSetBasePriorityThread(PVOID Thread, LONG Priority);
ULONG KeGetCurrentProcessorIndex(VOID);
ULONG KeQueryActiveProcessorCountEx(USHORT Group);
ULONG KeQueryMaximumProcessorCountEx(USHORT Group);
ULONG64 KeQueryInterruptTime(VOID);
VOID ShimAdvanceInterruptTime(ULONG64 Ticks100ns);

NTSTATUS KeWaitForMultipleObjects(
    ULONG Count, PVOID Object[], WAIT_TYPE WaitType, KWAIT_REASON WaitReason,
    KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout, PVOID WaitBlockArray);

#define OBJ_KERNEL_HANDLE    0x00000200L

typedef struct _OBJECT_ATTRIBUTES
{
    ULONG Length;
    HANDLE RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} OBJECT_ATTRIBUTES, * POBJECT_ATTRIBUTES;

#define InitializeObjectAttributes(p, n, a, r, s) \
    { \
        (p)->Length = sizeof(OBJECT_ATTRIBUTES); \
        (p)->RootDirectory = (r); \
        (p)->Attributes = (a); \
        (p)->ObjectName = (n); \
        (p)->SecurityDescriptor = (s); \
        (p)->SecurityQualityOfService = NULL; \
    }

NTSTATUS PsCreateSystemThread(PHANDLE ThreadHandle, ULONG Access, POBJECT_ATTRIBUTES ObjectAttributes,
    HANDLE ProcessHandle, PVOID ClientId, PVOID StartRoutine, PVOID StartContext);
extern ULONG ShimSystemThreadAttributes;
NTSTATUS PsTerminateSystemThread(NTSTATUS ExitStatus);

NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK Access, POBJECT_TYPE Type,
    KPROCESSOR_MODE Mode, PVOID* Object, PVOID HandleInformation);
NTSTATUS ZwClose(HANDLE Handle);

NTSTATUS BlorgCreateVolumeDeviceObject(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT* VolumeDeviceObject);

NTSTATUS RtlCreateSecurityDescriptor(PVOID Descriptor, ULONG Revision);
NTSTATUS RtlSetDaclSecurityDescriptor(PVOID Descriptor, BOOLEAN DaclPresent, PVOID Dacl, BOOLEAN Defaulted);
NTSTATUS RtlSetOwnerSecurityDescriptor(PVOID Descriptor, PSID Owner, BOOLEAN Defaulted);
NTSTATUS RtlSetGroupSecurityDescriptor(PVOID Descriptor, PSID Group, BOOLEAN Defaulted);
NTSTATUS RtlAbsoluteToSelfRelativeSD(PVOID Absolute, PVOID SelfRelative, PULONG Length);
NTSTATUS SeQuerySecurityDescriptorInfo(PULONG Information, PVOID Descriptor, PULONG Length, PVOID* ObjectsSecurityDescriptor);
VOID ShimSetSecurityDescriptorLength(ULONG Length);

VOID RtlInitUnicodeString(PUNICODE_STRING Destination, PCWSTR Source);
BOOLEAN RtlPrefixUnicodeString(PCUNICODE_STRING Prefix, PCUNICODE_STRING String, BOOLEAN IgnoreCase);
NTSTATUS RtlUpcaseUnicodeString(PUNICODE_STRING Destination, PCUNICODE_STRING Source, BOOLEAN Allocate);

NTSTATUS FsRtlCheckOplock(POPLOCK Oplock, PIRP Irp, PVOID Context, PVOID Waiter, PVOID Prepost);
BOOLEAN FsRtlOplockIsFastIoPossible(POPLOCK Oplock);
BOOLEAN FsRtlOplockIsSharedRequest(PIRP Irp);
NTSTATUS FsRtlOplockBreakH(POPLOCK Oplock, PIRP Irp, ULONG Flags, PVOID Context, PVOID Callback, PVOID Prepost);
BOOLEAN FsRtlFastUnlockAll(PFILE_LOCK FileLock, PFILE_OBJECT FileObject, PEPROCESS Process, PVOID Context);
BOOLEAN FsRtlCheckLockForReadAccess(PFILE_LOCK FileLock, PIRP Irp);
VOID FsRtlNotifyCleanup(PNOTIFY_SYNC Sync, PLIST_ENTRY List, PVOID Context);
VOID FsRtlNotifyFullChangeDirectory(
    PNOTIFY_SYNC Sync, PLIST_ENTRY List, PVOID Context, PSTRING FullName,
    BOOLEAN WatchTree, BOOLEAN IgnoreBuffer, ULONG Filter, PIRP Irp,
    PVOID TraverseCallback, PVOID SubjectContext);
VOID FsRtlNotifyFullReportChange(
    PNOTIFY_SYNC Sync, PLIST_ENTRY List, PSTRING FullTargetName, USHORT TargetNameOffset,
    PSTRING StreamName, PSTRING NormalizedParentName, ULONG FilterMatch, ULONG Action,
    PVOID TargetContext);
BOOLEAN FsRtlIsNameInExpression(PUNICODE_STRING Expression, PUNICODE_STRING Name, BOOLEAN IgnoreCase, PWCH Upcase);

typedef struct _SHIM_NOTIFY_REPORT
{
    WCHAR  Path[260];
    USHORT PathLength;
    USHORT NameOffset;
    ULONG  Filter;
    ULONG  Action;
} SHIM_NOTIFY_REPORT;

ULONG ShimNotifyReportCount(VOID);
const SHIM_NOTIFY_REPORT* ShimNotifyReport(ULONG Index);
VOID ShimNotifyReportsReset(VOID);
BOOLEAN FsRtlAreNamesEqual(PCUNICODE_STRING A, PCUNICODE_STRING B, BOOLEAN IgnoreCase, PCWCH Upcase);

VOID CcInitializeCacheMap(PFILE_OBJECT F, PCC_FILE_SIZES Sizes, BOOLEAN PinAccess, PCACHE_MANAGER_CALLBACKS Callbacks, PVOID Context);
BOOLEAN CcUninitializeCacheMap(PFILE_OBJECT F, PLARGE_INTEGER TruncateSize, PVOID Event);
VOID CcSetReadAheadGranularity(PFILE_OBJECT F, ULONG Granularity);
BOOLEAN CcPurgeCacheSection(PSECTION_OBJECT_POINTERS Sections, PLARGE_INTEGER Offset, ULONG Length, ULONG Flags);
VOID CcSetFileSizes(PFILE_OBJECT F, PCC_FILE_SIZES Sizes);
BOOLEAN MmFlushImageSection(PSECTION_OBJECT_POINTERS Sections, MMFLUSH_TYPE FlushType);

VOID CcSetAdditionalCacheAttributes(PFILE_OBJECT F, BOOLEAN DisableReadAhead, BOOLEAN DisableWriteBehind);
BOOLEAN CcCopyReadEx(PFILE_OBJECT F, PLARGE_INTEGER Offset, ULONG Length, BOOLEAN Wait, PVOID Buffer, PIO_STATUS_BLOCK Status, PETHREAD Thread);
BOOLEAN FsRtlCopyRead(PFILE_OBJECT F, PLARGE_INTEGER Offset, ULONG Length, BOOLEAN Wait, ULONG LockKey, PVOID Buffer, PIO_STATUS_BLOCK Status, PDEVICE_OBJECT Device);
VOID CcMdlRead(PFILE_OBJECT F, PLARGE_INTEGER Offset, ULONG Length, PMDL* Mdl, PIO_STATUS_BLOCK Status);
VOID CcFlushCache(PVOID SectionPointer, PLARGE_INTEGER Offset, ULONG Length, PIO_STATUS_BLOCK Status);

VOID IoSetShareAccess(ACCESS_MASK Desired, ULONG Share, PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess);
NTSTATUS IoCheckShareAccess(ACCESS_MASK Desired, ULONG Share, PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess, BOOLEAN Update);
VOID IoRemoveShareAccess(PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess);
BOOLEAN IoIsOperationSynchronous(PIRP Irp);
PEPROCESS IoGetRequestorProcess(PIRP Irp);

#ifdef __cplusplus
}
#endif
