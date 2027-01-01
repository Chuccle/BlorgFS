#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "plait/plait.h"
}

#include "OpenNode.h"
#include "SchedProof.h"

namespace
{

UNICODE_STRING MakePath(const wchar_t* text)
{
    UNICODE_STRING name;
    name.Buffer = const_cast<PWSTR>(text);
    name.Length = (USHORT)(wcslen(text) * sizeof(wchar_t));
    name.MaximumLength = name.Length;
    return name;
}

static PLAIT_RESULT ExploreReduced(
    PLAIT_BODY Setup, PLAIT_BODY Teardown, void* Context, int MaxSchedules)
{
    PlaitSetReduction(1);

    PLAIT_RESULT result = PlaitExplore(Setup, Teardown, Context, MaxSchedules);

    PlaitSetReduction(0);

    return result;
}

static void ExpectReductionReachesFullOutcomes(
    PLAIT_BODY Setup, PLAIT_BODY Teardown, void* Context,
    const PLAIT_RESULT& Full)
{
    const PLAIT_RESULT result = ExploreReduced(Setup, Teardown, Context, 1000000);

    EXPECT_EQ(0, result.Deadlocks);
    EXPECT_LT(result.Schedules, 1000000) << "the reduced search hit its schedule cap";

    EXPECT_EQ(Full.Outcomes, result.Outcomes)
        << "the reduced search reached a different number of outcomes";
    EXPECT_EQ(Full.OutcomeDigest, result.OutcomeDigest)
        << "the reduced search reached a different set of outcomes";

    printf("[  sched   ] reduced: %d runs, %d pruned, %d outcomes; full: %d outcomes\n",
        result.Schedules, result.Pruned, result.Outcomes, Full.Outcomes);
}

struct TableProof;

struct TableUser
{
    TableProof* Proof;
    BOOLEAN Directory;
    PCOMMON_CONTEXT Has;
};

struct TableProof
{
    PDEVICE_OBJECT Volume;
    UNICODE_STRING Path;
    BOOLEAN HeldDirectory;
    int UserCount;
    TableUser Users[2];

    PCOMMON_CONTEXT Held;
    volatile LONG HeldFreed;
    SIZE_T PoolBefore;
    unsigned Got;

    long Wrong;
    long Apart;
    long LeftBehind;
    long Kept;
    long Replaced;
};

PCOMMON_CONTEXT OpenKind(const TableProof* proof, BOOLEAN isDirectory)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.IsDirectory = isDirectory;

    return OpenNode(&proof->Path, &meta, proof->Volume);
}

void ClosingThread(void* Parameter)
{
    BlorgNodeDereference(((TableProof*)Parameter)->Held);
}

void OpeningThread(void* Parameter)
{
    TableUser* user = (TableUser*)Parameter;
    TableProof* proof = user->Proof;
    const int self = (int)(user - proof->Users);
    const PCOMMON_CONTEXT node = OpenKind(proof, user->Directory);

    PlaitYield();
    PlaitNoteFootprint(&user->Has, sizeof(user->Has), 1);
    PlaitNoteFootprint(&proof->Users[1 - self].Has, sizeof(user->Has), 0);
    PlaitNoteFootprint((const void*)&proof->HeldFreed, sizeof(proof->HeldFreed), 0);

    const PCOMMON_CONTEXT other = proof->Users[1 - self].Has;
    const bool kept = (node == proof->Held && !proof->HeldFreed);

    user->Has = node;
    proof->Wrong += (user->Directory != (BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(node)));
    proof->Apart += (other && other != node && user->Directory == proof->Users[1 - self].Directory);
    proof->Kept += kept;
    proof->Replaced += !kept;
    proof->Got |= (kept ? 1u : 2u) << (2 * self);

    (void)ReadNoFence((const volatile LONG*)node);

    PlaitYield();
    PlaitNoteFootprint(&user->Has, sizeof(user->Has), 1);
    user->Has = nullptr;

    BlorgNodeDereference(node);
}

void TableSetup(void* Parameter)
{
    TableProof* proof = (TableProof*)Parameter;

    proof->PoolBefore = ShimPoolOutstanding();
    proof->HeldFreed = 0;
    proof->Got = 0;
    proof->Held = OpenKind(proof, proof->HeldDirectory);
    ShimWatchFree(proof->Held, &proof->HeldFreed);

    PlaitSpawn(ClosingThread, proof);

    for (int i = 0; i < proof->UserCount; ++i)
    {
        proof->Users[i].Proof = proof;
        proof->Users[i].Has = nullptr;
        PlaitSpawn(OpeningThread, &proof->Users[i]);
    }
}

void TableTeardown(void* Parameter)
{
    TableProof* proof = (TableProof*)Parameter;

    ShimWatchFree(nullptr, nullptr);
    PlaitNoteOutcome(proof->Got);

    proof->LeftBehind += (nullptr != BlorgNodeTableLookup(&proof->Path) || proof->PoolBefore != ShimPoolOutstanding());
}

class NodeTableSchedTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();

        Proof.Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Proof.Volume);
        BlorgNodeTableInit();
        Proof.Path = MakePath(L"\\media\\contended.bin");
    }

    void TearDown() override
    {
        StructsModelDestroyVolume(Proof.Volume);

        KmAssertQuiescent("NodeTableSchedTest teardown");
    }

    TableProof Proof = {};
};

TEST_F(NodeTableSchedTest, NoInterleavingFreesANodeInUseOrLeavesOneBehind)
{
    const struct
    {
        BOOLEAN Held;
        BOOLEAN First;
        BOOLEAN Second;
    } cases[] =
    {
        { FALSE, FALSE, FALSE },
        { TRUE, TRUE, TRUE },
        { FALSE, FALSE, TRUE },
        { TRUE, FALSE, TRUE },
        { FALSE, TRUE, TRUE },
        { TRUE, FALSE, FALSE },
    };

    for (const auto& c : cases)
    {
        Proof.HeldDirectory = c.Held;
        Proof.UserCount = 2;
        Proof.Users[0] = { nullptr, c.First };
        Proof.Users[1] = { nullptr, c.Second };
        Proof.Kept = Proof.Replaced = 0;

        ASSERT_NO_FATAL_FAILURE(Prove(TableSetup, TableTeardown, &Proof));

        EXPECT_EQ(0, Proof.Wrong) << "an open got a node of the other kind";
        EXPECT_EQ(0, Proof.Apart) << "one path had two nodes of one kind";
        EXPECT_EQ(0, Proof.LeftBehind) << "a node outlived its last handle";
        EXPECT_EQ(c.Held == c.First || c.Held == c.Second, 0 < Proof.Kept);
        EXPECT_GT(Proof.Replaced, 0) << "no schedule needed a new node";
    }
}

TEST_F(NodeTableSchedTest, ReductionReachesEveryOutcomeOfAnOpenAgainstTheLastClose)
{
    Proof.UserCount = 1;

    const PLAIT_RESULT full = PlaitExplore(TableSetup, TableTeardown, &Proof, 1000000);

    ASSERT_EQ(0, full.Deadlocks);
    EXPECT_EQ(0, full.Truncated);
    EXPECT_LT(full.Schedules, 1000000) << "hit the schedule cap -- sampled, not exhausted";
    EXPECT_EQ(2, full.Outcomes);
    EXPECT_EQ(0, Proof.Wrong + Proof.LeftBehind);

    ExpectReductionReachesFullOutcomes(TableSetup, TableTeardown, &Proof, full);
}

void TracedWriter(void* Parameter)
{
    BlorgTlsInitializeConnectionState((PTLS_CONNECTION_STATE)Parameter);
}

void TracedSetup(void* Parameter)
{
    PlaitSpawn(TracedWriter, Parameter);
    PlaitSpawn(TracedWriter, Parameter);
}

TEST_F(NodeTableSchedTest, TheCompilerReportsWhatTheDriverTouches)
{
    static TLS_CONNECTION_STATE shared;

    PlaitSetRaceDetection(1);
    KmExpectViolation(KmViolationLifetime);

    PlaitExplore(TracedSetup, nullptr, &shared, 1);

    PlaitSetRaceDetection(0);

    EXPECT_GT(PlaitRaceCount(), 0) << "build the proofs with /p:TraceAccesses=true";
    KmTakeViolation();
}

class SchedulerAudit : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();
    }
};

struct SpinGrantAudit
{
    KM_LOCK Lock;
    volatile long Holders;
    volatile long MaxHolders;
    volatile long DoubleGrants;
};

void SpinGrantThread(void* Parameter)
{
    SpinGrantAudit* audit = (SpinGrantAudit*)Parameter;

    unsigned char oldIrql = KmAcquireLock(&audit->Lock);

    long now = InterlockedIncrement(&audit->Holders);

    long seen = ReadNoFence(&audit->MaxHolders);

    while (now > seen &&
           InterlockedCompareExchange(&audit->MaxHolders, now, seen) != seen)
    {
        seen = ReadNoFence(&audit->MaxHolders);
    }

    if (ReadNoFence(&audit->MaxHolders) > 1)
    {
        InterlockedIncrement(&audit->DoubleGrants);
        return;
    }

    PlaitYield();

    InterlockedDecrement(&audit->Holders);

    if (audit->Lock.OwnerThread != KmThreadId())
    {
        InterlockedIncrement(&audit->DoubleGrants);
        return;
    }

    KmReleaseLock(&audit->Lock, oldIrql);
}

void SpinGrantSetup(void* Parameter)
{
    SpinGrantAudit* audit = (SpinGrantAudit*)Parameter;

    audit->Holders = 0;
    KmInitializeLock(&audit->Lock, "spin-grant-audit");

    PlaitSpawn(SpinGrantThread, audit);
    PlaitSpawn(SpinGrantThread, audit);
}

TEST_F(SchedulerAudit, NoInterleavingDoubleGrantsTheSpinLock)
{
    static SpinGrantAudit audit;

    audit.MaxHolders = 0;
    audit.DoubleGrants = 0;

    PlaitExplore(SpinGrantSetup, nullptr, &audit, 20000);

    EXPECT_EQ(0, ReadNoFence(&audit.DoubleGrants))
        << "an interleaving exists in which two threads held the spin lock "
           "-- claim-after-yield TOCTOU in KmAcquireLock";
}

struct UnwindAudit
{
    ERESOURCE Resource;
};

void UnwindHolderAndVanish(void* Parameter)
{
    UnwindAudit* audit = (UnwindAudit*)Parameter;

    ExAcquireResourceExclusiveLite(&audit->Resource, TRUE);

    // Never released, on purpose.
}

void UnwindWaiter(void* Parameter)
{
    UnwindAudit* audit = (UnwindAudit*)Parameter;

    ExAcquireResourceExclusiveLite(&audit->Resource, TRUE);
}

void UnwindSetup(void* Parameter)
{
    UnwindAudit* audit = (UnwindAudit*)Parameter;

    ExInitializeResourceLite(&audit->Resource);

    PlaitSpawn(UnwindHolderAndVanish, audit);
    PlaitSpawn(UnwindWaiter, audit);
}

TEST_F(SchedulerAudit, DeadlockedScheduleUnwindsPromptly)
{
    static UnwindAudit audit;

    PLAIT_RESULT result =
        PlaitExplore(UnwindSetup, nullptr, &audit, 8);

    EXPECT_GT(result.Deadlocks, 0)
        << "the engineered deadlock never happened -- the repro proves nothing";

    printf("[  sched   ] unwind liveness: %d schedules, %d deadlocks\n",
        result.Schedules, result.Deadlocks);
}

struct WorkItemFailureAudit
{
    PIO_WORKITEM Items[2];
};

void WorkItemFailureAllocate(void* Parameter)
{
    PIO_WORKITEM* item = (PIO_WORKITEM*)Parameter;

    *item = IoAllocateWorkItem(nullptr);
}

void WorkItemFailureSetup(void* Parameter)
{
    WorkItemFailureAudit* audit = (WorkItemFailureAudit*)Parameter;

    audit->Items[0] = nullptr;
    audit->Items[1] = nullptr;
    ShimFailNextWorkItem();

    PlaitSpawn(WorkItemFailureAllocate, &audit->Items[0]);
    PlaitSpawn(WorkItemFailureAllocate, &audit->Items[1]);
}

void WorkItemFailureTeardown(void* Parameter)
{
    WorkItemFailureAudit* audit = (WorkItemFailureAudit*)Parameter;

    PlaitNoteOutcome((nullptr == audit->Items[0]) | ((nullptr == audit->Items[1]) << 1));

    IoFreeWorkItem(audit->Items[0]);
    IoFreeWorkItem(audit->Items[1]);
}

TEST_F(SchedulerAudit, AnInjectedWorkItemFailureOrdersTheAllocators)
{
    static WorkItemFailureAudit audit;

    PLAIT_RESULT full =
        PlaitExplore(WorkItemFailureSetup, WorkItemFailureTeardown, &audit, 1000);
    PLAIT_RESULT reduced =
        ExploreReduced(WorkItemFailureSetup, WorkItemFailureTeardown, &audit, 1000);

    EXPECT_EQ(2, full.Outcomes) << "each allocator should be the one that fails in some order";
    EXPECT_EQ(full.Outcomes, reduced.Outcomes);
}

struct LeakAudit
{
    volatile long Grant;
};

static int LeakFreePredicate(void* Context)
{
    return 0 == ReadNoFence(&((LeakAudit*)Context)->Grant);
}

static void LeakTakeClaim(void* Context)
{
    InterlockedExchange(&((LeakAudit*)Context)->Grant, 1);
}

static void LeakHolderAndVanish(void* Parameter)
{
    LeakAudit* audit = (LeakAudit*)Parameter;

    PlaitWait(LeakFreePredicate, audit, LeakTakeClaim, audit,
        "leak-audit grant");

    // Never released, on purpose.
}

static void LeakSetup(void* Parameter)
{
    LeakAudit* audit = (LeakAudit*)Parameter;

    audit->Grant = 0;

    PlaitSpawn(LeakHolderAndVanish, audit);
}

static void LeakWaitingTeardown(void* Parameter)
{
    LeakAudit* audit = (LeakAudit*)Parameter;

    PlaitWait(LeakFreePredicate, audit, LeakTakeClaim, audit,
        "leak-audit teardown");
}

TEST_F(SchedulerAudit, TeardownWaitOnAReplayLeftHoldFailsLoudly)
{
    static LeakAudit audit;

    KmExpectViolation(KmViolationLifetime);

    PlaitExplore(LeakSetup, LeakWaitingTeardown, &audit, 1);

    EXPECT_EQ(KmViolationLifetime, KmTakeViolation())
        << "the unsatisfiable teardown wait neither failed loudly nor "
           "completed -- replay-left-behind state went unreported";
}

static EX_PUSH_LOCK UnmatchedPushLock;
static ERESOURCE UnmatchedResource;

static void UnmatchedPushReleaseSetup(void* Parameter)
{
    (void)Parameter;

    ExReleasePushLockShared(&UnmatchedPushLock);
}

TEST_F(SchedulerAudit, UnmatchedSharedPushLockReleaseIsRejected)
{
    ExInitializePushLock(&UnmatchedPushLock);

    KmExpectViolation(KmViolationLockOwner);

    PlaitExplore(UnmatchedPushReleaseSetup, nullptr, nullptr, 1);

    EXPECT_EQ(KmViolationLockOwner, KmTakeViolation())
        << "releasing a push lock shared without holding it went unreported";

    EXPECT_EQ(0, UnmatchedPushLock.SchedState)
        << "the rejected release still drove the shared count off zero";
}

static void UnmatchedResourceReleaseSetup(void* Parameter)
{
    (void)Parameter;

    ExReleaseResourceLite(&UnmatchedResource);
}

TEST_F(SchedulerAudit, UnmatchedSharedResourceReleaseIsRejected)
{
    ASSERT_EQ(STATUS_SUCCESS, ExInitializeResourceLite(&UnmatchedResource));

    KmExpectViolation(KmViolationLockOwner);

    PlaitExplore(UnmatchedResourceReleaseSetup, nullptr, nullptr, 1);

    EXPECT_EQ(KmViolationLockOwner, KmTakeViolation())
        << "releasing a resource without holding it went unreported";

    EXPECT_EQ(0, UnmatchedResource.SchedState)
        << "the rejected release still drove the shared count off zero";
}

struct SharedLockAudit
{
    KM_LOCK Lock;
    volatile long Holders;
    volatile long MaxHolders;
};

static void SharedReader(void* Parameter)
{
    SharedLockAudit* audit = (SharedLockAudit*)Parameter;

    KmAcquireLockShared(&audit->Lock);

    long now = InterlockedIncrement(&audit->Holders);

    long seen = ReadNoFence(&audit->MaxHolders);

    while (now > seen &&
           InterlockedCompareExchange(&audit->MaxHolders, now, seen) != seen)
    {
        seen = ReadNoFence(&audit->MaxHolders);
    }

    PlaitYield();

    InterlockedDecrement(&audit->Holders);

    KmReleaseLockShared(&audit->Lock);
}

static void SharedReaderSetup(void* Parameter)
{
    SharedLockAudit* audit = (SharedLockAudit*)Parameter;

    audit->Holders = 0;
    KmInitializeLock(&audit->Lock, "shared-reader-audit");

    PlaitSpawn(SharedReader, audit);
    PlaitSpawn(SharedReader, audit);
}

TEST_F(SchedulerAudit, SharedAcquiresInterleaveCooperatively)
{
    static SharedLockAudit audit;

    audit.MaxHolders = 0;

    PLAIT_RESULT result =
        PlaitExplore(SharedReaderSetup, nullptr, &audit, 20000);

    EXPECT_EQ(0, result.Deadlocks) << "a shared-only workload deadlocked";
    EXPECT_EQ(0, result.Truncated) << "the shared-reader space hit the depth cap";
    EXPECT_LT(result.Schedules, 20000)
        << "hit the schedule cap -- the space was sampled, not exhausted";

    EXPECT_EQ(2, ReadNoFence(&audit.MaxHolders))
        << "no schedule ever held the lock by both readers at once -- the "
           "cooperative shared path is serialising, not sharing";
}

struct DivergenceAudit
{
    volatile long GateForZero;
    volatile long GateForOne;
    int Crossed;
};

static int GateForZeroIsOpen(void* Context)
{
    return 1 == ReadNoFence(&((DivergenceAudit*)Context)->GateForZero);
}

static int GateForOneIsOpen(void* Context)
{
    return 1 == ReadNoFence(&((DivergenceAudit*)Context)->GateForOne);
}

static void GrantAndProceed(void* Context)
{
    (void)Context;
}

static void GatedWorkerZero(void* Parameter)
{
    DivergenceAudit* audit = (DivergenceAudit*)Parameter;

    PlaitWait(GateForZeroIsOpen, audit, GrantAndProceed, audit,
        "divergence gate zero");
}

static void GatedWorkerOne(void* Parameter)
{
    DivergenceAudit* audit = (DivergenceAudit*)Parameter;

    PlaitWait(GateForOneIsOpen, audit, GrantAndProceed, audit,
        "divergence gate one");
}

static void MoverZero(void* Parameter)
{
    DivergenceAudit* audit = (DivergenceAudit*)Parameter;

    volatile long* gate = audit->Crossed ? &audit->GateForOne : &audit->GateForZero;

    InterlockedExchange(gate, 1);
}

static void MoverOne(void* Parameter)
{
    DivergenceAudit* audit = (DivergenceAudit*)Parameter;

    volatile long* gate = audit->Crossed ? &audit->GateForZero : &audit->GateForOne;

    InterlockedExchange(gate, 1);
}

static int DivergenceReplays = 0;

static void DivergenceSetup(void* Parameter)
{
    DivergenceAudit* audit = (DivergenceAudit*)Parameter;

    ++DivergenceReplays;

    audit->Crossed = (0 != (DivergenceReplays % 2));
    audit->GateForZero = 0;
    audit->GateForOne = 0;

    PlaitSpawn(GatedWorkerZero, audit);
    PlaitSpawn(GatedWorkerOne, audit);
    PlaitSpawn(MoverZero, audit);
    PlaitSpawn(MoverOne, audit);
}

TEST_F(SchedulerAudit, ReplayDivergenceInThreadStateIsCaught)
{
    DivergenceAudit audit = {};
    DivergenceReplays = 0;

    KmExpectViolation(KmViolationLifetime);

    PLAIT_RESULT result =
        PlaitExplore(DivergenceSetup, nullptr, &audit, 5000);

    EXPECT_EQ(KmViolationLifetime, KmTakeViolation())
        << "a body whose per-thread states changed across replays -- equal "
           "runnable counts by construction -- went undetected: replay "
           "isolation is not fully checked";

    EXPECT_GT(result.Schedules, 1)
        << "the diverging replay never ran -- the repro proves nothing";
    EXPECT_LT(result.Schedules, 5000)
        << "hit the schedule cap before exhausting the space";
}

struct UnlockedReadAudit
{
    volatile long Left;
    volatile long Right;
    volatile long SawLeft;
    volatile long SawRight;
    volatile long BothSawZero;
};

static void LeftDropper(void* Parameter)
{
    UnlockedReadAudit* audit = (UnlockedReadAudit*)Parameter;

    InterlockedDecrement(&audit->Left);
    audit->SawRight = ReadNoFence(&audit->Right);
}

static void RightDropper(void* Parameter)
{
    UnlockedReadAudit* audit = (UnlockedReadAudit*)Parameter;

    InterlockedDecrement(&audit->Right);
    audit->SawLeft = ReadNoFence(&audit->Left);
}

static void UnlockedReadSetup(void* Parameter)
{
    UnlockedReadAudit* audit = (UnlockedReadAudit*)Parameter;

    audit->Left = 1;
    audit->Right = 1;
    audit->SawLeft = -1;
    audit->SawRight = -1;

    PlaitSpawn(LeftDropper, audit);
    PlaitSpawn(RightDropper, audit);
}

static void UnlockedReadTeardown(void* Parameter)
{
    UnlockedReadAudit* audit = (UnlockedReadAudit*)Parameter;

    if (0 == audit->SawLeft && 0 == audit->SawRight)
    {
        audit->BothSawZero++;
    }
}

TEST_F(SchedulerAudit, UnlockedReadsAreSchedulingPointsUnderAtomicYields)
{
    static UnlockedReadAudit audit;

    audit = {};

    PlaitSetAtomicYields(1);

    PLAIT_RESULT result =
        PlaitExplore(UnlockedReadSetup, UnlockedReadTeardown, &audit, 20000);

    PlaitSetAtomicYields(0);

    EXPECT_LT(result.Schedules, 20000)
        << "hit the schedule cap -- the space was sampled, not exhausted";

    EXPECT_GT(audit.BothSawZero, 0)
        << "no schedule had both drops before both reads -- ReadNoFence is "
           "not a scheduling point";
}

enum class SharedAccess
{
    Or,
    Add64,
    ExchangeAdd64,
    CompareExchangePointer,
    ReadNoFence,
    ReadNoFence64,
    ReadAcquire,
    ReadAcquire64,
    ReadPointerAcquire,
    WriteRelease,
    WriteRelease64,
};

struct SharedAccessAudit
{
    SharedAccess Access;
    volatile long Value;
    volatile LONG64 Value64;
    PVOID volatile Pointer;
};

static void SharedAccessThread(void* Parameter)
{
    SharedAccessAudit* audit = (SharedAccessAudit*)Parameter;

    switch (audit->Access)
    {
    case SharedAccess::Or:
        InterlockedOr(&audit->Value, 1);
        break;
    case SharedAccess::Add64:
        InterlockedAdd64(&audit->Value64, 1);
        break;
    case SharedAccess::ExchangeAdd64:
        InterlockedExchangeAdd64(&audit->Value64, 1);
        break;
    case SharedAccess::CompareExchangePointer:
        InterlockedCompareExchangePointer(&audit->Pointer, audit, nullptr);
        break;
    case SharedAccess::ReadNoFence:
        (void)ReadNoFence(&audit->Value);
        break;
    case SharedAccess::ReadNoFence64:
        (void)ReadNoFence64(&audit->Value64);
        break;
    case SharedAccess::ReadAcquire:
        (void)ReadAcquire(&audit->Value);
        break;
    case SharedAccess::ReadAcquire64:
        (void)ReadAcquire64(&audit->Value64);
        break;
    case SharedAccess::ReadPointerAcquire:
        (void)ReadPointerAcquire(&audit->Pointer);
        break;
    case SharedAccess::WriteRelease:
        WriteRelease(&audit->Value, 1);
        break;
    case SharedAccess::WriteRelease64:
        WriteRelease64(&audit->Value64, 1);
        break;
    }
}

static void SharedAccessSetup(void* Parameter)
{
    SharedAccessAudit* audit = (SharedAccessAudit*)Parameter;

    audit->Value = 0;
    audit->Value64 = 0;
    audit->Pointer = nullptr;

    PlaitSpawn(SharedAccessThread, audit);
    PlaitSpawn(SharedAccessThread, audit);
}

TEST_F(SchedulerAudit, EveryUnlockedSharedAccessIsASchedulingPoint)
{
    static SharedAccessAudit audit;

    const SharedAccess accesses[] = {
        SharedAccess::Or,
        SharedAccess::Add64,
        SharedAccess::ExchangeAdd64,
        SharedAccess::CompareExchangePointer,
        SharedAccess::ReadNoFence,
        SharedAccess::ReadNoFence64,
        SharedAccess::ReadAcquire,
        SharedAccess::ReadAcquire64,
        SharedAccess::ReadPointerAcquire,
        SharedAccess::WriteRelease,
        SharedAccess::WriteRelease64,
    };

    PlaitSetAtomicYields(1);

    for (SharedAccess access : accesses)
    {
        audit.Access = access;

        PLAIT_RESULT result =
            PlaitExplore(SharedAccessSetup, nullptr, &audit, 100);

        EXPECT_GT(result.Schedules, 2)
            << "access " << (int)access << " is not a scheduling point";
    }

    PlaitSetAtomicYields(0);
}

struct QueuedWriterAudit
{
    EX_PUSH_LOCK PushLock;
    ERESOURCE Resource;
    int UseResource;
};

static void RecursiveReader(void* Parameter)
{
    QueuedWriterAudit* audit = (QueuedWriterAudit*)Parameter;

    if (audit->UseResource)
    {
        ExAcquireResourceSharedLite(&audit->Resource, TRUE);
        PlaitYield();
        ExAcquireResourceSharedLite(&audit->Resource, TRUE);
        ExReleaseResourceLite(&audit->Resource);
        ExReleaseResourceLite(&audit->Resource);
        return;
    }

    ExAcquirePushLockShared(&audit->PushLock);
    PlaitYield();
    ExAcquirePushLockShared(&audit->PushLock);
    ExReleasePushLockShared(&audit->PushLock);
    ExReleasePushLockShared(&audit->PushLock);
}

static void QueuedWriter(void* Parameter)
{
    QueuedWriterAudit* audit = (QueuedWriterAudit*)Parameter;

    if (audit->UseResource)
    {
        ExAcquireResourceExclusiveLite(&audit->Resource, TRUE);
        ExReleaseResourceLite(&audit->Resource);
        return;
    }

    ExAcquirePushLockExclusive(&audit->PushLock);
    ExReleasePushLockExclusive(&audit->PushLock);
}

static void QueuedWriterSetup(void* Parameter)
{
    QueuedWriterAudit* audit = (QueuedWriterAudit*)Parameter;

    ExInitializePushLock(&audit->PushLock);
    ExInitializeResourceLite(&audit->Resource);

    PlaitSpawn(RecursiveReader, audit);
    PlaitSpawn(QueuedWriter, audit);
}

TEST_F(SchedulerAudit, QueuedWriterHoldsBackANewPushLockReader)
{
    static QueuedWriterAudit audit;

    audit.UseResource = 0;

    PLAIT_RESULT result =
        PlaitExplore(QueuedWriterSetup, nullptr, &audit, 1000);

    EXPECT_GT(result.Deadlocks, 0)
        << "a shared re-take overtook a queued writer -- the kernel blocks it";
}

TEST_F(SchedulerAudit, QueuedWriterDoesNotHoldBackAnEresourceOwner)
{
    static QueuedWriterAudit audit;

    audit.UseResource = 1;

    PLAIT_RESULT result =
        PlaitExplore(QueuedWriterSetup, nullptr, &audit, 1000);

    EXPECT_EQ(0, result.Deadlocks)
        << "a shared re-take by an owner waited behind a queued writer";
    EXPECT_LT(result.Schedules, 1000)
        << "hit the schedule cap -- the space was sampled, not exhausted";
}

struct NoWaitAudit
{
    ERESOURCE Resource;
    volatile long Refused;
    volatile long Granted;
};

static void NoWaitHolder(void* Parameter)
{
    NoWaitAudit* audit = (NoWaitAudit*)Parameter;

    ExAcquireResourceExclusiveLite(&audit->Resource, TRUE);
    PlaitYield();
    ExReleaseResourceLite(&audit->Resource);
}

static void NoWaitTrier(void* Parameter)
{
    NoWaitAudit* audit = (NoWaitAudit*)Parameter;

    if (!ExAcquireResourceSharedLite(&audit->Resource, FALSE))
    {
        audit->Refused++;
        return;
    }

    audit->Granted++;
    ExReleaseResourceLite(&audit->Resource);
}

static void NoWaitSetup(void* Parameter)
{
    NoWaitAudit* audit = (NoWaitAudit*)Parameter;

    ExInitializeResourceLite(&audit->Resource);

    PlaitSpawn(NoWaitHolder, audit);
    PlaitSpawn(NoWaitTrier, audit);
}

TEST_F(SchedulerAudit, AcquireThatMayNotWaitFailsWhileHeld)
{
    static NoWaitAudit audit;

    audit.Refused = 0;
    audit.Granted = 0;

    PLAIT_RESULT result =
        PlaitExplore(NoWaitSetup, nullptr, &audit, 1000);

    EXPECT_EQ(0, result.Deadlocks);
    EXPECT_LT(result.Schedules, 1000)
        << "hit the schedule cap -- the space was sampled, not exhausted";
    EXPECT_GT(audit.Refused, 0) << "no schedule refused the acquire while it was held";
    EXPECT_GT(audit.Granted, 0) << "no schedule granted the acquire while it was free";
}

TEST_F(SchedulerAudit, ReductionStillFindsADeadlockThatNeedsOneOrder)
{
    static QueuedWriterAudit audit;

    audit.UseResource = 0;

    const PLAIT_RESULT full =
        PlaitExplore(QueuedWriterSetup, nullptr, &audit, 1000);
    const PLAIT_RESULT reduced =
        ExploreReduced(QueuedWriterSetup, nullptr, &audit, 1000);

    ASSERT_GT(full.Deadlocks, 0);
    EXPECT_GT(reduced.Deadlocks, 0)
        << "the reduction skipped the only order in which a queued writer "
           "holds back a reader's re-take";
}

struct FreedBlockAudit
{
    volatile long* Block;
};

static void BlockFreer(void* Parameter)
{
    ExFreePool((PVOID)((FreedBlockAudit*)Parameter)->Block);
}

static void BlockReader(void* Parameter)
{
    (void)ReadNoFence(((FreedBlockAudit*)Parameter)->Block);
}

static void FreedBlockSetup(void* Parameter)
{
    FreedBlockAudit* audit = (FreedBlockAudit*)Parameter;

    audit->Block = (volatile long*)ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(long), 'tduA');

    PlaitSpawn(BlockFreer, audit);
    PlaitSpawn(BlockReader, audit);
}

TEST_F(SchedulerAudit, ReadOfAFreedPoolBlockIsReported)
{
    static FreedBlockAudit audit;

    KmExpectViolation(KmViolationPool);

    PlaitExplore(FreedBlockSetup, nullptr, &audit, 1000);

    EXPECT_EQ(KmViolationPool, KmTakeViolation())
        << "a read of a freed pool block went unreported";
}

}
