#pragma once

//
// Prototypes for everything DispatchModel.c implements.
//
// This header is included last, after NtShim, FsRtlShim, IoShim and
// FileInfoShim, because these signatures draw types from all of them --
// PCC_FILE_SIZES, PSHARE_ACCESS, PETHREAD, PIO_STATUS_BLOCK. Declaring
// them earlier is what produced "syntax error: identifier
// 'PCC_FILE_SIZES'".
//
// They matter beyond tidiness: without a prototype MSVC assumes "extern
// int", so a function returning a pointer or a 64-bit value has its result
// silently truncated to 32 bits, and the dispatch file calling it gets a
// wrong answer rather than a build error.
//

#ifdef __cplusplus
extern "C" {
#endif

//
// Implemented by DispatchModel.c. Declared here so the dispatch files get
// real prototypes: without them MSVC assumes "extern int", and a function
// returning a pointer or a 64-bit value silently truncates.
//

typedef BOOLEAN ASYNC_READ_COMPLETION_CALLBACK(PVOID Context);
typedef ASYNC_READ_COMPLETION_CALLBACK* PASYNC_READ_COMPLETION_CALLBACK;

typedef struct _CC_ASYNC_READ_CONTEXT
{
    PASYNC_READ_COMPLETION_CALLBACK CompletionRoutine;
    PVOID Context;
    PMDL Mdl;
    KPROCESSOR_MODE RequestorMode;
    ULONG NestingLevel;
} CC_ASYNC_READ_CONTEXT, * PCC_ASYNC_READ_CONTEXT;

BOOLEAN CcAsyncCopyRead(PFILE_OBJECT FileObject, PLARGE_INTEGER FileOffset, ULONG Length, BOOLEAN Wait,
    PVOID Buffer, PIO_STATUS_BLOCK IoStatus, PETHREAD IoIssuerThread, PCC_ASYNC_READ_CONTEXT AsyncReadContext);

//
// What the next CcAsyncCopyRead does. Pended, the default, is a miss: the
// callback runs from ShimDrainWorkItems, as from one of Cc's own threads.
//
typedef enum _SHIM_CC_ASYNC
{
    ShimCcAsyncPends,
    ShimCcAsyncRefuses,
    ShimCcAsyncRaises
} SHIM_CC_ASYNC;

//
// Controls for the two branches DispatchModel.c's default stubs made
// structurally unreachable: the oplock-pending path (Create.c x3, Read.c)
// and the cached read that misses (Read.c). See DispatchModel.c for why each
// mattered.
//
VOID ShimForceNextOplockCheck(NTSTATUS Status);
VOID ShimForceNextOplockHandleBreak(NTSTATUS Status);
BOOLEAN ShimOplockParked(VOID);
VOID ShimAcknowledgeOplockBreak(VOID);
VOID ShimForceNextOplockRequestExclusive(VOID);
VOID ShimRefuseNextOplockRequest(VOID);
VOID ShimForceNextCcCopyReadMiss(VOID);
VOID ShimForceNextCcAsyncCopyRead(SHIM_CC_ASYNC How, NTSTATUS Status);

// Takes back a miss or an asynchronous outcome that no read used up.
VOID ShimClearCcMisses(VOID);
VOID ShimSetNextCcCopyReadInformation(ULONG Information);
VOID ShimSetCcCopyReadTicks(LONG64 Ticks);

//
// What a reopened FCB's refresh asked of Cc and Mm (Create.c
// CreateFcbRefresh): how many purges were attempted, and a switch that
// makes the next one fail the way a user-mapped view makes the real one
// fail.
//
LONG ShimCachePurges(VOID);
VOID ShimRefuseNextCachePurge(VOID);

//
// The read-ahead granule the driver last told Cc on a file object
// (CcSetReadAheadGranularity), zero if it never did, and a reset that
// forgets every file object a test read through; and how many times the
// driver has told Cc a granule at all.
//
ULONG ShimReadAheadGranularity(PFILE_OBJECT F);
VOID ShimReadAheadGranularityReset(VOID);
LONG ShimReadAheadGranularitySets(VOID);

VOID ExConvertExclusiveToSharedLite(PERESOURCE Resource);

VOID IoAcquireVpbSpinLock(PKIRQL Irql);
VOID IoReleaseVpbSpinLock(KIRQL Irql);

VOID ObReferenceObject(PVOID Object);
VOID ObDereferenceObject(PVOID Object);

ULONG64 KeQueryInterruptTime(VOID);
VOID ShimAdvanceInterruptTime(ULONG64 Ticks100ns);

#define OBJ_KERNEL_HANDLE    0x00000200L

typedef VOID KSTART_ROUTINE(PVOID StartContext);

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

//
// Starts nothing; the thread handle comes back NULL. ShimSystemThreadAttributes
// keeps the attributes of the last call, 0 for none, so a test can check a
// thread's handle was asked for as a kernel handle.
//
NTSTATUS PsCreateSystemThread(PHANDLE ThreadHandle, ULONG Access, POBJECT_ATTRIBUTES ObjectAttributes,
    HANDLE ProcessHandle, PVOID ClientId, KSTART_ROUTINE* StartRoutine, PVOID StartContext);
extern ULONG ShimSystemThreadAttributes;

//
// Whether anything has taken a reference to the system thread by its handle,
// as a stop does before it waits for it.
//
BOOLEAN ShimSystemThreadReferenced(VOID);
NTSTATUS PsTerminateSystemThread(NTSTATUS ExitStatus);

NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK Access, POBJECT_TYPE Type,
    KPROCESSOR_MODE Mode, PVOID* Object, PVOID HandleInformation);
NTSTATUS ZwClose(HANDLE Handle);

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

typedef VOID (*POPLOCK_WAIT_COMPLETE_ROUTINE)(PVOID Context, PIRP Irp);
typedef VOID (*POPLOCK_FS_PREPOST_IRP)(PVOID Context, PIRP Irp);

NTSTATUS FsRtlCheckOplock(POPLOCK Oplock, PIRP Irp, PVOID Context, POPLOCK_WAIT_COMPLETE_ROUTINE CompletionRoutine, POPLOCK_FS_PREPOST_IRP PostIrpRoutine);
BOOLEAN FsRtlOplockIsFastIoPossible(POPLOCK Oplock);
BOOLEAN FsRtlOplockIsSharedRequest(PIRP Irp);
NTSTATUS FsRtlOplockBreakH(POPLOCK Oplock, PIRP Irp, ULONG Flags, PVOID Context, POPLOCK_WAIT_COMPLETE_ROUTINE CompletionRoutine, POPLOCK_FS_PREPOST_IRP PostIrpRoutine);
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

//
// What FsRtlNotifyFullReportChange was asked to report, oldest first, so a
// test can assert on the directory a change was reported into and how. The
// path is copied; ShimNotifyReportsReset forgets them all.
//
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
BOOLEAN FsRtlDoesNameContainWildCards(PUNICODE_STRING Name);
BOOLEAN FsRtlAreNamesEqual(PCUNICODE_STRING A, PCUNICODE_STRING B, BOOLEAN IgnoreCase, PCWCH Upcase);

VOID CcInitializeCacheMap(PFILE_OBJECT F, PCC_FILE_SIZES Sizes, BOOLEAN PinAccess, PCACHE_MANAGER_CALLBACKS Callbacks, PVOID Context);
BOOLEAN CcUninitializeCacheMap(PFILE_OBJECT F, PLARGE_INTEGER TruncateSize, PVOID Event);
VOID CcSetReadAheadGranularity(PFILE_OBJECT F, ULONG Granularity);
BOOLEAN CcPurgeCacheSection(PSECTION_OBJECT_POINTERS Sections, PLARGE_INTEGER Offset, ULONG Length, ULONG Flags);
VOID CcSetFileSizes(PFILE_OBJECT F, PCC_FILE_SIZES Sizes);
BOOLEAN MmFlushImageSection(PSECTION_OBJECT_POINTERS Sections, MMFLUSH_TYPE FlushType);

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
