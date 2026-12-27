#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"
#include "Scheduler.h"

VOID CcInitializeCacheMap(PFILE_OBJECT F, PCC_FILE_SIZES S, BOOLEAN P, PCACHE_MANAGER_CALLBACKS C, PVOID Ctx)
{
    (void)S; (void)P; (void)C; (void)Ctx;
    ShimMayRaise("CcInitializeCacheMap");
    KmSchedNoteAccess(&F->PrivateCacheMap, 1);
    F->PrivateCacheMap = F;
}

BOOLEAN CcUninitializeCacheMap(PFILE_OBJECT F, PLARGE_INTEGER T, PVOID E)
{
    (void)T; (void)E;
    KmSchedNoteAccess(&F->PrivateCacheMap, 1);
    F->PrivateCacheMap = NULL;
    return TRUE;
}

static VOID CcUseCacheMap(PFILE_OBJECT F, const char* Api)
{
    KmSchedNoteAccess(&F->PrivateCacheMap, 0);

    if (!F->PrivateCacheMap)
    {
        KmReportViolation(KmViolationLifetime, "%s on a file object with no cache map", Api);
    }
}

#define SHIM_READ_AHEAD_FILES 8

static struct
{
    PFILE_OBJECT FileObject;
    ULONG Granularity;
} ShimReadAheadGranules[SHIM_READ_AHEAD_FILES];

static volatile LONG ShimReadAheadGranularitySetCount = 0;

VOID CcSetReadAheadGranularity(PFILE_OBJECT F, ULONG G)
{
    InterlockedIncrement(&ShimReadAheadGranularitySetCount);

    CcUseCacheMap(F, "CcSetReadAheadGranularity");

    for (ULONG i = 0; i < SHIM_READ_AHEAD_FILES; ++i)
    {
        if (F == ShimReadAheadGranules[i].FileObject || NULL == ShimReadAheadGranules[i].FileObject)
        {
            ShimReadAheadGranules[i].FileObject = F;
            ShimReadAheadGranules[i].Granularity = G;
            return;
        }
    }
}

ULONG ShimReadAheadGranularity(PFILE_OBJECT F)
{
    for (ULONG i = 0; i < SHIM_READ_AHEAD_FILES; ++i)
    {
        if (F == ShimReadAheadGranules[i].FileObject)
        {
            return ShimReadAheadGranules[i].Granularity;
        }
    }

    return 0;
}

VOID ShimReadAheadGranularityReset(VOID)
{
    RtlZeroMemory(ShimReadAheadGranules, sizeof(ShimReadAheadGranules));
}

LONG ShimReadAheadGranularitySets(VOID)
{
    return InterlockedCompareExchange(&ShimReadAheadGranularitySetCount, 0, 0);
}

static volatile LONG CachePurges = 0;
static volatile LONG CachePurgeRefused = 0;

LONG ShimCachePurges(VOID)
{
    return InterlockedCompareExchange(&CachePurges, 0, 0);
}

VOID ShimRefuseNextCachePurge(VOID)
{
    InterlockedExchange(&CachePurgeRefused, 1);
}

static VOID (*CachePageInRoutine)(PVOID) = NULL;
static PVOID CachePageInContext = NULL;

VOID ShimSetCachePageInRoutine(VOID (*Routine)(PVOID), PVOID Context)
{
    CachePageInRoutine = Routine;
    CachePageInContext = Context;
}

static VOID CachePageIn(VOID)
{
    if (CachePageInRoutine)
    {
        CachePageInRoutine(CachePageInContext);
    }
}

static BOOLEAN SectionInUse = FALSE;

VOID ShimSetSectionInUse(BOOLEAN InUse)
{
    SectionInUse = InUse;
}

BOOLEAN CcPurgeCacheSection(PSECTION_OBJECT_POINTERS Sections, PLARGE_INTEGER O, ULONG L, ULONG Flags)
{
    (void)Sections; (void)O; (void)L;

    if (FlagOn(Flags, UNINITIALIZE_CACHE_MAPS))
    {
        KmReportViolation(KmViolationLifetime, "a purge took cache maps that reads of closed handles may be using");
    }

    InterlockedIncrement(&CachePurges);
    CachePageIn();
    return !SectionInUse && !InterlockedCompareExchange(&CachePurgeRefused, 0, 1);
}

VOID CcSetFileSizes(PFILE_OBJECT F, PCC_FILE_SIZES S)
{
    (void)F; (void)S;
    ShimMayRaise("CcSetFileSizes");
    CachePageIn();
}

BOOLEAN MmFlushImageSection(PSECTION_OBJECT_POINTERS Sections, MMFLUSH_TYPE FlushType)
{
    (void)Sections; (void)FlushType;
    return TRUE;
}

BOOLEAN MmCanFileBeTruncated(PSECTION_OBJECT_POINTERS Sections, PLARGE_INTEGER NewFileSize)
{
    (void)Sections; (void)NewFileSize;
    return !SectionInUse;
}

static volatile LONG CcCopyReadForceMiss = 0;

static volatile LONG CcCopyReadInformation = 0;

static volatile LONG64 CcCopyReadTicks = 0;

VOID ShimSetCcCopyReadTicks(LONG64 Ticks)
{
    InterlockedExchange64(&CcCopyReadTicks, Ticks);
}

VOID ShimForceNextCcCopyReadMiss(VOID)
{
    InterlockedExchange(&CcCopyReadForceMiss, 1);
}

VOID ShimSetNextCcCopyReadInformation(ULONG Information)
{
    InterlockedExchange(&CcCopyReadInformation, (LONG)Information);
}

static BOOLEAN CcCopy(BOOLEAN W, PIO_STATUS_BLOCK S)
{
    if (!W && InterlockedCompareExchange(&CcCopyReadForceMiss, 0, 1))
    {
        return FALSE;
    }

    if (S)
    {
        S->Status = STATUS_SUCCESS;
        S->Information = (ULONG)InterlockedExchange(&CcCopyReadInformation, 0);
    }

    ShimAdvancePerformanceCounter(InterlockedCompareExchange64(&CcCopyReadTicks, 0, 0));

    return TRUE;
}

BOOLEAN CcCopyReadEx(PFILE_OBJECT F, PLARGE_INTEGER O, ULONG L, BOOLEAN W, PVOID B, PIO_STATUS_BLOCK S, PETHREAD T)
{
    (void)O; (void)L; (void)B; (void)T;

    CcUseCacheMap(F, "CcCopyReadEx");

    return CcCopy(W, S);
}

static SHIM_CC_ASYNC CcAsyncNext = ShimCcAsyncPends;
static NTSTATUS CcAsyncStatus = STATUS_SUCCESS;

typedef struct _CC_ASYNC_PENDED
{
    PIO_WORKITEM WorkItem;
    PFILE_OBJECT FileObject;
    PCC_ASYNC_READ_CONTEXT Async;
    PIO_STATUS_BLOCK IoStatus;
    NTSTATUS Status;
    ULONG Length;
} CC_ASYNC_PENDED;

VOID ShimForceNextCcAsyncCopyRead(SHIM_CC_ASYNC How, NTSTATUS Status)
{
    CcAsyncNext = How;
    CcAsyncStatus = Status;
}

VOID ShimClearCcMisses(VOID)
{
    InterlockedExchange(&CcCopyReadForceMiss, 0);
    ShimForceNextCcAsyncCopyRead(ShimCcAsyncPends, STATUS_SUCCESS);
}

static VOID CcAsyncWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    (void)DeviceObject;

    const CC_ASYNC_PENDED pended = *(CC_ASYNC_PENDED*)Context;

    IoFreeWorkItem(pended.WorkItem);
    free(Context);

    CcUseCacheMap(pended.FileObject, "the cache manager finishing a CcAsyncCopyRead");

    // Measured: the kernel writes no status for a read that succeeds.
    if (!NT_SUCCESS(pended.Status))
    {
        pended.IoStatus->Status = pended.Status;
    }

    pended.IoStatus->Information = NT_SUCCESS(pended.Status) ? pended.Length : 0;
    pended.Async->CompletionRoutine(pended.Async->Context);
}

BOOLEAN CcAsyncCopyRead(PFILE_OBJECT F, PLARGE_INTEGER O, ULONG L, BOOLEAN W, PVOID B, PIO_STATUS_BLOCK S, PETHREAD T, PCC_ASYNC_READ_CONTEXT C)
{
    (void)O; (void)W; (void)B; (void)T;

    CcUseCacheMap(F, "CcAsyncCopyRead");

    const SHIM_CC_ASYNC how = CcAsyncNext;
    const NTSTATUS status = CcAsyncStatus;

    ShimForceNextCcAsyncCopyRead(ShimCcAsyncPends, STATUS_SUCCESS);

    if (ShimCcAsyncRaises == how)
    {
        RaiseException((DWORD)status, 0, 0, NULL);
    }

    if (ShimCcAsyncRefuses == how)
    {
        return FALSE;
    }

    CC_ASYNC_PENDED* pended = malloc(sizeof(*pended));

    pended->WorkItem = IoAllocateWorkItem(F->DeviceObject);
    pended->FileObject = F;
    pended->Async = C;
    pended->IoStatus = S;
    pended->Status = status;
    pended->Length = L;

    IoQueueWorkItem(pended->WorkItem, CcAsyncWorker, DelayedWorkQueue, pended);

    KmSchedAtomicYield();
    KmSchedNoteFootprint(S, sizeof(*S), 0);

    return TRUE;
}

BOOLEAN FsRtlCopyRead(
    PFILE_OBJECT FileObject,
    PLARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN Wait,
    ULONG LockKey,
    PVOID Buffer,
    PIO_STATUS_BLOCK IoStatus,
    PDEVICE_OBJECT DeviceObject)
{
    (void)Buffer;

    PFSRTL_ADVANCED_FCB_HEADER header = FileObject->FsContext;
    const PERESOURCE resource = header->Resource;
    BOOLEAN handled = FALSE;

    FsRtlEnterFileSystem();

    if (ExAcquireResourceSharedLite(resource, Wait))
    {
        KmSchedNoteAccess(&FileObject->PrivateCacheMap, 0);

        handled = (NULL != FileObject->PrivateCacheMap) &&
            (FastIoIsNotPossible != header->IsFastIoPossible) &&
            (FastIoIsPossible == header->IsFastIoPossible ||
                BlorgFastIoCheckIfPossible(FileObject, FileOffset, Length, Wait, LockKey, TRUE, IoStatus, DeviceObject)) &&
            CcCopy(Wait, IoStatus);
        ExReleaseResourceLite(resource);
    }

    FsRtlExitFileSystem();

    return handled;
}

VOID CcFlushCache(PVOID S, PLARGE_INTEGER O, ULONG L, PIO_STATUS_BLOCK St)
{
    (void)S; (void)O; (void)L;

    if (St)
    {
        St->Status = STATUS_SUCCESS;
    }
}

NTSTATUS IoCheckShareAccess(ACCESS_MASK Desired, ULONG Share, PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess, BOOLEAN Update)
{
    const BOOLEAN wantsRead = (BOOLEAN)((Desired & (FILE_READ_DATA | FILE_EXECUTE)) != 0);
    const BOOLEAN wantsWrite = (BOOLEAN)((Desired & FILE_WRITE_DATA) != 0);
    const BOOLEAN wantsDelete = (BOOLEAN)((Desired & DELETE) != 0);

    FileObject->ReadAccess = wantsRead;
    FileObject->WriteAccess = wantsWrite;
    FileObject->DeleteAccess = wantsDelete;

    if (!wantsRead && !wantsWrite && !wantsDelete)
    {
        return STATUS_SUCCESS;
    }

    KmSchedNoteAccess(ShareAccess, Update);

    if ((wantsRead && ShareAccess->SharedRead < ShareAccess->OpenCount) ||
        (wantsWrite && ShareAccess->SharedWrite < ShareAccess->OpenCount) ||
        (wantsDelete && ShareAccess->SharedDelete < ShareAccess->OpenCount) ||
        (ShareAccess->Readers != 0 && !(Share & FILE_SHARE_READ)) ||
        (ShareAccess->Writers != 0 && !(Share & FILE_SHARE_WRITE)) ||
        (ShareAccess->Deleters != 0 && !(Share & FILE_SHARE_DELETE)))
    {
        return STATUS_SHARING_VIOLATION;
    }

    if (Update)
    {
        ShareAccess->OpenCount++;
        ShareAccess->Readers += wantsRead ? 1 : 0;
        ShareAccess->Writers += wantsWrite ? 1 : 0;
        ShareAccess->Deleters += wantsDelete ? 1 : 0;
        ShareAccess->SharedRead += (Share & FILE_SHARE_READ) ? 1 : 0;
        ShareAccess->SharedWrite += (Share & FILE_SHARE_WRITE) ? 1 : 0;
        ShareAccess->SharedDelete += (Share & FILE_SHARE_DELETE) ? 1 : 0;
    }

    return STATUS_SUCCESS;
}

VOID IoRemoveShareAccess(PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess)
{
    if (!FileObject->ReadAccess && !FileObject->WriteAccess && !FileObject->DeleteAccess)
    {
        return;
    }

    KmSchedNoteAccess(ShareAccess, 1);

    if (ShareAccess->OpenCount > 0)
    {
        ShareAccess->OpenCount--;
    }
}

static volatile LONG OplockForcedStatus = STATUS_SUCCESS;
static volatile LONG OplockForcedHandleBreak = STATUS_SUCCESS;

static struct
{
    PIRP Irp;
    PVOID Context;
    POPLOCK_WAIT_COMPLETE_ROUTINE Complete;
} OplockParked;

VOID ShimForceNextOplockCheck(NTSTATUS Status)
{
    InterlockedExchange(&OplockForcedStatus, Status);
}

VOID ShimForceNextOplockHandleBreak(NTSTATUS Status)
{
    InterlockedExchange(&OplockForcedHandleBreak, Status);
}

BOOLEAN ShimOplockParked(VOID)
{
    KmSchedNoteFootprint(&OplockParked, sizeof(OplockParked), 0);

    return NULL != OplockParked.Irp;
}

VOID ShimAcknowledgeOplockBreak(VOID)
{
    KmSchedNoteFootprint(&OplockParked, sizeof(OplockParked), 1);

    PIRP irp = OplockParked.Irp;

    OplockParked.Irp = NULL;
    KmSchedNoteReceipt(irp);
    irp->IoStatus.Status = STATUS_SUCCESS;
    OplockParked.Complete(OplockParked.Context, irp);
}

static NTSTATUS OplockAnswer(NTSTATUS Status, PIRP Irp, PVOID Context,
    POPLOCK_WAIT_COMPLETE_ROUTINE Complete, POPLOCK_FS_PREPOST_IRP PostIrp)
{
    if (STATUS_PENDING == Status)
    {
        PostIrp(Context, Irp);

        KmSchedNoteFootprint(&OplockParked, sizeof(OplockParked), 1);
        OplockParked.Irp = Irp;
        OplockParked.Context = Context;
        OplockParked.Complete = Complete;
        KmSchedNoteHandoff(Irp);

        KmSchedYield();
    }

    return Status;
}

NTSTATUS FsRtlCheckOplock(POPLOCK O, PIRP I, PVOID C, POPLOCK_WAIT_COMPLETE_ROUTINE W, POPLOCK_FS_PREPOST_IRP P)
{
    const NTSTATUS result = OplockAnswer(InterlockedExchange(&OplockForcedStatus, STATUS_SUCCESS), I, C, W, P);

    KmSchedNoteFootprint(O, 1, 0);

    return result;
}

BOOLEAN FsRtlOplockIsFastIoPossible(POPLOCK O)
{
    const BOOLEAN possible = !ShimOplockGranted();

    KmSchedAtomicYield();
    KmSchedNoteFootprint(O, 1, 1);

    return possible;
}

static volatile LONG OplockNextExclusive = 0;

VOID ShimForceNextOplockRequestExclusive(VOID)
{
    InterlockedExchange(&OplockNextExclusive, 1);
}

BOOLEAN FsRtlOplockIsSharedRequest(PIRP I)
{
    (void)I;
    return (BOOLEAN)(0 == InterlockedExchange(&OplockNextExclusive, 0));
}

NTSTATUS FsRtlOplockBreakH(POPLOCK O, PIRP I, ULONG F, PVOID C, POPLOCK_WAIT_COMPLETE_ROUTINE W, POPLOCK_FS_PREPOST_IRP P)
{
    (void)O; (void)F;
    return OplockAnswer(InterlockedExchange(&OplockForcedHandleBreak, STATUS_SUCCESS), I, C, W, P);
}

static volatile LONG NotifyRaises;

VOID ShimRaiseNextNotify(VOID) { InterlockedExchange(&NotifyRaises, 1); }

static VOID NotifyFinish(PLIST_ENTRY List, PVOID Context, BOOLEAN All)
{
    KmSchedAtomicYield();
    KmSchedNoteFootprint(List, sizeof(*List), 1);

    for (PLIST_ENTRY link = List->Flink; link != List;)
    {
        PIRP irp = CONTAINING_RECORD(link, IRP, Tail.Overlay.ListEntry);

        link = link->Flink;

        if (All || Context == IoGetCurrentIrpStackLocation(irp)->FileObject->FsContext2)
        {
            RemoveEntryList(&irp->Tail.Overlay.ListEntry);
            KmSchedNoteReceipt(irp);
            irp->IoStatus.Status = STATUS_NOTIFY_CLEANUP;
            irp->Completed = TRUE;
            irp->CompletionCount++;
        }
    }
}

VOID FsRtlNotifyCleanup(PNOTIFY_SYNC S, PLIST_ENTRY L, PVOID C) { (void)S; NotifyFinish(L, C, FALSE); }
VOID FsRtlNotifyCleanupAll(PNOTIFY_SYNC S, PLIST_ENTRY L) { (void)S; NotifyFinish(L, NULL, TRUE); }

VOID FsRtlNotifyFullChangeDirectory(
    PNOTIFY_SYNC S, PLIST_ENTRY L, PVOID C, PSTRING F, BOOLEAN W, BOOLEAN I,
    ULONG Filter, PIRP Irp, PVOID Cb, PVOID Sub)
{
    (void)S; (void)C; (void)F; (void)W; (void)I;
    (void)Filter; (void)Cb; (void)Sub;

    if (InterlockedExchange(&NotifyRaises, 0))
    {
        RaiseException((DWORD)STATUS_INSUFFICIENT_RESOURCES, 0, 0, NULL);
    }

    IoMarkIrpPending(Irp);

    KmSchedAtomicYield();
    KmSchedNoteFootprint(L, sizeof(*L), 1);
    InsertTailList(L, &Irp->Tail.Overlay.ListEntry);
    KmSchedNoteHandoff(Irp);
}

#define SHIM_NOTIFY_REPORTS_KEPT 64u

static SHIM_NOTIFY_REPORT ShimNotifyReports[SHIM_NOTIFY_REPORTS_KEPT];
static ULONG ShimNotifyReportsCount;

VOID FsRtlNotifyFullReportChange(
    PNOTIFY_SYNC S, PLIST_ENTRY L, PSTRING Name, USHORT Offset,
    PSTRING Stream, PSTRING Parent, ULONG Filter, ULONG Action, PVOID Target)
{
    (void)S; (void)L; (void)Stream; (void)Parent; (void)Target;

    if (ShimNotifyReportsCount < SHIM_NOTIFY_REPORTS_KEPT)
    {
        SHIM_NOTIFY_REPORT* report = &ShimNotifyReports[ShimNotifyReportsCount];
        USHORT bytes = (Name->Length < sizeof(report->Path)) ? Name->Length : (USHORT)sizeof(report->Path);

        memcpy(report->Path, Name->Buffer, bytes);
        report->PathLength = bytes;
        report->NameOffset = Offset;
        report->Filter = Filter;
        report->Action = Action;
    }

    ShimNotifyReportsCount++;
}

ULONG ShimNotifyReportCount(VOID) { return ShimNotifyReportsCount; }

const SHIM_NOTIFY_REPORT* ShimNotifyReport(ULONG Index)
{
    return (Index < ShimNotifyReportsCount && Index < SHIM_NOTIFY_REPORTS_KEPT) ? &ShimNotifyReports[Index] : NULL;
}

VOID ShimNotifyReportsReset(VOID) { ShimNotifyReportsCount = 0; }

BOOLEAN FsRtlIsNameInExpression(PUNICODE_STRING Expression, PUNICODE_STRING Name, BOOLEAN IgnoreCase, PWCH Upcase)
{
    (void)IgnoreCase; (void)Upcase;

    const USHORT expLen = (USHORT)(Expression->Length / sizeof(WCHAR));
    const USHORT nameLen = (USHORT)(Name->Length / sizeof(WCHAR));

    if (expLen >= 16)
    {
        PVOID matches = ExAllocatePoolUninitialized(PagedPool, Expression->Length, 'mrsF');

        if (!matches)
        {
            RaiseException((DWORD)STATUS_NO_MEMORY, 0, 0, NULL);
        }

        ExFreePool(matches);
    }

    USHORT e = 0;
    USHORT n = 0;
    USHORT starE = 0xFFFF;
    USHORT starN = 0;

    while (n < nameLen)
    {
        const WCHAR ec = (e < expLen) ? Expression->Buffer[e] : 0;
        const WCHAR nc = Name->Buffer[n];

        if (e < expLen && (ec == L'*' || ec == DOS_STAR))
        {
            starE = e++;
            starN = n;
        }
        else if (e < expLen && (ec == nc || ec == L'?' || ec == DOS_QM))
        {
            e++;
            n++;
        }
        else if (starE != 0xFFFF)
        {
            e = (USHORT)(starE + 1);
            n = ++starN;
        }
        else
        {
            return FALSE;
        }
    }

    while (e < expLen && (Expression->Buffer[e] == L'*' || Expression->Buffer[e] == DOS_STAR))
    {
        e++;
    }

    return (BOOLEAN)(e == expLen);
}

BOOLEAN FsRtlDoesNameContainWildCards(PUNICODE_STRING Name)
{
    for (USHORT i = 0; i < Name->Length / sizeof(WCHAR); ++i)
    {
        const WCHAR ch = Name->Buffer[i];

        if (ch == L'*' || ch == L'?' || ch == DOS_DOT || ch == DOS_QM || ch == DOS_STAR)
        {
            return TRUE;
        }
    }

    return FALSE;
}

BOOLEAN IoIsOperationSynchronous(PIRP Irp)
{
    return (BOOLEAN)(Irp->Flags & IRP_SYNCHRONOUS_API);
}

PEPROCESS IoGetRequestorProcess(PIRP Irp) { (void)Irp; return PsGetCurrentProcess(); }

VOID IoAcquireVpbSpinLock(PKIRQL Irql) { if (Irql) { *Irql = 0; } }
VOID IoReleaseVpbSpinLock(KIRQL Irql) { (void)Irql; }

VOID ExConvertExclusiveToSharedLite(PERESOURCE R)
{
    if (!KmSchedActive())
    {
        return;
    }

    R->ExclusiveOwner = 0;
    R->SchedState = 1;
    KmSchedNoteRelease(R);
    KmSchedYield();
}

VOID ObReferenceObject(PVOID O) { (void)O; }
VOID ObDereferenceObject(PVOID O) { (void)O; }

static struct
{
    KEVENT Exited;
    KSTART_ROUTINE* Routine;
    PVOID Context;
    BOOLEAN Referenced;
} SystemThread;

static void SystemThreadBody(void* Context)
{
    (void)Context;

    const KM_APC_STATE outer = ShimEnterBareThread();

    SystemThread.Routine(SystemThread.Context);

    ShimLeaveBareThread(outer);
    KeSetEvent(&SystemThread.Exited, 0, FALSE);
}

ULONG ShimSystemThreadAttributes;

NTSTATUS PsCreateSystemThread(PHANDLE ThreadHandle, ULONG Access, POBJECT_ATTRIBUTES ObjectAttributes,
    HANDLE ProcessHandle, PVOID ClientId, KSTART_ROUTINE* StartRoutine, PVOID StartContext)
{
    (void)Access; (void)ProcessHandle; (void)ClientId;

    ShimSystemThreadAttributes = ObjectAttributes ? ObjectAttributes->Attributes : 0;
    *ThreadHandle = NULL;

    if (KmSchedActive())
    {
        KeInitializeEvent(&SystemThread.Exited, NotificationEvent, FALSE);
        SystemThread.Routine = StartRoutine;
        SystemThread.Context = StartContext;
        SystemThread.Referenced = FALSE;
        *ThreadHandle = (HANDLE)&SystemThread;

        KmSchedSpawn(SystemThreadBody, NULL);
    }

    return STATUS_SUCCESS;
}

NTSTATUS PsTerminateSystemThread(NTSTATUS ExitStatus) { return ExitStatus; }

BOOLEAN ShimSystemThreadReferenced(VOID)
{
    KmSchedNoteFootprint(&SystemThread.Referenced, 1, 0);

    return SystemThread.Referenced;
}

NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK Access, POBJECT_TYPE Type,
    KPROCESSOR_MODE Mode, PVOID* Object, PVOID HandleInformation)
{
    (void)Access; (void)Type; (void)Mode; (void)HandleInformation;

    *Object = (PVOID)Handle;

    if (!Handle)
    {
        return STATUS_INVALID_HANDLE;
    }

    if ((HANDLE)&SystemThread == Handle)
    {
        KmSchedNoteFootprint(&SystemThread.Referenced, 1, 1);
        SystemThread.Referenced = TRUE;
    }

    return STATUS_SUCCESS;
}

NTSTATUS ZwClose(HANDLE Handle)
{
    DiskCacheModelClosed(Handle);

    return STATUS_SUCCESS;
}

static volatile LONG64 InterruptTimeOffset = 0;

ULONG64 KeQueryInterruptTime(VOID)
{
    return (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart + (ULONG64)InterruptTimeOffset;
}

VOID ShimAdvanceInterruptTime(ULONG64 Ticks100ns)
{
    InterlockedExchangeAdd64(&InterruptTimeOffset, (LONG64)Ticks100ns);
}

VOID RtlInitUnicodeString(PUNICODE_STRING Destination, PCWSTR Source)
{
    Destination->Buffer = (PWSTR)Source;
    Destination->Length = 0;
    Destination->MaximumLength = 0;

    if (Source)
    {
        SIZE_T chars = 0;

        while (Source[chars])
        {
            chars++;
        }

        Destination->Length = (USHORT)(chars * sizeof(WCHAR));
        Destination->MaximumLength = (USHORT)(Destination->Length + sizeof(WCHAR));
    }
}

BOOLEAN RtlPrefixUnicodeString(PCUNICODE_STRING Prefix, PCUNICODE_STRING String, BOOLEAN IgnoreCase)
{
    if (Prefix->Length > String->Length)
    {
        return FALSE;
    }

    const USHORT chars = (USHORT)(Prefix->Length / sizeof(WCHAR));

    for (USHORT i = 0; i < chars; i++)
    {
        WCHAR a = Prefix->Buffer[i];
        WCHAR b = String->Buffer[i];

        if (IgnoreCase)
        {
            a = RtlUpcaseUnicodeChar(a);
            b = RtlUpcaseUnicodeChar(b);
        }

        if (a != b)
        {
            return FALSE;
        }
    }

    return TRUE;
}

NTSTATUS RtlUpcaseUnicodeString(PUNICODE_STRING Destination, PCUNICODE_STRING Source, BOOLEAN Allocate)
{
    if (Allocate)
    {
        Destination->Buffer = NULL;
        Destination->Length = 0;
        Destination->MaximumLength = 0;

        if (0 == Source->Length)
        {
            return STATUS_SUCCESS;
        }

        PWCH buffer = ExAllocatePoolUninitialized(PagedPool, Source->Length, 'pUlR');

        if (!buffer)
        {
            return STATUS_NO_MEMORY;
        }

        const USHORT chars = (USHORT)(Source->Length / sizeof(WCHAR));

        for (USHORT i = 0; i < chars; i++)
        {
            buffer[i] = RtlUpcaseUnicodeChar(Source->Buffer[i]);
        }

        Destination->Buffer = buffer;
        Destination->Length = Source->Length;
        Destination->MaximumLength = Source->Length;

        return STATUS_SUCCESS;
    }

    if (Destination->MaximumLength < Source->Length)
    {
        return STATUS_BUFFER_OVERFLOW;
    }

    const USHORT chars = (USHORT)(Source->Length / sizeof(WCHAR));

    for (USHORT i = 0; i < chars; i++)
    {
        Destination->Buffer[i] = RtlUpcaseUnicodeChar(Source->Buffer[i]);
    }

    Destination->Length = Source->Length;

    return STATUS_SUCCESS;
}

NTSTATUS RtlCreateSecurityDescriptor(PVOID D, ULONG R) { (void)D; (void)R; return STATUS_SUCCESS; }
NTSTATUS RtlSetDaclSecurityDescriptor(PVOID D, BOOLEAN P, PVOID A, BOOLEAN Def) { (void)D; (void)P; (void)A; (void)Def; return STATUS_SUCCESS; }
NTSTATUS RtlSetOwnerSecurityDescriptor(PVOID D, PSID O, BOOLEAN Def) { (void)D; (void)O; (void)Def; return STATUS_SUCCESS; }
NTSTATUS RtlSetGroupSecurityDescriptor(PVOID D, PSID G, BOOLEAN Def) { (void)D; (void)G; (void)Def; return STATUS_SUCCESS; }

#define SHIM_SELF_RELATIVE_LENGTH 64

NTSTATUS RtlAbsoluteToSelfRelativeSD(PVOID A, PVOID S, PULONG L)
{
    (void)A;

    const ULONG available = *L;

    *L = SHIM_SELF_RELATIVE_LENGTH;

    if (!S || available < SHIM_SELF_RELATIVE_LENGTH)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    memset(S, 0, SHIM_SELF_RELATIVE_LENGTH);
    return STATUS_SUCCESS;
}

static ULONG SecurityDescriptorLength = 0;

VOID ShimSetSecurityDescriptorLength(ULONG Length)
{
    SecurityDescriptorLength = Length;
}

NTSTATUS SeQuerySecurityDescriptorInfo(PULONG I, PVOID D, PULONG L, PVOID* O)
{
    (void)I; (void)D; (void)O;

    const ULONG available = *L;

    *L = SecurityDescriptorLength;

    return (available < SecurityDescriptorLength) ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
}
