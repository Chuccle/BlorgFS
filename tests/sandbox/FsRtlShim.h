#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _SECTION_OBJECT_POINTERS
{
    PVOID DataSectionObject;
    PVOID SharedCacheMap;
    PVOID ImageSectionObject;
    PVOID Reserved;
} SECTION_OBJECT_POINTERS, * PSECTION_OBJECT_POINTERS;

typedef enum _MMFLUSH_TYPE
{
    MmFlushForDelete,
    MmFlushForWrite
} MMFLUSH_TYPE;

#define UNINITIALIZE_CACHE_MAPS 1

#define CcIsFileCached(FO) (((FO)->SectionObjectPointer != NULL) && \
    (((PSECTION_OBJECT_POINTERS)(FO)->SectionObjectPointer)->SharedCacheMap != NULL))

typedef enum _FAST_IO_POSSIBLE
{
    FastIoIsNotPossible = 0,
    FastIoIsPossible,
    FastIoIsQuestionable
} FAST_IO_POSSIBLE;

typedef struct _OPLOCK { PVOID Opaque[4]; } OPLOCK, * POPLOCK;

typedef struct _FILE_LOCK
{
    BOOLEAN FastIoIsQuestionable;
    ULONG   Count;
    struct
    {
        PFILE_OBJECT Owner;
        LONGLONG     Start;
        LONGLONG     End;
        BOOLEAN      Exclusive;
    } Held[2];
} FILE_LOCK, * PFILE_LOCK;

#define FsRtlAreThereCurrentFileLocks(FL) ((FL)->FastIoIsQuestionable)

typedef struct _SHARE_ACCESS
{
    ULONG OpenCount;
    ULONG Readers;
    ULONG Writers;
    ULONG Deleters;
    ULONG SharedRead;
    ULONG SharedWrite;
    ULONG SharedDelete;
} SHARE_ACCESS, * PSHARE_ACCESS;

typedef struct _FSRTL_ADVANCED_FCB_HEADER
{
    CSHORT NodeTypeCode;
    CSHORT NodeByteSize;
    UCHAR Flags;
    UCHAR IsFastIoPossible;
    UCHAR Flags2;
    UCHAR Reserved;
    ULONG Reserved2;

    PERESOURCE Resource;
    PERESOURCE PagingIoResource;

    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER FileSize;
    LARGE_INTEGER ValidDataLength;

    PFAST_MUTEX FastMutex;
    LIST_ENTRY FilterContexts;
    OPLOCK Oplock;
} FSRTL_ADVANCED_FCB_HEADER, * PFSRTL_ADVANCED_FCB_HEADER;

typedef struct _NOTIFY_SYNC NOTIFY_SYNC, * PNOTIFY_SYNC;

VOID FsRtlSetupAdvancedHeader(PVOID Header, PFAST_MUTEX FastMutex);
VOID FsRtlTeardownPerStreamContexts(PFSRTL_ADVANCED_FCB_HEADER Header);
VOID FsRtlInitializeFileLock(PFILE_LOCK FileLock, PVOID CompleteLockRoutine, PVOID UnlockRoutine);
VOID FsRtlUninitializeFileLock(PFILE_LOCK FileLock);
VOID FsRtlInitializeOplock(POPLOCK Oplock);
VOID FsRtlUninitializeOplock(POPLOCK Oplock);

NTSTATUS FsRtlOplockFsctrl(POPLOCK Oplock, PIRP Irp, ULONG OpenCount);
ULONG ShimLastOplockOpenCount(VOID);

BOOLEAN ShimOplockGranted(VOID);
VOID ShimBreakGrantedOplock(VOID);

BOOLEAN FsRtlCheckLockForOplockRequest(PFILE_LOCK FileLock, PLARGE_INTEGER AllocationSize);

NTSTATUS FsRtlProcessFileLock(PFILE_LOCK FileLock, PIRP Irp, PVOID Context);
BOOLEAN FsRtlCheckLockForReadAccess(PFILE_LOCK FileLock, PIRP Irp);
BOOLEAN FsRtlFastUnlockAll(PFILE_LOCK FileLock, PFILE_OBJECT FileObject, PEPROCESS Process, PVOID Context);

BOOLEAN FsRtlFastCheckLockForRead(
    PFILE_LOCK FileLock, PLARGE_INTEGER FileOffset, PLARGE_INTEGER Length,
    ULONG Key, PFILE_OBJECT FileObject, PVOID ProcessId);

NTSTATUS FsRtlDissectName(UNICODE_STRING Path, PUNICODE_STRING FirstName, PUNICODE_STRING RemainingName);

struct _DEVICE_OBJECT;

struct _DEVICE_OBJECT* StructsModelCreateVolume(VOID);
VOID StructsModelDestroyVolume(struct _DEVICE_OBJECT* VolumeDeviceObject);

#ifdef __cplusplus
}
#endif
