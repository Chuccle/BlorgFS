//
// Implementation of the kernel rule model. See KernelModel.h for what it
// enforces and why each rule is worth enforcing.
//

#include "KernelModel.h"
#include "Scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

#define KM_PASSIVE_LEVEL  0
#define KM_APC_LEVEL      1
#define KM_DISPATCH_LEVEL 2

#define KM_MAX_LOCKS      2048
#define KM_MAX_HELD       16

///////////////////////////////////////////////////////////////////////////
// Per-thread state
///////////////////////////////////////////////////////////////////////////

//
// One of these per modelled thread. IRQL and the held-lock stack are
// per-thread because that is what they are in the kernel: a completion
// running at DISPATCH on another processor must not observe the issuing
// thread's PASSIVE.
//
typedef struct _KM_THREAD_STATE
{
    unsigned char Irql;
    int HeldLocks[KM_MAX_HELD];
    int HeldCount;

    //
    // Generic per-modelled-thread slots for shim state that NT keeps
    // per thread (the top-level IRP, and the one being dispatched).
    // Follows whatever identity scheme is active -- see KmThreadState.
    //
    void* Scratch[2];

    KM_APC_STATE Apc;
} KM_THREAD_STATE;

//
// volatile because the init handshake below spins on it from other
// threads with nothing but Sleep(0) in the loop, and its address never
// escapes -- a release optimizer is entitled to hoist that load out of
// the loop and turn a rare race into an infinite spin. Debug builds
// mask this; release builds would hang.
//
static volatile DWORD ThreadStateSlot = TLS_OUT_OF_INDEXES;
static long ThreadStateSlotInit = 0;

//
// Under the fiber executor every modelled thread -- including the
// explorer itself during Setup and Teardown -- has a slot in this plain
// array, keyed by logical index. Fibers share one OS thread, so TLS
// would alias them all onto a single state; see Scheduler.c's identity
// notes. Slot KM_SCHED_MAX_THREADS is the explorer's own.
//
static KM_THREAD_STATE SchedThreadStates[KM_SCHED_MAX_THREADS + 1];

static KM_THREAD_STATE* KmThreadState(void)
{
    if (KmSchedActive())
    {
        const int me = KmSchedSelfIndex();
        return &SchedThreadStates[(me >= 0) ? me : KM_SCHED_MAX_THREADS];
    }

    // Real-thread tests: one state per OS thread via TLS, as before.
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

void KmResetPerThreadModelState(void)
{
    //
    // Fibers are pooled across replays, so their state must be zeroed
    // at each replay boundary. Real-thread TLS state belongs to live
    // threads in non-exploration tests and is deliberately untouched.
    //
    ZeroMemory(SchedThreadStates, sizeof(SchedThreadStates));
}

///////////////////////////////////////////////////////////////////////////
// Violations
///////////////////////////////////////////////////////////////////////////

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

///////////////////////////////////////////////////////////////////////////
// IRQL
///////////////////////////////////////////////////////////////////////////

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

///////////////////////////////////////////////////////////////////////////
// Locks and order tracking
///////////////////////////////////////////////////////////////////////////

//
// Adjacency matrix over lock ids: Order[a][b] means some thread has been
// observed acquiring b while holding a. A new edge whose reverse already
// exists is an AB/BA inversion -- a deadlock that has not happened yet
// but can. Reporting it at the moment the inversion is created is the
// whole value: the deadlock itself may need a one-in-a-million
// interleaving to actually occur.
//
static unsigned char LockOrder[KM_MAX_LOCKS][KM_MAX_LOCKS];
static const char* LockNames[KM_MAX_LOCKS];
static const KM_LOCK* SpinLocks[KM_MAX_LOCKS]; // The spin lock that has each id
static long NextLockId = 0;

//
// The ids each id shares an edge with, in either direction, so clearing an
// id's edges touches only the edges it has. Clearing a full row and column
// instead walks a 2 KB-strided column through all 4 MB of LockOrder, and an
// exploration whose Setup re-initialises a 256-bucket table does that 256
// times per replay -- 2 ms of every replay spent zeroing entries that were
// already zero. An id with more partners than fit is marked overflowed and
// cleared the full way, so a short list costs speed, never an edge.
//
#define KM_MAX_LOCK_PARTNERS 32

static unsigned short LockPartners[KM_MAX_LOCKS][KM_MAX_LOCK_PARTNERS];
static unsigned char LockPartnerCount[KM_MAX_LOCKS];
static unsigned char LockPartnerOverflow[KM_MAX_LOCKS];

//
// Ids returned by KmReleaseLockId, reused before any new one is minted.
//
static int FreeLockIds[KM_MAX_LOCKS];
static int FreeLockIdCount = 0;
static int LockIdRecycling = 1;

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

void KmSetLockIdRecycling(int Enabled)
{
    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);
    LockIdRecycling = Enabled;
    LeaveCriticalSection(&OrderCs);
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

//
// Removes every edge into and out of Id. Called under OrderCs.
//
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

//
// Clears the observed-order edges. Deliberately does NOT reset the id
// counter: locks created by an earlier test are still live and still hold
// their ids, so handing id 1 out again would give two live locks one
// identity in the graph. Ids come back through KmReleaseLockId instead,
// when a lock is destroyed or re-initialised.
//
void KmResetLockOrder(void)
{
    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    //
    // Every id with an edge was handed out by KmAllocateLockId, which
    // never returns one above NextLockId, so that bound covers the graph.
    //
    const long minted = (NextLockId < KM_MAX_LOCKS) ? NextLockId : KM_MAX_LOCKS - 1;

    for (int id = 1; id <= minted; ++id)
    {
        KmClearLockEdges(id);
    }

    LeaveCriticalSection(&OrderCs);
}

//
// The id a spin lock had before the driver zeroed the structure it is in and
// initialised it again, as BlorgDiskCacheIndexInitialize does, or 0. The
// lock that had it is gone, since this one is where it was.
//
static int KmSpinLockIdAt(const KM_LOCK* Lock)
{
    const long minted = (NextLockId < KM_MAX_LOCKS) ? NextLockId : KM_MAX_LOCKS - 1;

    for (int id = 1; id <= minted; ++id)
    {
        if (Lock == SpinLocks[id])
        {
            return id;
        }
    }

    return 0;
}

void KmInitializeLock(KM_LOCK* Lock, const char* Name)
{
    KmSchedNoteFootprint(Lock, 1, 1);

    const int previousId = Lock->Initialized ? Lock->Id : KmSpinLockIdAt(Lock);

    memset(Lock, 0, sizeof(*Lock));
    InitializeCriticalSection(&Lock->Cs);
    Lock->SchedState = 0;
    Lock->Initialized = 1;
    Lock->Name = Name ? Name : "unnamed";

    //
    // Through KmRenewLockId, never straight off the counter: ids are
    // recycled when a lock is destroyed, and a second source would hand
    // the same id to two live locks. They would then share a row in the
    // order graph, and the inversions reported against them would be
    // about a lock pairing that never existed.
    //
    Lock->Id = KmRenewLockId(previousId);

    if (Lock->Id <= 0 || Lock->Id >= KM_MAX_LOCKS)
    {
        return;
    }

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);
    LockNames[Lock->Id] = Lock->Name;
    SpinLocks[Lock->Id] = Lock;
    LeaveCriticalSection(&OrderCs);
}

//
// Records the edges from every lock this thread already holds to the one
// it is about to take, and reports an inversion if the reverse edge is
// already known.
//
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

            //
            // Both ends record the edge, so it goes when either id does.
            // An edge already recorded the other way round is already in
            // both lists.
            //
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

//
// Removes the most recent hold of Id, not whatever is on top. Locks are not
// always released in reverse order of acquisition, and popping the top on
// an out-of-order release would leave the released lock on the stack and
// drop the one still held: later acquisitions would then record edges from
// a lock nobody holds and miss edges from one that is held, which is an
// AB/BA deadlock the model never reports. Past KM_MAX_HELD the entries are
// not stored, so the top is all there is to drop.
//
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

//
// Records an acquisition of a lock the model does not own. The id space
// is shared with KM_LOCK's, so a spin lock and a push lock taken in both
// orders is detected exactly like two spin locks would be.
//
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
    if (!LockIdRecycling || Id <= 0 || Id >= KM_MAX_LOCKS)
    {
        return;
    }

    KmSchedNoteFootprint(&NextLockId, sizeof(NextLockId), 1);

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    //
    // The order edges go with the id. A reused id inheriting the previous
    // lock's edges would invent inversions between locks that never
    // coexisted.
    //
    KmClearLockEdges(Id);

    LockNames[Id] = NULL;
    SpinLocks[Id] = NULL;

    if (FreeLockIdCount < KM_MAX_LOCKS)
    {
        FreeLockIds[FreeLockIdCount++] = Id;
    }

    LeaveCriticalSection(&OrderCs);
}

void KmReleaseSpinLocksIn(const void* Block, size_t Size)
{
    if (!LockIdRecycling)
    {
        return;
    }

    const uintptr_t start = (uintptr_t)Block;
    const long minted = (NextLockId < KM_MAX_LOCKS) ? NextLockId : KM_MAX_LOCKS - 1;

    for (int id = 1; id <= minted; ++id)
    {
        if (SpinLocks[id] && (uintptr_t)SpinLocks[id] - start < Size)
        {
            KmReleaseLockId(id);
        }
    }
}

//
// Re-initialising a lock keeps its id, with the edges and name the id had
// cleared, whether or not ids are being recycled. The lock is the same
// object, so no other lock can be using the identity, and this is what a
// release followed by an allocation does while recycling is on. While it
// is off, the release was dropped and every re-initialisation minted a
// fresh id: DiskCacheTest re-initialises the path cache's 512 bucket
// locks in each SetUp, and ran out of ids in the third test after its own
// exploration had switched recycling off.
//
int KmRenewLockId(int Id)
{
    if (Id <= 0 || Id >= KM_MAX_LOCKS)
    {
        return KmAllocateLockId();
    }

    KmSchedNoteFootprint(&NextLockId, sizeof(NextLockId), 1);

    KmEnsureOrderCs();
    EnterCriticalSection(&OrderCs);

    KmClearLockEdges(Id);

    LockNames[Id] = NULL;

    LeaveCriticalSection(&OrderCs);

    return Id;
}

int KmAllocateLockId(void)
{
    //
    // Which id a lock gets depends on the order locks were minted and
    // retired in, so the steps that do either do not commute.
    //
    KmSchedNoteFootprint(&NextLockId, sizeof(NextLockId), 1);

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

//
// Runs inside KmSchedWaitUntilClaim while the caller still holds the
// baton, so no other modelled thread can run between the free-check and
// this claim. Claiming anywhere else -- in particular on return from a
// wait that has already yielded the baton -- is how two threads ended up
// holding one spin lock.
//
static void KmSpinLockClaim(void* Context)
{
    KM_LOCK* lock = (KM_LOCK*)Context;

    KmSchedNoteAcquire(lock);

    lock->SchedState = 1;
    lock->OwnerThread = KmSchedThreadId();
}

//
// Runs inside KmSchedWaitUntilClaim under the baton, same argument as
// KmSpinLockClaim. Without this branch a shared acquire took the
// CRITICAL_SECTION even under exploration, where an OS-blocking enter on
// a lock another fiber holds across its yield parks the only host thread
// forever.
//
static void KmSpinLockSharedClaim(void* Context)
{
    KmSchedNoteAcquire(Context);

    ((KM_LOCK*)Context)->SchedState++;
}

static int LocksRetired = 0;
static int LocksRetiredBy = -1;

void KmRetireLocks(void)
{
    LocksRetired = 1;
    LocksRetiredBy = KmSchedSelfIndex();
}

unsigned char KmAcquireLock(KM_LOCK* Lock)
{
    if (LocksRetired && KmSchedSelfIndex() >= 0 && KmSchedSelfIndex() != LocksRetiredBy)
    {
        KmReportViolation(KmViolationLifetime, "%s taken after the teardown that waits for its last user returned", Lock->Name);
    }

    KmSchedAtomicYield();

    KmRequireIrqlAtMost(KM_DISPATCH_LEVEL, "KeAcquireSpinLock");

    KM_THREAD_STATE* state = KmThreadState();

    if (Lock->OwnerThread == KmSchedThreadId())
    {
        KmReportViolation(KmViolationLockRecursion,
            "recursive acquisition of spin lock '%s' -- self-deadlock", Lock->Name);
    }

    KmRecordOrder(Lock->Id);

    //
    // Under exploration the spin lock is a flag and a yield, so a waiter
    // is simply not scheduled until the holder releases -- and, more to
    // the point, every acquire and release becomes a scheduling point, so
    // the explorer can preempt inside a critical section rather than only
    // between whole threads. The claim runs under the baton, immediately
    // after the free-check: see KmSpinLockClaim for why it must not move.
    //
    if (KmSchedActive())
    {
        KmSchedWaitUntilClaim(KmLockFreePredicate, Lock, KmSpinLockClaim, Lock, "spin lock");
    }
    else
    {
        EnterCriticalSection(&Lock->Cs);
    }

    unsigned char old = state->Irql;

    //
    // A spin lock raises to DISPATCH for as long as it is held. Modelling
    // that is what makes "took a paged resource under a spin lock"
    // detectable rather than invisible.
    //
    if (state->Irql < KM_DISPATCH_LEVEL)
    {
        state->Irql = KM_DISPATCH_LEVEL;
    }

    Lock->OwnerThread = KmSchedThreadId();
    Lock->OwnerPreviousIrql = old;

    KmPushHeld(Lock->Id);

    return old;
}

void KmReleaseLock(KM_LOCK* Lock, unsigned char OldIrql)
{
    if (Lock->OwnerThread != KmSchedThreadId())
    {
        KmReportViolation(KmViolationLockOwner,
            "spin lock '%s' released by a thread that does not hold it", Lock->Name);
        return;
    }

    KmPopHeld(Lock->Id);

    Lock->OwnerThread = 0;

    KM_THREAD_STATE* state = KmThreadState();
    state->Irql = OldIrql;

    if (KmSchedActive())
    {
        Lock->SchedState = 0;
        KmSchedNoteRelease(Lock);
        KmSchedYield();
        return;
    }

    LeaveCriticalSection(&Lock->Cs);
}

void KmAcquireLockShared(KM_LOCK* Lock)
{
    KmSchedAtomicYield();

    //
    // Push locks are APC_LEVEL-or-below and must be held inside a
    // critical region; the IRQL check is what catches the classic
    // "guarded a paged structure from a DISPATCH path" mistake.
    //
    KmRequireIrqlAtMost(KM_APC_LEVEL, "ExAcquirePushLockShared");

    KmRecordOrder(Lock->Id);

    if (KmSchedActive())
    {
        KmSchedWaitUntilClaim(KmLockSharablePredicate, Lock,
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

    if (KmSchedActive())
    {
        if (Lock->SchedState <= 0)
        {
            KmReportViolation(KmViolationLockOwner,
                "spin lock '%s' released shared without a shared hold", Lock->Name);
            return;
        }

        Lock->SchedState--;
        KmSchedNoteRelease(Lock);
        KmSchedYield();
        return;
    }

    LeaveCriticalSection(&Lock->Cs);
}

///////////////////////////////////////////////////////////////////////////
// DPCs
///////////////////////////////////////////////////////////////////////////

static KM_DPC* DpcQueueHead = NULL;
static KM_DPC* DpcQueueTail = NULL;
static CRITICAL_SECTION DpcCs;
static long DpcCsInit = 0;
static volatile long DpcsPending = 0; // Queued or running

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

//
// The kernel allows only one queued instance of a given DPC object; a
// second insert while the first is pending returns FALSE and does
// nothing. Drivers rely on that for dedup, so the model has to reproduce
// it rather than queueing twice.
//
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

    KmSchedNoteFootprint((const void*)&DpcsPending, sizeof(DpcsPending), 1);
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

        //
        // DPCs run at DISPATCH_LEVEL by definition. Running them at the
        // caller's level would let a DPC routine take a paged lock and
        // the model would say nothing.
        //
        KM_THREAD_STATE* state = KmThreadState();
        unsigned char saved = state->Irql;
        state->Irql = KM_DISPATCH_LEVEL;

        dpc->Routine(dpc, dpc->Context, NULL, NULL);

        state->Irql = saved;
        ran++;

        KmSchedNoteFootprint((const void*)&DpcsPending, sizeof(DpcsPending), 1);
        InterlockedDecrement(&DpcsPending);
    }
}

static int KmDpcsIdle(void* Context)
{
    (void)Context;

    KmSchedNoteFootprint((const void*)&DpcsPending, sizeof(DpcsPending), 0);

    return 0 == DpcsPending;
}

static void KmDpcsClaim(void* Context)
{
    (void)Context;
}

void KmFlushDpcs(void)
{
    KmRequireIrqlAtMost(KM_PASSIVE_LEVEL, "KeFlushQueuedDpcs");

    if (KmSchedActive())
    {
        KmSchedWaitUntilClaim(KmDpcsIdle, NULL, KmDpcsClaim, NULL, "queued DPCs to finish");
        return;
    }

    while (0 != DpcsPending)
    {
        KmDrainDpcs();
        Sleep(0);
    }
}

///////////////////////////////////////////////////////////////////////////
// Virtual clock and timers
///////////////////////////////////////////////////////////////////////////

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

    //
    // Negative due times are relative to now, positive absolute -- the
    // kernel's convention, which the driver's SocketArmTimeout relies on
    // (it passes a negative 100ns count).
    //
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

        KmSchedNoteFootprint(timer, sizeof(*timer), 1);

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

///////////////////////////////////////////////////////////////////////////
// Lifetime accounting
///////////////////////////////////////////////////////////////////////////

static volatile long ObjectCounts[KmObjectMax];

//
// The floor KmResetObjects() and KmAssertQuiescent() compare against
// instead of zero. Exists for objects a ::testing::Environment allocates
// once for the whole binary's lifetime (StatisticsEnvironment's counter
// table, PathCacheEnvironment's cache state) -- those are legitimately
// still live through every individual test's reset and teardown, and
// without a floor a per-test ShimReset() would silently drop them from
// the ledger, then the first later call that frees one trips "destroyed
// more times than created" for an object the model no longer remembers
// creating.
//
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

///////////////////////////////////////////////////////////////////////////
// Threads
///////////////////////////////////////////////////////////////////////////

struct _KM_THREAD
{
    HANDLE Handle;
    PKM_THREAD_ROUTINE Routine;
    void* Context;
};

static DWORD WINAPI KmThreadTrampoline(LPVOID Parameter)
{
    KM_THREAD* thread = (KM_THREAD*)Parameter;

    //
    // A fresh thread starts at PASSIVE, like any kernel thread. Its own
    // TLS state is created on first use inside the routine.
    //
    KmThreadState()->Irql = KM_PASSIVE_LEVEL;

    thread->Routine(thread->Context);

    return 0;
}

KM_THREAD* KmStartThread(PKM_THREAD_ROUTINE Routine, void* Context)
{
    if (KmSchedActive())
    {
        //
        // A real thread inside an exploration breaks the one-runner
        // model: nothing schedules it, and its writes race the baton.
        //
        KmReportViolation(KmViolationLifetime,
            "KmStartThread under systematic exploration -- use KmSchedSpawn");
        return NULL;
    }

    KM_THREAD* thread = (KM_THREAD*)calloc(1, sizeof(KM_THREAD));

    thread->Routine = Routine;
    thread->Context = Context;
    thread->Handle = CreateThread(NULL, 0, KmThreadTrampoline, thread, 0, NULL);

    return thread;
}

void KmJoinThread(KM_THREAD* Thread)
{
    if (!Thread)
    {
        return;
    }

    if (KmSchedActive())
    {
        KmReportViolation(KmViolationLifetime,
            "KmJoinThread under systematic exploration");
        return;
    }

    WaitForSingleObject(Thread->Handle, INFINITE);
    CloseHandle(Thread->Handle);
    free(Thread);
}

void KmInitializeBarrier(KM_BARRIER* Barrier, long Target)
{
    Barrier->Count = 0;
    Barrier->Target = Target;
}

void KmBarrierWait(KM_BARRIER* Barrier)
{
    KmSchedNoteFootprint(&Barrier->Count, sizeof(Barrier->Count), 1);
    InterlockedIncrement(&Barrier->Count);

    while (Barrier->Count < Barrier->Target)
    {
        if (KmSchedActive())
        {
            //
            // A spinning fiber never yields the host thread, so the
            // thread being waited for could never run; wait
            // cooperatively instead. The re-read starts a new step.
            //
            KmSchedYield();
            KmSchedNoteFootprint(&Barrier->Count, sizeof(Barrier->Count), 0);
        }
        else
        {
            //
            // Pause rather than burn the whole slice: on a hyperthread
            // sibling the thread being waited for shares this core's
            // execution resources, and a tight spin starves exactly the
            // thread whose progress would end the spin.
            //
            YieldProcessor();
        }
    }
}

void KmJitter(void)
{
    if (KmSchedActive())
    {
        //
        // Jitter exists to widen race windows; under the executor the
        // equivalent of giving up the processor is handing another
        // modelled thread the baton here.
        //
        KmSchedYield();
        return;
    }

    //
    // SwitchToThread rather than a spin: it actually gives up the
    // remainder of the quantum to another runnable thread on this
    // processor, which is what widens a race window. A spin on a
    // many-core box just burns one core while the other thread runs
    // undisturbed on another.
    //
    SwitchToThread();
}

///////////////////////////////////////////////////////////////////////////
// Lifecycle
///////////////////////////////////////////////////////////////////////////

void KmReset(void)
{
    KmResetClock();
    KmResetObjects();
    KmResetLockOrder();
    LocksRetired = 0;

    ExpectedViolation = KmViolationNone;
    RecordedViolation = KmViolationNone;

    KmThreadState()->Irql = KM_PASSIVE_LEVEL;
    KmThreadState()->HeldCount = 0;
}
