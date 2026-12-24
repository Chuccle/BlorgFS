//
// The kernel surface the IRP dispatch translation units call out to.
//
// Everything here is modelled only as far as a dispatch test can observe
// it. That is a deliberate line, and it is worth being explicit about
// where it falls: these are Cc, FsRtl, Ob, Se and the share-access
// package -- Windows components with their own state machines and their
// own tests. Reimplementing them would mean this sandbox tests Microsoft's
// code rather than BlorgFS's, and any divergence between the
// reimplementation and the real thing would show up as a passing test
// against a driver that breaks on a real machine.
//
// What IS real is the dispatch logic under test: which status a handler
// returns for a given IRP, which information class it fills, how it
// validates lengths, what it does when a node is missing. Those are
// BlorgFS's decisions, and they run here unmodified.
//
// Share access is the one place with actual behaviour, because
// IoCheckShareAccess deciding yes or no is exactly what the create path
// branches on -- a stub that always granted access would make every
// sharing test vacuous.
//

//
// This is scaffolding, not driver code: its atomics must not become
// scheduling points (see NtShim.h).
//
#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"
#include "Scheduler.h"

///////////////////////////////////////////////////////////////////////////
// Cache manager
///////////////////////////////////////////////////////////////////////////

VOID CcInitializeCacheMap(PFILE_OBJECT F, PCC_FILE_SIZES S, BOOLEAN P, PCACHE_MANAGER_CALLBACKS C, PVOID Ctx)
{
    (void)S; (void)P; (void)C; (void)Ctx;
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

//
// The real copies go through PrivateCacheMap without looking for one. The
// caller must also keep it from being torn down meanwhile, so the access is
// registered: an exploration with race detection on reports a teardown that
// nothing orders against the copy.
//
static VOID CcUseCacheMap(PFILE_OBJECT F, const char* Api)
{
    KmSchedNoteAccess(&F->PrivateCacheMap, 0);

    if (!F->PrivateCacheMap)
    {
        KmReportViolation(KmViolationLifetime, "%s on a file object with no cache map", Api);
    }
}

//
// Cc keeps the read-ahead granule in each file object's private cache map,
// which the model does not have, so what the driver last told it is kept
// here instead, for the first eight file objects a test reads through. The
// real one writes through PrivateCacheMap too (CcUseCacheMap).
//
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

//
// A purge fails in the kernel while a mapped view or an image section
// still holds the pages, and CreateFcbRefresh's answer to that -- keep the
// old copy -- is otherwise unreachable here.
//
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

BOOLEAN CcPurgeCacheSection(PSECTION_OBJECT_POINTERS Sections, PLARGE_INTEGER O, ULONG L, ULONG Flags)
{
    (void)Sections; (void)O; (void)L; (void)Flags;
    InterlockedIncrement(&CachePurges);
    return !InterlockedCompareExchange(&CachePurgeRefused, 0, 1);
}

VOID CcSetFileSizes(PFILE_OBJECT F, PCC_FILE_SIZES S) { (void)F; (void)S; }

BOOLEAN MmFlushImageSection(PSECTION_OBJECT_POINTERS Sections, MMFLUSH_TYPE FlushType)
{
    (void)Sections; (void)FlushType;
    return TRUE;
}

//
// A FALSE from CcCopyReadEx is Cc telling a caller that would not wait that
// the pages are not there, which Read.c answers with CcAsyncCopyRead. An
// always-TRUE stub would make that branch unreachable from any test;
// ShimForceNextCcCopyReadMiss makes it reachable on demand. As in the
// kernel, a copy that may wait never misses.
//
static volatile LONG CcCopyReadForceMiss = 0;

//
// The byte count the next successful copy reports. Nothing is copied: the
// model holds no file data, and the tests that set it check only what the
// driver does with the count.
//
static volatile LONG CcCopyReadInformation = 0;

//
// How long each successful copy takes, in performance-counter ticks: the
// time a reader spends waiting inside the cache rather than between reads.
//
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

//
// Cc's asynchronous copy, as measured on the kernel: TRUE means taken, and
// the callback runs later at PASSIVE_LEVEL on another thread, with the MDL
// still locked. The work item stands in for that thread; the IoStatus is
// written before the callback, as Cc writes it, so a completion that ignores a
// failure is caught. The callback can also finish before the call returns, so
// the return is a step of its own that depends on the IRP S is in.
//
static SHIM_CC_ASYNC CcAsyncNext = ShimCcAsyncPends;
static NTSTATUS CcAsyncStatus = STATUS_SUCCESS;

typedef struct _CC_ASYNC_PENDED
{
    PIO_WORKITEM WorkItem;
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

    pended.IoStatus->Status = pended.Status;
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
    pended->Async = C;
    pended->IoStatus = S;
    pended->Status = status;
    pended->Length = L;

    IoQueueWorkItem(pended->WorkItem, CcAsyncWorker, DelayedWorkQueue, pended);

    KmSchedAtomicYield();
    KmSchedNoteFootprint(S, sizeof(*S), 0);

    return TRUE;
}

//
// FsRtlCopyRead is the real fast-I/O read helper, which takes the FCB
// resource and calls CcCopyRead. The driver wraps it only to time the
// wait, so the model reproduces what the wrapper and cleanup depend on --
// the TRUE/FALSE contract, and that the cache map is looked for and used
// under the resource -- and routes the copy through the same CcCopy as
// CcCopyReadEx so ShimForceNextCcCopyReadMiss still steers both paths from
// one place.
//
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
    (void)FileOffset; (void)Length; (void)LockKey; (void)Buffer; (void)DeviceObject;

    const PERESOURCE resource = ((PFSRTL_ADVANCED_FCB_HEADER)FileObject->FsContext)->Resource;
    BOOLEAN handled = FALSE;

    FsRtlEnterFileSystem();

    if (ExAcquireResourceSharedLite(resource, Wait))
    {
        KmSchedNoteAccess(&FileObject->PrivateCacheMap, 0);

        handled = (NULL != FileObject->PrivateCacheMap) && CcCopy(Wait, IoStatus);
        ExReleaseResourceLite(resource);
    }

    FsRtlExitFileSystem();

    return handled;
}

VOID CcMdlRead(PFILE_OBJECT F, PLARGE_INTEGER O, ULONG L, PMDL* M, PIO_STATUS_BLOCK S)
{
    (void)O; (void)L;

    CcUseCacheMap(F, "CcMdlRead");

    if (M)
    {
        *M = NULL;
    }

    if (S)
    {
        S->Status = STATUS_SUCCESS;
        S->Information = 0;
    }
}

VOID CcFlushCache(PVOID S, PLARGE_INTEGER O, ULONG L, PIO_STATUS_BLOCK St)
{
    (void)S; (void)O; (void)L;

    if (St)
    {
        St->Status = STATUS_SUCCESS;
    }
}

///////////////////////////////////////////////////////////////////////////
// Share access
///////////////////////////////////////////////////////////////////////////

//
// Real, because the create path's answer depends on it. The counting is
// the documented algorithm: a request is refused when it wants an access
// an existing opener did not share, or shares less than an existing
// opener already holds.
//
// The counts are plain fields the caller must serialise, so each routine
// registers its access: an exploration with race detection on reports two
// openers whose updates nothing orders.
//
VOID IoSetShareAccess(ACCESS_MASK Desired, ULONG Share, PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess)
{
    (void)FileObject;

    KmSchedNoteAccess(ShareAccess, 1);

    ShareAccess->OpenCount = 1;
    ShareAccess->Readers = (Desired & FILE_READ_DATA) ? 1 : 0;
    ShareAccess->Writers = (Desired & FILE_WRITE_DATA) ? 1 : 0;
    ShareAccess->Deleters = (Desired & DELETE) ? 1 : 0;
    ShareAccess->SharedRead = (Share & FILE_SHARE_READ) ? 1 : 0;
    ShareAccess->SharedWrite = (Share & FILE_SHARE_WRITE) ? 1 : 0;
    ShareAccess->SharedDelete = (Share & FILE_SHARE_DELETE) ? 1 : 0;
}

NTSTATUS IoCheckShareAccess(ACCESS_MASK Desired, ULONG Share, PFILE_OBJECT FileObject, PSHARE_ACCESS ShareAccess, BOOLEAN Update)
{
    (void)FileObject;

    const BOOLEAN wantsRead = (BOOLEAN)((Desired & FILE_READ_DATA) != 0);
    const BOOLEAN wantsWrite = (BOOLEAN)((Desired & FILE_WRITE_DATA) != 0);
    const BOOLEAN wantsDelete = (BOOLEAN)((Desired & DELETE) != 0);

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
    (void)FileObject;

    KmSchedNoteAccess(ShareAccess, 1);

    if (ShareAccess->OpenCount > 0)
    {
        ShareAccess->OpenCount--;
    }
}

///////////////////////////////////////////////////////////////////////////
// FsRtl
///////////////////////////////////////////////////////////////////////////

//
// The oplock package grants every request unless a test forces the next
// answer. STATUS_PENDING means it took the IRP: it calls the driver's
// PostIrp routine, parks the IRP and hands it back through the completion
// routine once the holder acknowledges the break
// (ShimAcknowledgeOplockBreak), which it may do before the check returns.
//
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

        KmSchedYield();
    }

    return Status;
}

NTSTATUS FsRtlCheckOplock(POPLOCK O, PIRP I, PVOID C, POPLOCK_WAIT_COMPLETE_ROUTINE W, POPLOCK_FS_PREPOST_IRP P)
{
    (void)O;
    return OplockAnswer(InterlockedExchange(&OplockForcedStatus, STATUS_SUCCESS), I, C, W, P);
}

BOOLEAN FsRtlOplockIsFastIoPossible(POPLOCK O) { (void)O; return TRUE; }
//
// Every request is a shared one unless a test asks for the next to be
// exclusive (batch, filter, level 1, or RWH), the only kind whose grant
// depends on how many handles are open.
//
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

BOOLEAN FsRtlFastUnlockAll(PFILE_LOCK L, PFILE_OBJECT F, PEPROCESS P, PVOID C)
{
    (void)L; (void)F; (void)P; (void)C;
    return TRUE;
}

BOOLEAN FsRtlCheckLockForReadAccess(PFILE_LOCK L, PIRP I) { (void)L; (void)I; return TRUE; }

VOID FsRtlNotifyCleanup(PNOTIFY_SYNC S, PLIST_ENTRY L, PVOID C) { (void)S; (void)L; (void)C; }

//
// The package marks the IRP it holds until something changes.
//
VOID FsRtlNotifyFullChangeDirectory(
    PNOTIFY_SYNC S, PLIST_ENTRY L, PVOID C, PSTRING F, BOOLEAN W, BOOLEAN I,
    ULONG Filter, PIRP Irp, PVOID Cb, PVOID Sub)
{
    (void)S; (void)L; (void)C; (void)F; (void)W; (void)I;
    (void)Filter; (void)Cb; (void)Sub;

    IoMarkIrpPending(Irp);
}

//
// Reports are recorded rather than matched against registered IRPs: which
// directory a change lands in is decided by the name and offset the driver
// passes, and that is what the change feed's tests assert on. Reports past
// the array's end are counted but not kept.
//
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

//
// Name matching is real: BlorgFS passes the caller's wildcard straight
// through, so a directory query test that could not distinguish "*.mkv"
// from "*" would not be testing the filter at all. This handles the
// wildcards the driver can actually receive.
//
BOOLEAN FsRtlIsNameInExpression(PUNICODE_STRING Expression, PUNICODE_STRING Name, BOOLEAN IgnoreCase, PWCH Upcase)
{
    (void)Upcase;

    const USHORT expLen = (USHORT)(Expression->Length / sizeof(WCHAR));
    const USHORT nameLen = (USHORT)(Name->Length / sizeof(WCHAR));

    USHORT e = 0;
    USHORT n = 0;
    USHORT starE = 0xFFFF;
    USHORT starN = 0;

    while (n < nameLen)
    {
        WCHAR ec = (e < expLen) ? Expression->Buffer[e] : 0;
        WCHAR nc = Name->Buffer[n];

        if (IgnoreCase)
        {
            ec = RtlUpcaseUnicodeChar(ec);
            nc = RtlUpcaseUnicodeChar(nc);
        }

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

BOOLEAN FsRtlAreNamesEqual(PCUNICODE_STRING A, PCUNICODE_STRING B, BOOLEAN IgnoreCase, PCWCH Upcase)
{
    (void)Upcase;
    return RtlEqualUnicodeString(A, B, IgnoreCase);
}

///////////////////////////////////////////////////////////////////////////
// I/O, objects and the rest
///////////////////////////////////////////////////////////////////////////

BOOLEAN IoIsOperationSynchronous(PIRP Irp)
{
    return (BOOLEAN)(Irp->Flags & IRP_SYNCHRONOUS_API);
}

PEPROCESS IoGetRequestorProcess(PIRP Irp) { (void)Irp; return PsGetCurrentProcess(); }

VOID IoAcquireVpbSpinLock(PKIRQL Irql) { if (Irql) { *Irql = 0; } }
VOID IoReleaseVpbSpinLock(KIRQL Irql) { (void)Irql; }

//
// Exclusive becomes shared with no window between, as in the kernel. Under
// the scheduler the shared holders it lets in are real, so a path that
// converts and then still needs the resource exclusive fails the check
// in ExIsResourceAcquiredExclusiveLite. Outside it the SRW lock cannot convert, and the resource stays
// exclusive, which only serialises.
//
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

//
// The one system thread the driver has at a time, the change feed's. Its
// handle is its address, and it starts with the event a wait on a thread
// object waits for. During an exploration's setup it is spawned as one of
// the explored threads; otherwise it runs nothing and has no handle.
//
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

//
// A file handle is its file object's address (DiskCacheModel.c), and a
// thread handle the thread's. A NULL one fails, as on Windows, which the
// change feed's stop relies on to skip waiting for a thread that never ran.
//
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

//
// KeQueryPerformanceCounter's backing counter ticks once per call, not
// with wall-clock time, so a TTL measured in seconds of real interrupt
// time is unreachable by simply calling it in a loop. ShimAdvanceInterruptTime
// lets a test jump the clock directly instead.
//
static volatile LONG64 InterruptTimeOffset = 0;

ULONG64 KeQueryInterruptTime(VOID)
{
    return (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart + (ULONG64)InterruptTimeOffset;
}

VOID ShimAdvanceInterruptTime(ULONG64 Ticks100ns)
{
    InterlockedExchangeAdd64(&InterruptTimeOffset, (LONG64)Ticks100ns);
}

///////////////////////////////////////////////////////////////////////////
// Rtl
///////////////////////////////////////////////////////////////////////////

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

//
// Asked with too small a buffer, reports the size it needs, as the real one
// does; the driver sizes its copy that way.
//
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

//
// The length of the descriptor SeQuerySecurityDescriptorInfo reports, so a
// test can ask with a buffer too small for it. Zero, the default, fits any
// buffer.
//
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
