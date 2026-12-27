#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"
#include "Scheduler.h"

static void EnsurePushLockInitialized(PEX_PUSH_LOCK Lock)
{
    if (!Lock->Initialized)
    {
        KmReportViolation(KmViolationLockOwner, "push lock used before ExInitializePushLock");
    }
}

VOID ExInitializePushLock(PEX_PUSH_LOCK Lock)
{
    KmSchedNoteFootprint(Lock, 1, 1);

    Lock->Id = KmRenewLockId(Lock, Lock->Initialized ? Lock->Id : 0);

    InitializeSRWLock(&Lock->Lock);
    Lock->Initialized = 1;
    Lock->SchedState = 0;
    Lock->SchedExclusiveWaiters = 0;
    Lock->ExclusiveOwner = 0;
    Lock->Name = "push-lock";
}

static int PushLockFreePredicate(void* Context)
{
    return ((PEX_PUSH_LOCK)Context)->SchedState == 0;
}

// A push lock lets no new reader overtake a waiting writer.
static int PushLockSharablePredicate(void* Context)
{
    const PEX_PUSH_LOCK lock = (PEX_PUSH_LOCK)Context;

    return lock->SchedState >= 0 && 0 == lock->SchedExclusiveWaiters;
}

static void PushLockExclusiveClaim(void* Context)
{
    PEX_PUSH_LOCK lock = (PEX_PUSH_LOCK)Context;

    KmSchedNoteAcquire(lock);

    lock->SchedState = -1;
    lock->ExclusiveOwner = KmSchedThreadId();
}

static void PushLockExclusiveClaimAfterWait(void* Context)
{
    ((PEX_PUSH_LOCK)Context)->SchedExclusiveWaiters--;

    PushLockExclusiveClaim(Context);
}

static void PushLockSharedClaim(void* Context)
{
    PEX_PUSH_LOCK lock = (PEX_PUSH_LOCK)Context;

    KmSchedNoteAcquire(lock);

    lock->SchedState++;
}

VOID ExAcquirePushLockExclusive(PEX_PUSH_LOCK Lock)
{
    KmSchedAtomicYield();

    EnsurePushLockInitialized(Lock);
    KmRequireIrqlAtMost(APC_LEVEL, "ExAcquirePushLockExclusive");
    ShimRequireApcsDisabled("ExAcquirePushLockExclusive");

    if (Lock->ExclusiveOwner == KmSchedThreadId())
    {
        KmReportViolation(KmViolationLockRecursion,
            "recursive exclusive acquisition of a push lock -- self-deadlock");
        return;
    }

    KmNoteLockAcquire(Lock->Id, "push-lock");

    if (KmSchedActive())
    {
        KmSchedNoteFootprint(Lock, 1, 1);

        if (PushLockFreePredicate(Lock))
        {
            PushLockExclusiveClaim(Lock);
            return;
        }

        Lock->SchedExclusiveWaiters++;

        KmSchedWaitUntilClaim(PushLockFreePredicate, Lock,
            PushLockExclusiveClaimAfterWait, Lock, "push lock exclusive");
        return;
    }

    AcquireSRWLockExclusive(&Lock->Lock);

    Lock->ExclusiveOwner = KmSchedThreadId();
}

VOID ExReleasePushLockExclusive(PEX_PUSH_LOCK Lock)
{
    if (Lock->ExclusiveOwner != KmSchedThreadId())
    {
        KmReportViolation(KmViolationLockOwner,
            "push lock released exclusive by a thread that does not hold it");
        return;
    }

    Lock->ExclusiveOwner = 0;

    if (KmSchedActive())
    {
        Lock->SchedState = 0;
        KmNoteLockRelease(Lock->Id);
        KmSchedNoteRelease(Lock);
        KmSchedYield();
        return;
    }

    ReleaseSRWLockExclusive(&Lock->Lock);

    KmNoteLockRelease(Lock->Id);
}

VOID ExAcquirePushLockShared(PEX_PUSH_LOCK Lock)
{
    EnsurePushLockInitialized(Lock);
    KmRequireIrqlAtMost(APC_LEVEL, "ExAcquirePushLockShared");
    ShimRequireApcsDisabled("ExAcquirePushLockShared");

    KmNoteLockAcquire(Lock->Id, "push-lock");

    if (KmSchedActive())
    {
        KmSchedWaitUntilClaim(PushLockSharablePredicate, Lock,
            PushLockSharedClaim, Lock, "push lock shared");
        return;
    }

    AcquireSRWLockShared(&Lock->Lock);
}

VOID ExReleasePushLockShared(PEX_PUSH_LOCK Lock)
{
    if (KmSchedActive())
    {
        if (Lock->SchedState <= 0)
        {
            KmReportViolation(KmViolationLockOwner,
                "push lock released shared without a shared hold");
            return;
        }

        Lock->SchedState--;
        KmNoteLockRelease(Lock->Id);
        KmSchedNoteRelease(Lock);
        KmSchedYield();
        return;
    }

    ReleaseSRWLockShared(&Lock->Lock);

    KmNoteLockRelease(Lock->Id);
}

NTSTATUS ExInitializeResourceLite(PERESOURCE Resource)
{
    KmSchedNoteFootprint(Resource, 1, 1);

    Resource->Id = KmRenewLockId(Resource, Resource->Initialized ? Resource->Id : 0);

    InitializeSRWLock(&Resource->Lock);
    Resource->Initialized = 1;
    Resource->ExclusiveOwner = 0;
    Resource->SchedState = 0;
    Resource->SchedExclusiveWaiters = 0;

    return STATUS_SUCCESS;
}

static int EresourceFreePredicate(void* Context)
{
    return ((PERESOURCE)Context)->SchedState == 0;
}

// A thread that already holds it is let past a waiting writer.
static int EresourceSharablePredicate(void* Context)
{
    return ((PERESOURCE)Context)->SchedState >= 0;
}

static int EresourceSharableBehindWaitersPredicate(void* Context)
{
    const PERESOURCE resource = (PERESOURCE)Context;

    return resource->SchedState >= 0 && 0 == resource->SchedExclusiveWaiters;
}

static void EresourceExclusiveClaim(void* Context)
{
    PERESOURCE resource = (PERESOURCE)Context;

    KmSchedNoteAcquire(resource);

    resource->SchedState = -1;
    resource->ExclusiveOwner = KmSchedThreadId();
}

static void EresourceExclusiveClaimAfterWait(void* Context)
{
    ((PERESOURCE)Context)->SchedExclusiveWaiters--;

    EresourceExclusiveClaim(Context);
}

static void EresourceSharedClaim(void* Context)
{
    PERESOURCE resource = (PERESOURCE)Context;

    KmSchedNoteAcquire(resource);

    resource->SchedState++;
}

NTSTATUS ExDeleteResourceLite(PERESOURCE Resource)
{
    KmSchedNoteFootprint(Resource, 1, 1);

    if (Resource->ExclusiveOwner != 0)
    {
        KmReportViolation(KmViolationLifetime, "ExDeleteResourceLite on a held resource");
    }

    Resource->Initialized = 0;

    KmReleaseLockId(Resource->Id);
    Resource->Id = 0;

    return STATUS_SUCCESS;
}

BOOLEAN ExIsResourceAcquiredExclusiveLite(PERESOURCE Resource)
{
    return (BOOLEAN)(Resource->ExclusiveOwner == KmSchedThreadId());
}

BOOLEAN ExAcquireResourceExclusiveLite(PERESOURCE Resource, BOOLEAN Wait)
{
    KmSchedAtomicYield();

    KmRequireIrqlAtMost(APC_LEVEL, "ExAcquireResourceExclusiveLite");
    ShimRequireApcsDisabled("ExAcquireResourceExclusiveLite");

    if (Resource->ExclusiveOwner == KmSchedThreadId())
    {
        KmReportViolation(KmViolationLockRecursion,
            "recursive exclusive acquisition of an ERESOURCE in the model "
            "(the kernel allows it; the model does not, because the driver "
            "does not rely on it and a recursive take usually means a "
            "path was entered twice by mistake)");
        return TRUE;
    }

    if (KmSchedActive())
    {
        KmSchedNoteFootprint(Resource, 1, 1);

        if (!Wait && !EresourceFreePredicate(Resource))
        {
            return FALSE;
        }

        KmNoteLockAcquire(Resource->Id, "eresource");

        if (EresourceFreePredicate(Resource))
        {
            EresourceExclusiveClaim(Resource);
        }
        else
        {
            Resource->SchedExclusiveWaiters++;

            KmSchedWaitUntilClaim(EresourceFreePredicate, Resource,
                EresourceExclusiveClaimAfterWait, Resource, "eresource exclusive");
        }

        KmSchedAtomicYield();

        return TRUE;
    }

    if (!Wait && !TryAcquireSRWLockExclusive(&Resource->Lock))
    {
        return FALSE;
    }

    KmNoteLockAcquire(Resource->Id, "eresource");

    if (Wait)
    {
        AcquireSRWLockExclusive(&Resource->Lock);
    }

    Resource->ExclusiveOwner = KmSchedThreadId();

    return TRUE;
}

BOOLEAN ExAcquireResourceSharedLite(PERESOURCE Resource, BOOLEAN Wait)
{
    KmRequireIrqlAtMost(APC_LEVEL, "ExAcquireResourceSharedLite");
    ShimRequireApcsDisabled("ExAcquireResourceSharedLite");

    if (KmSchedActive())
    {
        const KM_SCHED_PREDICATE sharable = KmHoldsLock(Resource->Id)
            ? EresourceSharablePredicate
            : EresourceSharableBehindWaitersPredicate;

        if (!Wait)
        {
            KmSchedYield();
            KmSchedNoteFootprint(Resource, 1, 0);

            if (!sharable(Resource))
            {
                return FALSE;
            }
        }

        KmNoteLockAcquire(Resource->Id, "eresource");

        if (Wait)
        {
            KmSchedWaitUntilClaim(sharable, Resource,
                EresourceSharedClaim, Resource, "eresource shared");
        }
        else
        {
            EresourceSharedClaim(Resource);
        }

        KmSchedAtomicYield();

        return TRUE;
    }

    if (!Wait && !TryAcquireSRWLockShared(&Resource->Lock))
    {
        return FALSE;
    }

    KmNoteLockAcquire(Resource->Id, "eresource");

    if (Wait)
    {
        AcquireSRWLockShared(&Resource->Lock);
    }

    return TRUE;
}

VOID ExReleaseResourceLite(PERESOURCE Resource)
{
    const BOOLEAN wasExclusive = (Resource->ExclusiveOwner == KmSchedThreadId());

    if (wasExclusive)
    {
        Resource->ExclusiveOwner = 0;
    }

    if (KmSchedActive())
    {
        if (!wasExclusive && Resource->SchedState <= 0)
        {
            KmReportViolation(KmViolationLockOwner,
                "resource released shared without a hold");
            return;
        }

        Resource->SchedState = wasExclusive ? 0 : Resource->SchedState - 1;
        KmNoteLockRelease(Resource->Id);
        KmSchedNoteRelease(Resource);
        KmSchedYield();
        return;
    }

    if (wasExclusive)
    {
        ReleaseSRWLockExclusive(&Resource->Lock);
    }
    else
    {
        ReleaseSRWLockShared(&Resource->Lock);
    }

    KmNoteLockRelease(Resource->Id);
}

VOID ExInitializeFastMutex(PFAST_MUTEX Mutex)
{
    InitializeSRWLock(&Mutex->Lock);
}

VOID FsRtlEnterFileSystem(VOID)
{
    KeEnterCriticalRegion();
}

VOID FsRtlExitFileSystem(VOID)
{
    KeLeaveCriticalRegion();
}

VOID ExInitializePagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside, PVOID Allocate, PVOID Free, ULONG Flags, SIZE_T Size, ULONG Tag, USHORT Depth)
{
    ExInitializeNPagedLookasideList(Lookaside, Allocate, Free, Flags, Size, Tag, Depth);
}

VOID ExDeletePagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside)
{
    ExDeleteNPagedLookasideList(Lookaside);
}

PVOID ExAllocateFromPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside)
{
    KmRequireIrqlAtMost(APC_LEVEL, "ExAllocateFromPagedLookasideList");

    PVOID entry = ExAllocatePoolUninitialized(PagedPool, Lookaside->L.Size, Lookaside->L.Tag);

    if (entry)
    {
        InterlockedIncrement(&Lookaside->Outstanding);
    }

    return entry;
}

VOID ExFreeToPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry)
{
    KmRequireIrqlAtMost(APC_LEVEL, "ExFreeToPagedLookasideList");

    InterlockedDecrement(&Lookaside->Outstanding);

    ExFreePool(Entry);
}

// ASCII and Latin-1 only.
WCHAR RtlUpcaseUnicodeChar(WCHAR Source)
{
    if ((Source >= L'a' && Source <= L'z') ||
        (Source >= 0xE0 && Source <= 0xFE && 0xF7 != Source))
    {
        return (WCHAR)(Source - (L'a' - L'A'));
    }

    if (0xFF == Source)
    {
        return 0x178;
    }

    return Source;
}

NTSTATUS RtlHashUnicodeString(const UNICODE_STRING* String, BOOLEAN CaseInSensitive, ULONG Algorithm, PULONG Value)
{
    (void)Algorithm;

    if (!String || !Value)
    {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG hash = 0;

    for (USHORT i = 0; i < String->Length / sizeof(WCHAR); ++i)
    {
        WCHAR c = String->Buffer[i];

        if (CaseInSensitive)
        {
            c = RtlUpcaseUnicodeChar(c);
        }

        hash = (hash * 65599u) + c;
    }

    *Value = hash;

    return STATUS_SUCCESS;
}

BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING* String1, const UNICODE_STRING* String2, BOOLEAN CaseInSensitive)
{
    if (String1->Length != String2->Length)
    {
        return FALSE;
    }

    for (USHORT i = 0; i < String1->Length / sizeof(WCHAR); ++i)
    {
        WCHAR a = String1->Buffer[i];
        WCHAR b = String2->Buffer[i];

        if (CaseInSensitive)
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

VOID RtlFreeUnicodeString(PUNICODE_STRING String)
{
    if (String->Buffer)
    {
        ExFreePool(String->Buffer);
        String->Buffer = NULL;
    }

    String->Length = 0;
    String->MaximumLength = 0;
}

NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    (void)WaitMode;
    (void)Alertable;

    KmRequireIrqlAtMost(PASSIVE_LEVEL, "KeDelayExecutionThread");

    if (0 <= KmSchedSelfIndex())
    {
        KmSchedDelay();
        return STATUS_SUCCESS;
    }

    ShimDrainWorkItems();

    LONGLONG hundredNs = Interval ? -Interval->QuadPart : 0;
    DWORD milliseconds = (DWORD)(hundredNs / 10000);

    Sleep(milliseconds ? milliseconds : 1);

    return STATUS_SUCCESS;
}
