#include "KernelModel.h"
#include "plait/plait.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/asan_interface.h>
#else
#define ASAN_POISON_MEMORY_REGION(Address, Size) ((void)(Address))
#define ASAN_UNPOISON_MEMORY_REGION(Address, Size) ((void)(Address))
#endif

#define KM_PASSIVE_LEVEL  0
#define KM_APC_LEVEL      1
#define KM_DISPATCH_LEVEL 2

#define KM_MAX_LOCKS      2048
#define KM_MAX_HELD       16

typedef struct _KM_THREAD_STATE
{
    unsigned char Irql;
    int HeldLocks[KM_MAX_HELD];
    int HeldCount;

    void* Scratch[2];

    KM_APC_STATE Apc;
} KM_THREAD_STATE;

// volatile: a release build would hoist the load out of the spin.
static volatile DWORD ThreadStateSlot = TLS_OUT_OF_INDEXES;
static long ThreadStateSlotInit = 0;

static KM_THREAD_STATE SchedThreadStates[PLAIT_MAX_THREADS + 1];

static KM_THREAD_STATE* KmThreadState(void)
{
    if (PlaitActive())
    {
        const int me = PlaitSelf();
        return &SchedThreadStates[(me >= 0) ? me : PLAIT_MAX_THREADS];
    }

    if (0 == InterlockedCompareExchange(&ThreadStateSlotInit, 1, 0))
    {
        ThreadStateSlot = TlsAlloc();
    }

    while (TLS_OUT_OF_INDEXES == ThreadStateSlot)
    {
        Sleep(0);
    }

    KM_THREAD_STATE* state = (KM_THREAD_STATE*)TlsGetValue(ThreadStateSlot);

    if (!state)
    {
        state = (KM_THREAD_STATE*)calloc(1, sizeof(KM_THREAD_STATE));
        state->Irql = KM_PASSIVE_LEVEL;
        TlsSetValue(ThreadStateSlot, state);
    }

    return state;
}

void* KmGetThreadScratch(int Slot)
{
    return KmThreadState()->Scratch[Slot];
}

void KmSetThreadScratch(int Slot, void* Value)
{
    KmThreadState()->Scratch[Slot] = Value;
}

KM_APC_STATE* KmApcState(void)
{
    return &KmThreadState()->Apc;
}

static void* RetiredHead = NULL;

void KmHeapFree(void* Block)
{
    if (!Block || !PlaitActive())
    {
        free(Block);
        return;
    }

    *(void**)Block = RetiredHead;
    RetiredHead = Block;
    ASAN_POISON_MEMORY_REGION(Block, _msize(Block));
}

void* KmAllocateNode(size_t Size)
{
    void* const node = calloc(1, Size);

    PlaitNoteAllocation(node, Size);

    return node;
}

void KmFreeNode(void* Node)
{
    PlaitNoteFree(Node);
    KmHeapFree(Node);
}

unsigned long KmThreadId(void)
{
    return (PlaitSelf() >= 0) ? PlaitThreadId() : GetCurrentThreadId();
}

static void ResetRunState(void)
{
    ZeroMemory(SchedThreadStates, sizeof(SchedThreadStates));

    while (RetiredHead)
    {
        void* const block = RetiredHead;

        ASAN_UNPOISON_MEMORY_REGION(block, _msize(block));
        RetiredHead = *(void**)block;
        free(block);
    }
}

static KM_VIOLATION ExpectedViolation = KmViolationNone;
static KM_VIOLATION RecordedViolation = KmViolationNone;

void KmExpectViolation(KM_VIOLATION Kind)
{
    ExpectedViolation = Kind;
    RecordedViolation = KmViolationNone;
}

KM_VIOLATION KmTakeViolation(void)
{
    KM_VIOLATION taken = RecordedViolation;
    RecordedViolation = KmViolationNone;
    ExpectedViolation = KmViolationNone;
    return taken;
}

void KmReportViolation(KM_VIOLATION Kind, const char* Format, ...)
{
    va_list args;
    va_start(args, Format);

    if (ExpectedViolation == Kind)
    {
        RecordedViolation = Kind;
        va_end(args);
        return;
    }

    fprintf(stderr, "\n[kernel-model] VIOLATION: ");
    vfprintf(stderr, Format, args);
    fprintf(stderr, "\n");

    va_end(args);
    fflush(stderr);

    abort();
}

unsigned char KmGetIrql(void)
{
    return KmThreadState()->Irql;
}

void KmSetIrql(unsigned char Irql)
{
    KmThreadState()->Irql = Irql;
}

unsigned char KmRaiseIrql(unsigned char NewIrql)
{
    KM_THREAD_STATE* state = KmThreadState();

    if (NewIrql < state->Irql)
    {
        KmReportViolation(KmViolationIrql,
            "KeRaiseIrql to %u below current %u", NewIrql, state->Irql);
    }

    unsigned char old = state->Irql;
    state->Irql = NewIrql;
    return old;
}

void KmLowerIrql(unsigned char OldIrql)
{
    KM_THREAD_STATE* state = KmThreadState();

    if (OldIrql > state->Irql)
    {
        KmReportViolation(KmViolationIrql,
            "KeLowerIrql to %u above current %u", OldIrql, state->Irql);
    }

    state->Irql = OldIrql;
}

void KmRequireIrqlAtMost(unsigned char Max, const char* Api)
{
    KM_THREAD_STATE* state = KmThreadState();

    if (state->Irql > Max)
    {
        KmReportViolation(KmViolationIrql,
            "%s called at IRQL %u, contract is <= %u", Api, state->Irql, Max);
    }
}

static unsigned char LockOrder[KM_MAX_LOCKS][KM_MAX_LOCKS];
static const char* LockNames[KM_MAX_LOCKS];
static const void* Locks[KM_MAX_LOCKS];
static long NextLockId = 0;

#define KM_MAX_LOCK_PARTNERS 32

static unsigned short LockPartners[KM_MAX_LOCKS][KM_MAX_LOCK_PARTNERS];
static unsigned char LockPartnerCount[KM_MAX_LOCKS];
static unsigned char LockPartnerOverflow[KM_MAX_LOCKS];

static int FreeLockIds[KM_MAX_LOCKS];
static int FreeLockIdCount = 0;

static CRITICAL_SECTION OrderCs;
static long OrderCsInit = 0;

static void KmEnsureOrderCs(void)
{
    if (0 == InterlockedCompareExchange(&OrderCsInit, 1, 0))
    {
        InitializeCriticalSection(&OrderCs);
        InterlockedExchange(&OrderCsInit, 2);
    }

    while (2 != InterlockedCompareExchange(&OrderCsInit, 2, 2))
    {
        Sleep(0);
    }
}

static void KmAddLockPartner(int Id, int Partner)
{
    if (LockPartnerOverflow[Id])
    {
        return;
    }

    if (LockPartnerCount[Id] == KM_MAX_LOCK_PARTNERS)
    {
        LockPartnerOverflow[Id] = 1;
        return;
    }

    LockPartners[Id][LockPartnerCount[Id]++] = (unsigned short)Partner;
}

static void KmRemoveLockPartner(int Id, int Partner)
{
    for (int i = 0; i < LockPartnerCount[Id]; ++i)
    {
        if (LockPartners[Id][i] == Partner)
        {
            LockPartners[Id][i] = LockPartners[Id][--LockPartnerCount[Id]];
            return;
        }
    }
}

static void KmClearLockEdges(int Id)
{
    if (LockPartnerOverflow[Id])
    {
        for (int i = 0; i < KM_MAX_LOCKS; ++i)
        {
            if (LockOrder[Id][i] || LockOrder[i][Id])
            {
                LockOrder[Id][i] = 0;
                LockOrder[i][Id] = 0;
                KmRemoveLockPartner(i, Id);
            }
        }

        LockPartnerOverflow[Id] = 0;
    }
    else
    {
        for (int i = 0; i < LockPartnerCount[Id]; ++i)
        {
            const int partner = LockPartners[Id][i];

            LockOrder[Id][partner] = 0;
            LockOrder[partner][Id] = 0;
            KmRemoveLockPartner(partner, Id);
        }
    }

    LockPartnerCount[Id] = 0;
}

// Not the id counter: earlier locks still hold their ids.
void KmResetLockOrder(void)
{
    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    const long minted = (NextLockId < KM_MAX_LOCKS) ? NextLockId : KM_MAX_LOCKS - 1;

    for (int id = 1; id <= minted; ++id)
    {
        KmClearLockEdges(id);
    }

    LeaveCriticalSection(&OrderCs);
}

static int KmLockIdAt(const void* Lock)
{
    const long minted = (NextLockId < KM_MAX_LOCKS) ? NextLockId : KM_MAX_LOCKS - 1;

    for (int id = 1; id <= minted; ++id)
    {
        if (Lock == Locks[id])
        {
            return id;
        }
    }

    return 0;
}

void KmInitializeLock(KM_LOCK* Lock, const char* Name)
{
    PlaitNoteFootprint(Lock, 1, 1);

    const int previousId = Lock->Initialized ? Lock->Id : 0;

    memset(Lock, 0, sizeof(*Lock));
    InitializeCriticalSection(&Lock->Cs);
    Lock->SchedState = 0;
    Lock->Initialized = 1;
    Lock->Name = Name ? Name : "unnamed";

    Lock->Id = KmRenewLockId(Lock, previousId);

    if (Lock->Id <= 0 || Lock->Id >= KM_MAX_LOCKS)
    {
        return;
    }

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);
    LockNames[Lock->Id] = Lock->Name;
    LeaveCriticalSection(&OrderCs);
}

static void KmRecordOrder(int AcquiringId)
{
    KM_THREAD_STATE* state = KmThreadState();

    if (AcquiringId <= 0 || AcquiringId >= KM_MAX_LOCKS)
    {
        return;
    }

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    for (int i = 0; i < state->HeldCount; ++i)
    {
        int heldId = state->HeldLocks[i];

        if (heldId <= 0 || heldId >= KM_MAX_LOCKS || heldId == AcquiringId)
        {
            continue;
        }

        if (LockOrder[AcquiringId][heldId])
        {
            LeaveCriticalSection(&OrderCs);

            KmReportViolation(KmViolationLockOrder,
                "lock order inversion: taking '%s' while holding '%s', but the "
                "reverse order was already observed -- AB/BA deadlock",
                LockNames[AcquiringId] ? LockNames[AcquiringId] : "?",
                LockNames[heldId] ? LockNames[heldId] : "?");

            EnterCriticalSection(&OrderCs);
        }

        if (!LockOrder[heldId][AcquiringId])
        {
            LockOrder[heldId][AcquiringId] = 1;

            if (!LockOrder[AcquiringId][heldId])
            {
                KmAddLockPartner(heldId, AcquiringId);
                KmAddLockPartner(AcquiringId, heldId);
            }
        }
    }

    LeaveCriticalSection(&OrderCs);
}

static void KmPushHeld(int Id)
{
    KM_THREAD_STATE* state = KmThreadState();

    if (state->HeldCount < KM_MAX_HELD)
    {
        state->HeldLocks[state->HeldCount] = Id;
    }

    state->HeldCount++;
}

static void KmPopHeld(int Id)
{
    KM_THREAD_STATE* state = KmThreadState();

    if (state->HeldCount <= 0)
    {
        return;
    }

    if (state->HeldCount <= KM_MAX_HELD)
    {
        for (int i = state->HeldCount - 1; i >= 0; --i)
        {
            if (state->HeldLocks[i] == Id)
            {
                memmove(&state->HeldLocks[i], &state->HeldLocks[i + 1],
                    (size_t)(state->HeldCount - 1 - i) * sizeof(state->HeldLocks[0]));
                break;
            }
        }
    }

    state->HeldCount--;
}

int KmLocksHeld(void)
{
    return KmThreadState()->HeldCount;
}

int KmHoldsLock(int Id)
{
    KM_THREAD_STATE* state = KmThreadState();
    const int stored = (state->HeldCount < KM_MAX_HELD) ? state->HeldCount : KM_MAX_HELD;

    for (int i = 0; i < stored; ++i)
    {
        if (state->HeldLocks[i] == Id)
        {
            return 1;
        }
    }

    return 0;
}

void KmNoteLockAcquire(int Id, const char* Name)
{
    if (Id > 0 && Id < KM_MAX_LOCKS)
    {
        KmEnsureOrderCs();

        if (!LockNames[Id])
        {
            LockNames[Id] = Name;
        }
    }

    KmRecordOrder(Id);
    KmPushHeld(Id);
}

void KmNoteLockRelease(int Id)
{
    KmPopHeld(Id);
}

void KmReleaseLockId(int Id)
{
    if (Id <= 0 || Id >= KM_MAX_LOCKS)
    {
        return;
    }

    PlaitNoteFootprint(&NextLockId, sizeof(NextLockId), 1);

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    KmClearLockEdges(Id);

    LockNames[Id] = NULL;
    Locks[Id] = NULL;

    if (FreeLockIdCount < KM_MAX_LOCKS)
    {
        FreeLockIds[FreeLockIdCount++] = Id;
    }

    LeaveCriticalSection(&OrderCs);
}

void KmReleaseLocksIn(const void* Block, size_t Size)
{
    const uintptr_t start = (uintptr_t)Block;
    const long minted = (NextLockId < KM_MAX_LOCKS) ? NextLockId : KM_MAX_LOCKS - 1;

    for (int id = 1; id <= minted; ++id)
    {
        if (Locks[id] && (uintptr_t)Locks[id] - start < Size)
        {
            KmReleaseLockId(id);
        }
    }
}

void KmForgetLocksIn(const void* Block, size_t Size)
{
    const uintptr_t start = (uintptr_t)Block;

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    const long minted = (NextLockId < KM_MAX_LOCKS) ? NextLockId : KM_MAX_LOCKS - 1;

    for (int id = 1; id <= minted; ++id)
    {
        if (Locks[id] && (uintptr_t)Locks[id] - start < Size)
        {
            Locks[id] = NULL;
        }
    }

    LeaveCriticalSection(&OrderCs);
}

int KmRenewLockId(const void* Lock, int Id)
{
    if (Id <= 0)
    {
        Id = KmLockIdAt(Lock);
    }

    if (Id <= 0 || Id >= KM_MAX_LOCKS)
    {
        Id = KmAllocateLockId();
    }

    PlaitNoteFootprint(&NextLockId, sizeof(NextLockId), 1);

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    KmClearLockEdges(Id);

    LockNames[Id] = NULL;
    Locks[Id] = Lock;

    LeaveCriticalSection(&OrderCs);

    return Id;
}

int KmAllocateLockId(void)
{
    PlaitNoteFootprint(&NextLockId, sizeof(NextLockId), 1);

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    if (FreeLockIdCount > 0)
    {
        const int recycled = FreeLockIds[--FreeLockIdCount];
        LeaveCriticalSection(&OrderCs);
        return recycled;
    }

    LeaveCriticalSection(&OrderCs);

    int id = (int)InterlockedIncrement(&NextLockId);

    if (id >= KM_MAX_LOCKS)
    {
        KmReportViolation(KmViolationLifetime, "more than %d locks modelled", KM_MAX_LOCKS);
        return 0;
    }

    return id;
}

static int KmLockFreePredicate(void* Context)
{
    return ((KM_LOCK*)Context)->SchedState == 0;
}

static int KmLockSharablePredicate(void* Context)
{
    return ((KM_LOCK*)Context)->SchedState >= 0;
}

static void KmSpinLockClaim(void* Context)
{
    KM_LOCK* lock = (KM_LOCK*)Context;

    PlaitNoteAcquire(lock);

    lock->SchedState = 1;
    lock->OwnerThread = KmThreadId();
}

static void KmSpinLockSharedClaim(void* Context)
{
    PlaitNoteAcquire(Context);

    ((KM_LOCK*)Context)->SchedState++;
}

static int LocksRetired = 0;
static int LocksRetiredBy = -1;

void KmRetireLocks(void)
{
    LocksRetired = 1;
    LocksRetiredBy = PlaitSelf();
}

unsigned char KmAcquireLock(KM_LOCK* Lock)
{
    if (LocksRetired && PlaitSelf() >= 0 && PlaitSelf() != LocksRetiredBy)
    {
        KmReportViolation(KmViolationLifetime, "%s taken after the teardown that waits for its last user returned", Lock->Name);
    }

    KmRequireIrqlAtMost(KM_DISPATCH_LEVEL, "KeAcquireSpinLock");

    if (0 == Lock->Id)
    {
        KmReportViolation(KmViolationLifetime, "a spin lock was taken before it was initialised");
    }

    KM_THREAD_STATE* state = KmThreadState();

    if (Lock->OwnerThread == KmThreadId())
    {
        KmReportViolation(KmViolationLockRecursion,
            "recursive acquisition of spin lock '%s' -- self-deadlock", Lock->Name);
    }

    KmRecordOrder(Lock->Id);

    if (PlaitActive())
    {
        PlaitWait(KmLockFreePredicate, Lock, KmSpinLockClaim, Lock, "spin lock");
    }
    else
    {
        EnterCriticalSection(&Lock->Cs);
    }

    unsigned char old = state->Irql;

    if (state->Irql < KM_DISPATCH_LEVEL)
    {
        state->Irql = KM_DISPATCH_LEVEL;
    }

    Lock->OwnerThread = KmThreadId();
    Lock->OwnerPreviousIrql = old;

    KmPushHeld(Lock->Id);

    return old;
}

void KmReleaseLock(KM_LOCK* Lock, unsigned char OldIrql)
{
    if (Lock->OwnerThread != KmThreadId())
    {
        KmReportViolation(KmViolationLockOwner,
            "spin lock '%s' released by a thread that does not hold it", Lock->Name);
        return;
    }

    KmPopHeld(Lock->Id);

    Lock->OwnerThread = 0;

    KM_THREAD_STATE* state = KmThreadState();
    state->Irql = OldIrql;

    if (PlaitActive())
    {
        Lock->SchedState = 0;
        PlaitNoteRelease(Lock);
        PlaitYield();
        return;
    }

    LeaveCriticalSection(&Lock->Cs);
}

void KmAcquireLockShared(KM_LOCK* Lock)
{
    KmRequireIrqlAtMost(KM_APC_LEVEL, "ExAcquirePushLockShared");

    KmRecordOrder(Lock->Id);

    if (PlaitActive())
    {
        PlaitWait(KmLockSharablePredicate, Lock,
            KmSpinLockSharedClaim, Lock, "spin lock shared");
        KmPushHeld(Lock->Id);
        return;
    }

    EnterCriticalSection(&Lock->Cs);

    KmPushHeld(Lock->Id);
}

void KmReleaseLockShared(KM_LOCK* Lock)
{
    KmPopHeld(Lock->Id);

    if (PlaitActive())
    {
        if (Lock->SchedState <= 0)
        {
            KmReportViolation(KmViolationLockOwner,
                "spin lock '%s' released shared without a shared hold", Lock->Name);
            return;
        }

        Lock->SchedState--;
        PlaitNoteRelease(Lock);
        PlaitYield();
        return;
    }

    LeaveCriticalSection(&Lock->Cs);
}

static KM_DPC* DpcQueueHead = NULL;
static KM_DPC* DpcQueueTail = NULL;
static CRITICAL_SECTION DpcCs;
static long DpcCsInit = 0;
static volatile long DpcsPending = 0;

static void KmEnsureDpcCs(void)
{
    if (0 == InterlockedCompareExchange(&DpcCsInit, 1, 0))
    {
        InitializeCriticalSection(&DpcCs);
        InterlockedExchange(&DpcCsInit, 2);
    }

    while (2 != InterlockedCompareExchange(&DpcCsInit, 2, 2))
    {
        Sleep(0);
    }
}

void KmInitializeDpc(KM_DPC* Dpc, PKM_DPC_ROUTINE Routine, void* Context)
{
    memset(Dpc, 0, sizeof(*Dpc));
    Dpc->Routine = Routine;
    Dpc->Context = Context;
}

BOOLEAN KmInsertQueueDpc(KM_DPC* Dpc, void* Arg1, void* Arg2)
{
    (void)Arg1;
    (void)Arg2;

    KmEnsureDpcCs();
    EnterCriticalSection(&DpcCs);

    if (Dpc->Queued)
    {
        LeaveCriticalSection(&DpcCs);
        return FALSE;
    }

    Dpc->Queued = 1;
    Dpc->Next = NULL;

    if (DpcQueueTail)
    {
        DpcQueueTail->Next = Dpc;
    }
    else
    {
        DpcQueueHead = Dpc;
    }

    DpcQueueTail = Dpc;

    PlaitNoteFootprint((const void*)&DpcsPending, sizeof(DpcsPending), 1);
    InterlockedIncrement(&DpcsPending);

    LeaveCriticalSection(&DpcCs);

    return TRUE;
}

int KmDrainDpcs(void)
{
    int ran = 0;

    for (;;)
    {
        KmEnsureDpcCs();
        EnterCriticalSection(&DpcCs);

        KM_DPC* dpc = DpcQueueHead;

        if (dpc)
        {
            DpcQueueHead = dpc->Next;

            if (!DpcQueueHead)
            {
                DpcQueueTail = NULL;
            }

            dpc->Queued = 0;
            dpc->Next = NULL;
        }

        LeaveCriticalSection(&DpcCs);

        if (!dpc)
        {
            return ran;
        }

        KM_THREAD_STATE* state = KmThreadState();
        unsigned char saved = state->Irql;
        state->Irql = KM_DISPATCH_LEVEL;

        dpc->Routine(dpc, dpc->Context, NULL, NULL);

        state->Irql = saved;
        ran++;

        PlaitNoteFootprint((const void*)&DpcsPending, sizeof(DpcsPending), 1);
        InterlockedDecrement(&DpcsPending);
    }
}

static int KmDpcsIdle(void* Context)
{
    (void)Context;

    PlaitNoteFootprint((const void*)&DpcsPending, sizeof(DpcsPending), 0);

    return 0 == DpcsPending;
}

static void KmDpcsClaim(void* Context)
{
    (void)Context;
}

void KmFlushDpcs(void)
{
    KmRequireIrqlAtMost(KM_PASSIVE_LEVEL, "KeFlushQueuedDpcs");

    if (PlaitActive())
    {
        PlaitWait(KmDpcsIdle, NULL, KmDpcsClaim, NULL, "queued DPCs to finish");
        return;
    }

    while (0 != DpcsPending)
    {
        KmDrainDpcs();
        Sleep(0);
    }
}

static volatile long long VirtualNow = 0;
static KM_TIMER* TimerListHead = NULL;

void KmResetClock(void)
{
    KmEnsureDpcCs();
    EnterCriticalSection(&DpcCs);
    VirtualNow = 0;
    TimerListHead = NULL;
    LeaveCriticalSection(&DpcCs);
}

void KmInitializeTimer(KM_TIMER* Timer)
{
    memset(Timer, 0, sizeof(*Timer));
}

BOOLEAN KmSetTimer(KM_TIMER* Timer, long long DueTime, KM_DPC* Dpc)
{
    KmEnsureDpcCs();
    EnterCriticalSection(&DpcCs);

    BOOLEAN wasArmed = Timer->Armed ? TRUE : FALSE;

    Timer->DueTime = (DueTime < 0) ? (VirtualNow - DueTime) : DueTime;
    Timer->Dpc = Dpc;

    if (!Timer->Armed)
    {
        Timer->Armed = 1;
        Timer->Next = TimerListHead;
        TimerListHead = Timer;
    }

    LeaveCriticalSection(&DpcCs);

    return wasArmed;
}

BOOLEAN KmCancelTimer(KM_TIMER* Timer)
{
    KmEnsureDpcCs();
    EnterCriticalSection(&DpcCs);

    BOOLEAN wasArmed = Timer->Armed ? TRUE : FALSE;

    if (Timer->Armed)
    {
        KM_TIMER** link = &TimerListHead;

        while (*link && *link != Timer)
        {
            link = &(*link)->Next;
        }

        if (*link == Timer)
        {
            *link = Timer->Next;
        }

        Timer->Armed = 0;
        Timer->Next = NULL;
    }

    LeaveCriticalSection(&DpcCs);

    return wasArmed;
}

long long KmTime(void)
{
    return VirtualNow;
}

int KmAdvanceTime(long long Milliseconds)
{
    KmEnsureDpcCs();
    EnterCriticalSection(&DpcCs);

    VirtualNow += Milliseconds * 10000LL;

    int fired = 0;
    KM_TIMER** link = &TimerListHead;

    while (*link)
    {
        KM_TIMER* timer = *link;

        PlaitNoteFootprint(timer, sizeof(*timer), 1);

        if (timer->DueTime <= VirtualNow)
        {
            *link = timer->Next;
            timer->Armed = 0;
            timer->Next = NULL;

            if (timer->Dpc)
            {
                LeaveCriticalSection(&DpcCs);
                KmInsertQueueDpc(timer->Dpc, NULL, NULL);
                EnterCriticalSection(&DpcCs);
            }

            fired++;
            link = &TimerListHead;
            continue;
        }

        link = &timer->Next;
    }

    LeaveCriticalSection(&DpcCs);

    KmDrainDpcs();

    return fired;
}

static volatile long ObjectCounts[KmObjectMax];

static long ObjectFloor[KmObjectMax];

static const char* const ObjectNames[KmObjectMax] =
{
    "pool allocation",
    "IRP",
    "work item",
    "MDL",
    "socket"
};

void KmObjectCreated(KM_OBJECT Kind)
{
    InterlockedIncrement(&ObjectCounts[Kind]);
}

void KmObjectDestroyed(KM_OBJECT Kind)
{
    if (InterlockedDecrement(&ObjectCounts[Kind]) < 0)
    {
        KmReportViolation(KmViolationLifetime,
            "%s destroyed more times than created", ObjectNames[Kind]);
    }
}

long KmObjectsLive(KM_OBJECT Kind)
{
    return ObjectCounts[Kind] - ObjectFloor[Kind];
}

void KmAssertQuiescent(const char* Where)
{
    for (int i = 0; i < KmObjectMax; ++i)
    {
        if (ObjectCounts[i] != ObjectFloor[i])
        {
            KmReportViolation(KmViolationLifetime,
                "%s: %ld %s(s) still live -- not quiescent",
                Where, ObjectCounts[i] - ObjectFloor[i], ObjectNames[i]);
        }
    }
}

void KmResetObjects(void)
{
    for (int i = 0; i < KmObjectMax; ++i)
    {
        ObjectCounts[i] = ObjectFloor[i];
    }
}

void KmAbsorbBaseline(void)
{
    for (int i = 0; i < KmObjectMax; ++i)
    {
        ObjectFloor[i] = ObjectCounts[i];
    }
}

static void OnSchedulerFailure(PLAIT_FAILURE Kind, const char* Message)
{
    KmReportViolation((PlaitUseAfterFree == Kind) ? KmViolationPool : KmViolationLifetime, "%s", Message);
}

void KmReset(void)
{
    PlaitSetFailureHandler(OnSchedulerFailure);
    PlaitSetReplayHook(ResetRunState);
    KmResetClock();
    KmResetObjects();
    KmResetLockOrder();
    LocksRetired = 0;

    ExpectedViolation = KmViolationNone;
    RecordedViolation = KmViolationNone;

    KmThreadState()->Irql = KM_PASSIVE_LEVEL;
    KmThreadState()->HeldCount = 0;
}
