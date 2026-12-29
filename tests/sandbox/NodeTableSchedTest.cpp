#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "Scheduler.h"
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

static KM_SCHED_RESULT ExploreReduced(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context, int MaxSchedules)
{
    KmSchedSetReduction(1);

    KM_SCHED_RESULT result = KmExploreInterleavings(Setup, Teardown, Context, MaxSchedules);

    KmSchedSetReduction(0);

    return result;
}

static void ExpectReductionReachesFullOutcomes(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context,
    const KM_SCHED_RESULT& Full)
{
    const KM_SCHED_RESULT result = ExploreReduced(Setup, Teardown, Context, 1000000);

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

    KmSchedYield();
    KmSchedNoteFootprint(&user->Has, sizeof(user->Has), 1);
    KmSchedNoteFootprint(&proof->Users[1 - self].Has, sizeof(user->Has), 0);
    KmSchedNoteFootprint((const void*)&proof->HeldFreed, sizeof(proof->HeldFreed), 0);

    const PCOMMON_CONTEXT other = proof->Users[1 - self].Has;
    const bool kept = (node == proof->Held && !proof->HeldFreed);

    user->Has = node;
    proof->Wrong += (user->Directory != (BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(node)));
    proof->Apart += (other && other != node && user->Directory == proof->Users[1 - self].Directory);
    proof->Kept += kept;
    proof->Replaced += !kept;
    proof->Got |= (kept ? 1u : 2u) << (2 * self);

    (void)ReadNoFence((const volatile LONG*)node);

    KmSchedYield();
    KmSchedNoteFootprint(&user->Has, sizeof(user->Has), 1);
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

    KmSchedSpawn(ClosingThread, proof);

    for (int i = 0; i < proof->UserCount; ++i)
    {
        proof->Users[i].Proof = proof;
        proof->Users[i].Has = nullptr;
        KmSchedSpawn(OpeningThread, &proof->Users[i]);
    }
}

void TableTeardown(void* Parameter)
{
    TableProof* proof = (TableProof*)Parameter;

    ShimWatchFree(nullptr, nullptr);
    KmSchedNoteOutcome(proof->Got);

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

    const KM_SCHED_RESULT full = KmExploreInterleavings(TableSetup, TableTeardown, &Proof, 1000000);

    ASSERT_EQ(0, full.Deadlocks);
    EXPECT_EQ(0, full.Truncated);
    EXPECT_LT(full.Schedules, 1000000) << "hit the schedule cap -- sampled, not exhausted";
    EXPECT_EQ(2, full.Outcomes);
    EXPECT_EQ(0, Proof.Wrong + Proof.LeftBehind);

    ExpectReductionReachesFullOutcomes(TableSetup, TableTeardown, &Proof, full);
}

namespace {

struct RaceControlProof
{
    long Value;
};

void RacyWriter(void* Parameter)
{
    RaceControlProof* proof = (RaceControlProof*)Parameter;

    for (int i = 0; i < 3; ++i)
    {
        KmSchedNoteAccess(&proof->Value, 1);
        proof->Value++;
        KmSchedYield();
    }
}

void RaceControlSetup(void* Parameter)
{
    KmSchedSpawn(RacyWriter, Parameter);
    KmSchedSpawn(RacyWriter, Parameter);
}

void RaceControlTeardown(void* Parameter)
{
    (void)Parameter;
}

}

TEST(SchedulerAudit, RaceDetectorFlagsUnsynchronizedAccess)
{
    RaceControlProof proof = {};
    proof.Value = 0;

    KmSchedSetRaceDetection(1);
    KmExpectViolation(KmViolationLifetime);

    KmExploreInterleavings(RaceControlSetup, RaceControlTeardown, &proof, 20);

    KmSchedSetRaceDetection(0);

    EXPECT_GT(KmSchedRaceCount(), 0)
        << "the race detector never fired on a deliberately racy body";
    EXPECT_EQ(KmViolationLifetime, KmTakeViolation())
        << "the detector fired but the model did not record the violation";
}

void TracedWriter(void* Parameter)
{
    BlorgTlsInitializeConnectionState((PTLS_CONNECTION_STATE)Parameter);
}

void TracedSetup(void* Parameter)
{
    KmSchedSpawn(TracedWriter, Parameter);
    KmSchedSpawn(TracedWriter, Parameter);
}

TEST_F(NodeTableSchedTest, TheCompilerReportsWhatTheDriverTouches)
{
    static TLS_CONNECTION_STATE shared;

    KmSchedSetRaceDetection(1);
    KmExpectViolation(KmViolationLifetime);

    KmExploreInterleavings(TracedSetup, RaceControlTeardown, &shared, 1);

    KmSchedSetRaceDetection(0);

    EXPECT_GT(KmSchedRaceCount(), 0) << "build the proofs with /p:TraceAccesses=true";
    KmTakeViolation();
}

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

    KmSchedYield();

    InterlockedDecrement(&audit->Holders);

    if (audit->Lock.OwnerThread != KmSchedThreadId())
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

    KmSchedSpawn(SpinGrantThread, audit);
    KmSchedSpawn(SpinGrantThread, audit);
}

TEST(SchedulerAudit, NoInterleavingDoubleGrantsTheSpinLock)
{
    static SpinGrantAudit audit;

    audit.MaxHolders = 0;
    audit.DoubleGrants = 0;

    KmExploreInterleavings(SpinGrantSetup, nullptr, &audit, 20000);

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

    KmSchedSpawn(UnwindHolderAndVanish, audit);
    KmSchedSpawn(UnwindWaiter, audit);
}

TEST(SchedulerAudit, DeadlockedScheduleUnwindsPromptly)
{
    static UnwindAudit audit;

    KM_SCHED_RESULT result =
        KmExploreInterleavings(UnwindSetup, nullptr, &audit, 8);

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

    KmSchedSpawn(WorkItemFailureAllocate, &audit->Items[0]);
    KmSchedSpawn(WorkItemFailureAllocate, &audit->Items[1]);
}

void WorkItemFailureTeardown(void* Parameter)
{
    WorkItemFailureAudit* audit = (WorkItemFailureAudit*)Parameter;

    KmSchedNoteOutcome((nullptr == audit->Items[0]) | ((nullptr == audit->Items[1]) << 1));

    IoFreeWorkItem(audit->Items[0]);
    IoFreeWorkItem(audit->Items[1]);
}

TEST(SchedulerAudit, AnInjectedWorkItemFailureOrdersTheAllocators)
{
    static WorkItemFailureAudit audit;

    KM_SCHED_RESULT full =
        KmExploreInterleavings(WorkItemFailureSetup, WorkItemFailureTeardown, &audit, 1000);
    KM_SCHED_RESULT reduced =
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

    KmSchedWaitUntilClaim(LeakFreePredicate, audit, LeakTakeClaim, audit,
        "leak-audit grant");

    // Never released, on purpose.
}

static void LeakSetup(void* Parameter)
{
    LeakAudit* audit = (LeakAudit*)Parameter;

    audit->Grant = 0;

    KmSchedSpawn(LeakHolderAndVanish, audit);
}

static void LeakWaitingTeardown(void* Parameter)
{
    LeakAudit* audit = (LeakAudit*)Parameter;

    KmSchedWaitUntilClaim(LeakFreePredicate, audit, LeakTakeClaim, audit,
        "leak-audit teardown");
}

TEST(SchedulerAudit, TeardownWaitOnAReplayLeftHoldFailsLoudly)
{
    static LeakAudit audit;

    KmExpectViolation(KmViolationLifetime);

    KmExploreInterleavings(LeakSetup, LeakWaitingTeardown, &audit, 1);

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

TEST(SchedulerAudit, UnmatchedSharedPushLockReleaseIsRejected)
{
    ExInitializePushLock(&UnmatchedPushLock);

    KmExpectViolation(KmViolationLockOwner);

    KmExploreInterleavings(UnmatchedPushReleaseSetup, nullptr, nullptr, 1);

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

TEST(SchedulerAudit, UnmatchedSharedResourceReleaseIsRejected)
{
    ASSERT_EQ(STATUS_SUCCESS, ExInitializeResourceLite(&UnmatchedResource));

    KmExpectViolation(KmViolationLockOwner);

    KmExploreInterleavings(UnmatchedResourceReleaseSetup, nullptr, nullptr, 1);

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

    KmSchedYield();

    InterlockedDecrement(&audit->Holders);

    KmReleaseLockShared(&audit->Lock);
}

static void SharedReaderSetup(void* Parameter)
{
    SharedLockAudit* audit = (SharedLockAudit*)Parameter;

    audit->Holders = 0;
    KmInitializeLock(&audit->Lock, "shared-reader-audit");

    KmSchedSpawn(SharedReader, audit);
    KmSchedSpawn(SharedReader, audit);
}

TEST(SchedulerAudit, SharedAcquiresInterleaveCooperatively)
{
    static SharedLockAudit audit;

    audit.MaxHolders = 0;

    KM_SCHED_RESULT result =
        KmExploreInterleavings(SharedReaderSetup, nullptr, &audit, 20000);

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

    KmSchedWaitUntilClaim(GateForZeroIsOpen, audit, GrantAndProceed, audit,
        "divergence gate zero");
}

static void GatedWorkerOne(void* Parameter)
{
    DivergenceAudit* audit = (DivergenceAudit*)Parameter;

    KmSchedWaitUntilClaim(GateForOneIsOpen, audit, GrantAndProceed, audit,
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

    KmSchedSpawn(GatedWorkerZero, audit);
    KmSchedSpawn(GatedWorkerOne, audit);
    KmSchedSpawn(MoverZero, audit);
    KmSchedSpawn(MoverOne, audit);
}

TEST(SchedulerAudit, ReplayDivergenceInThreadStateIsCaught)
{
    DivergenceAudit audit = {};
    DivergenceReplays = 0;

    KmExpectViolation(KmViolationLifetime);

    KM_SCHED_RESULT result =
        KmExploreInterleavings(DivergenceSetup, nullptr, &audit, 5000);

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

    KmSchedSpawn(LeftDropper, audit);
    KmSchedSpawn(RightDropper, audit);
}

static void UnlockedReadTeardown(void* Parameter)
{
    UnlockedReadAudit* audit = (UnlockedReadAudit*)Parameter;

    if (0 == audit->SawLeft && 0 == audit->SawRight)
    {
        audit->BothSawZero++;
    }
}

TEST(SchedulerAudit, UnlockedReadsAreSchedulingPointsUnderAtomicYields)
{
    static UnlockedReadAudit audit;

    audit = {};

    KmSchedSetAtomicYields(1);

    KM_SCHED_RESULT result =
        KmExploreInterleavings(UnlockedReadSetup, UnlockedReadTeardown, &audit, 20000);

    KmSchedSetAtomicYields(0);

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

    KmSchedSpawn(SharedAccessThread, audit);
    KmSchedSpawn(SharedAccessThread, audit);
}

TEST(SchedulerAudit, EveryUnlockedSharedAccessIsASchedulingPoint)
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

    KmSchedSetAtomicYields(1);

    for (SharedAccess access : accesses)
    {
        audit.Access = access;

        KM_SCHED_RESULT result =
            KmExploreInterleavings(SharedAccessSetup, nullptr, &audit, 100);

        EXPECT_GT(result.Schedules, 2)
            << "access " << (int)access << " is not a scheduling point";
    }

    KmSchedSetAtomicYields(0);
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
        KmSchedYield();
        ExAcquireResourceSharedLite(&audit->Resource, TRUE);
        ExReleaseResourceLite(&audit->Resource);
        ExReleaseResourceLite(&audit->Resource);
        return;
    }

    ExAcquirePushLockShared(&audit->PushLock);
    KmSchedYield();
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

    KmSchedSpawn(RecursiveReader, audit);
    KmSchedSpawn(QueuedWriter, audit);
}

TEST(SchedulerAudit, QueuedWriterHoldsBackANewPushLockReader)
{
    static QueuedWriterAudit audit;

    audit.UseResource = 0;

    KM_SCHED_RESULT result =
        KmExploreInterleavings(QueuedWriterSetup, nullptr, &audit, 1000);

    EXPECT_GT(result.Deadlocks, 0)
        << "a shared re-take overtook a queued writer -- the kernel blocks it";
}

TEST(SchedulerAudit, QueuedWriterDoesNotHoldBackAnEresourceOwner)
{
    static QueuedWriterAudit audit;

    audit.UseResource = 1;

    KM_SCHED_RESULT result =
        KmExploreInterleavings(QueuedWriterSetup, nullptr, &audit, 1000);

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
    KmSchedYield();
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

    KmSchedSpawn(NoWaitHolder, audit);
    KmSchedSpawn(NoWaitTrier, audit);
}

TEST(SchedulerAudit, AcquireThatMayNotWaitFailsWhileHeld)
{
    static NoWaitAudit audit;

    audit.Refused = 0;
    audit.Granted = 0;

    KM_SCHED_RESULT result =
        KmExploreInterleavings(NoWaitSetup, nullptr, &audit, 1000);

    EXPECT_EQ(0, result.Deadlocks);
    EXPECT_LT(result.Schedules, 1000)
        << "hit the schedule cap -- the space was sampled, not exhausted";
    EXPECT_GT(audit.Refused, 0) << "no schedule refused the acquire while it was held";
    EXPECT_GT(audit.Granted, 0) << "no schedule granted the acquire while it was free";
}

struct LostUpdateAudit
{
    volatile long Counter;
};

static void UnlockedIncrementer(void* Parameter)
{
    LostUpdateAudit* audit = (LostUpdateAudit*)Parameter;

    const long seen = ReadNoFence(&audit->Counter);
    WriteRelease(&audit->Counter, seen + 1);
}

static void LostUpdateSetup(void* Parameter)
{
    LostUpdateAudit* audit = (LostUpdateAudit*)Parameter;

    audit->Counter = 0;

    KmSchedSpawn(UnlockedIncrementer, audit);
    KmSchedSpawn(UnlockedIncrementer, audit);
    KmSchedSpawn(UnlockedIncrementer, audit);
}

static void LostUpdateTeardown(void* Parameter)
{
    KmSchedNoteOutcome((unsigned __int64)((LostUpdateAudit*)Parameter)->Counter);
}

TEST(SchedulerAudit, ReductionReachesEveryOutcomeOfALostUpdate)
{
    static LostUpdateAudit audit;

    KmSchedSetAtomicYields(1);

    const KM_SCHED_RESULT full =
        KmExploreInterleavings(LostUpdateSetup, LostUpdateTeardown, &audit, 100000);
    const KM_SCHED_RESULT reduced =
        ExploreReduced(LostUpdateSetup, LostUpdateTeardown, &audit, 100000);

    KmSchedSetAtomicYields(0);

    ASSERT_LT(full.Schedules, 100000) << "the full space was sampled, not exhausted";
    EXPECT_EQ(3, full.Outcomes) << "three incrementers end on 1, 2 or 3";
    EXPECT_EQ(full.Outcomes, reduced.Outcomes);
    EXPECT_EQ(full.OutcomeDigest, reduced.OutcomeDigest)
        << "the reduced exploration reached a different set of outcomes";
    EXPECT_LT(reduced.Schedules, full.Schedules);
}

struct LitmusAudit
{
    KM_SCHED_BODY Left;
    KM_SCHED_BODY Right;
    volatile long X;
    volatile long Y;
    long Seen0;
    long Seen1;
    unsigned int SeenPairs;
};

static void LitmusSetup(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    audit->X = 0;
    audit->Y = 0;
    audit->Seen0 = 0;
    audit->Seen1 = 0;

    KmSchedSpawn(audit->Left, audit);
    KmSchedSpawn(audit->Right, audit);
}

static void LitmusTeardown(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    KmSchedNoteOutcome((unsigned __int64)(audit->Seen0 | (audit->Seen1 << 4)));
}

static int LitmusOutcomes(KM_SCHED_BODY Left, KM_SCHED_BODY Right, int Weak)
{
    static LitmusAudit audit;

    audit.Left = Left;
    audit.Right = Right;

    KmSchedSetAtomicYields(1);
    KmSchedSetWeakMemory(Weak);

    const KM_SCHED_RESULT full = KmExploreInterleavings(LitmusSetup, LitmusTeardown, &audit, 100000);
    const KM_SCHED_RESULT reduced = ExploreReduced(LitmusSetup, LitmusTeardown, &audit, 100000);

    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);

    EXPECT_LT(full.Schedules, 100000) << "the full space was sampled, not exhausted";
    EXPECT_EQ(full.Outcomes, reduced.Outcomes);
    EXPECT_EQ(full.OutcomeDigest, reduced.OutcomeDigest)
        << "the reduced exploration reached a different set of outcomes";

    return full.Outcomes;
}

static void IndependentLoadStoreX(void* Parameter)
{
    LitmusAudit* audit = C_CAST(LitmusAudit*, Parameter);
    audit->Seen0 = KmSchedIndependentRelaxedLoadStore(&audit->Y, &audit->X, 1);
}

static void IndependentLoadStoreY(void* Parameter)
{
    LitmusAudit* audit = C_CAST(LitmusAudit*, Parameter);
    audit->Seen1 = KmSchedIndependentRelaxedLoadStore(&audit->X, &audit->Y, 1);
}

static void LoadBufferingTeardown(void* Parameter)
{
    LitmusAudit* audit = C_CAST(LitmusAudit*, Parameter);
    EXPECT_TRUE(0 == audit->Seen0 || 1 == audit->Seen0);
    EXPECT_TRUE(0 == audit->Seen1 || 1 == audit->Seen1);
    audit->SeenPairs |= 1u << (audit->Seen0 + 2 * audit->Seen1);
    LitmusTeardown(Parameter);
}

static void LoadBufferingOutcomes(int Weak, unsigned int Expected)
{
    static LitmusAudit audit;
    audit.Left = IndependentLoadStoreX;
    audit.Right = IndependentLoadStoreY;
    audit.SeenPairs = 0;
    KmSchedSetAtomicYields(1);
    KmSchedSetWeakMemory(Weak);
    KmSchedSetReduction(0);
    const KM_SCHED_RESULT full = KmExploreInterleavings(LitmusSetup, LoadBufferingTeardown,
        &audit, 100000);
    EXPECT_EQ(Expected, audit.SeenPairs);
    audit.SeenPairs = 0;
    const KM_SCHED_RESULT reduced = ExploreReduced(LitmusSetup, LoadBufferingTeardown,
        &audit, 100000);
    EXPECT_EQ(Expected, audit.SeenPairs);
    EXPECT_LT(full.Schedules, 100000);
    EXPECT_LT(reduced.Schedules, 100000);
    EXPECT_EQ(0, full.Truncated + reduced.Truncated);
    EXPECT_EQ(0, full.Deadlocks + reduced.Deadlocks);
    EXPECT_EQ(full.Outcomes, reduced.Outcomes);
    EXPECT_EQ(full.OutcomeDigest, reduced.OutcomeDigest);
    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);
}

TEST(SchedulerAudit, SequentialConsistencyKeepsIndependentLoadsBeforeStores)
{
    LoadBufferingOutcomes(0, 0x7);
}

TEST(SchedulerAudit, WeakMemoryReordersExplicitIndependentLoadStorePairs)
{
    LoadBufferingOutcomes(1, 0xF);
}

TEST(SchedulerAudit, IndependentPairsRejectNullAndOverlappingLocations)
{
    volatile long value = 0;
    volatile long* overlap = C_CAST(volatile long*, C_CAST(volatile char*, &value) + 1);
    volatile long* sources[] = {nullptr, &value, &value, &value};
    volatile long* targets[] = {&value, nullptr, &value, overlap};
    for (int i = 0; i < 4; ++i)
    {
        KmExpectViolation(KmViolationLifetime);
        KmSchedIndependentRelaxedLoadStore(sources[i], targets[i], 1);
        EXPECT_EQ(KmViolationLifetime, KmTakeViolation());
        EXPECT_EQ(0, value);
    }
}

static void OrderedLoadStoreX(void* Parameter)
{
    LitmusAudit* audit = C_CAST(LitmusAudit*, Parameter);
    audit->Seen0 = KmSchedReadLong(&audit->Y, KM_ORDER_ACQUIRE);
    KmSchedWriteLong(&audit->X, 1, KM_ORDER_RELEASE);
}

static void OrderedLoadStoreY(void* Parameter)
{
    LitmusAudit* audit = C_CAST(LitmusAudit*, Parameter);
    audit->Seen1 = KmSchedReadLong(&audit->X, KM_ORDER_ACQUIRE);
    KmSchedWriteLong(&audit->Y, 1, KM_ORDER_RELEASE);
}

TEST(SchedulerAudit, OrderedLoadStoreOperationsDoNotUseTheIndependentPairModel)
{
    EXPECT_EQ(3, LitmusOutcomes(OrderedLoadStoreX, OrderedLoadStoreY, 1));
}

static void StoreReleaseLoadY(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteRelease(&audit->X, 1);
    audit->Seen0 = ReadNoFence(&audit->Y);
}

static void StoreReleaseLoadX(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteRelease(&audit->Y, 1);
    audit->Seen1 = ReadNoFence(&audit->X);
}

TEST(SchedulerAudit, WeakMemoryLetsBothStoresBeBuffered)
{
    EXPECT_EQ(3, LitmusOutcomes(StoreReleaseLoadY, StoreReleaseLoadX, 0))
        << "sequential consistency has one thread see the other's store";
    EXPECT_EQ(4, LitmusOutcomes(StoreReleaseLoadY, StoreReleaseLoadX, 1))
        << "neither thread saw the other's store in no schedule";
}

static void ExchangeLoadY(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    InterlockedExchange(&audit->X, 1);
    audit->Seen0 = ReadNoFence(&audit->Y);
}

static void ExchangeLoadX(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    InterlockedExchange(&audit->Y, 1);
    audit->Seen1 = ReadNoFence(&audit->X);
}

TEST(SchedulerAudit, WeakMemoryKeepsInterlockedStoresOrdered)
{
    EXPECT_EQ(3, LitmusOutcomes(ExchangeLoadY, ExchangeLoadX, 1))
        << "the full fences of two interlocked operations let both loads miss";
}

static void ExchangeAcquireLoadY(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    InterlockedExchangeAcquire(&audit->X, 1);
    audit->Seen0 = ReadNoFence(&audit->Y);
}

static void ExchangeAcquireLoadX(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    InterlockedExchangeAcquire(&audit->Y, 1);
    audit->Seen1 = ReadNoFence(&audit->X);
}

TEST(SchedulerAudit, WeakMemoryLetsAcquireExchangesBeBuffered)
{
    EXPECT_EQ(4, LitmusOutcomes(ExchangeAcquireLoadY, ExchangeAcquireLoadX, 1))
        << "an acquire exchange ordered the load after it as a full fence would";
}

static void StoreFenceLoadY(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteNoFence(&audit->X, 1);
    KeMemoryBarrier();
    audit->Seen0 = ReadNoFence(&audit->Y);
}

static void StoreFenceLoadX(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteNoFence(&audit->Y, 1);
    KeMemoryBarrier();
    audit->Seen1 = ReadNoFence(&audit->X);
}

TEST(SchedulerAudit, WeakMemoryKeepsFencedStoresOrdered)
{
    EXPECT_EQ(3, LitmusOutcomes(StoreFenceLoadY, StoreFenceLoadX, 1))
        << "two full fences let both loads miss";
}

static void PublishDataThenFlag(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteRelease(&audit->X, 1);
    WriteRelease(&audit->Y, 1);
}

static void StoreDataThenFlag(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteNoFence(&audit->X, 1);
    WriteNoFence(&audit->Y, 1);
}

static void StoreDataFenceFlag(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteNoFence(&audit->X, 1);
    KeMemoryBarrier();
    WriteNoFence(&audit->Y, 1);
}

static void StoreDataReleaseFlag(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteNoFence(&audit->X, 1);
    InterlockedIncrementRelease(&audit->Y);
}

static void StoreDataUnfencedFlag(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteNoFence(&audit->X, 1);
    InterlockedIncrementNoFence(&audit->Y);
}

static void ReadFlagThenData(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    audit->Seen0 = ReadNoFence(&audit->Y);
    audit->Seen1 = ReadNoFence(&audit->X);
}

static void AcquireFlagThenData(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    audit->Seen0 = ReadAcquire(&audit->Y);
    audit->Seen1 = ReadNoFence(&audit->X);
}

static void ReadFlagFenceData(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    audit->Seen0 = ReadNoFence(&audit->Y);
    KeMemoryBarrier();
    audit->Seen1 = ReadNoFence(&audit->X);
}

static void OrAcquireFlagThenData(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    audit->Seen0 = InterlockedOrAcquire(&audit->Y, 0);
    audit->Seen1 = ReadNoFence(&audit->X);
}

static void OrUnfencedFlagThenData(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    audit->Seen0 = InterlockedOrNoFence(&audit->Y, 0);
    audit->Seen1 = ReadNoFence(&audit->X);
}

TEST(SchedulerAudit, WeakMemoryLetsAnUnfencedReaderSeeTheFlagBeforeTheData)
{
    EXPECT_EQ(4, LitmusOutcomes(PublishDataThenFlag, ReadFlagThenData, 1))
        << "no schedule read the flag set and the data unset";
    EXPECT_EQ(4, LitmusOutcomes(PublishDataThenFlag, OrUnfencedFlagThenData, 1))
        << "an unfenced read-modify-write of the flag ordered the data read after it";
}

TEST(SchedulerAudit, WeakMemoryLetsAnUnfencedWriterPublishTheFlagBeforeTheData)
{
    EXPECT_EQ(4, LitmusOutcomes(StoreDataThenFlag, AcquireFlagThenData, 1))
        << "an unfenced flag write released the data written before it";
    EXPECT_EQ(4, LitmusOutcomes(StoreDataUnfencedFlag, AcquireFlagThenData, 1))
        << "an unfenced read-modify-write of the flag released the data written before it";
}

TEST(SchedulerAudit, WeakMemoryKeepsAnAcquiringReaderAfterTheData)
{
    EXPECT_EQ(3, LitmusOutcomes(PublishDataThenFlag, AcquireFlagThenData, 1))
        << "an acquire that read the flag still missed the data released before it";
    EXPECT_EQ(3, LitmusOutcomes(PublishDataThenFlag, OrAcquireFlagThenData, 1))
        << "an acquire read-modify-write of the flag still missed the data";
    EXPECT_EQ(3, LitmusOutcomes(PublishDataThenFlag, ReadFlagFenceData, 1))
        << "a full fence after reading the flag still missed the data";
}

TEST(SchedulerAudit, WeakMemoryKeepsAReleasingWriterBeforeTheFlag)
{
    EXPECT_EQ(3, LitmusOutcomes(StoreDataFenceFlag, AcquireFlagThenData, 1))
        << "a full fence before writing the flag did not release the data";
    EXPECT_EQ(3, LitmusOutcomes(StoreDataReleaseFlag, AcquireFlagThenData, 1))
        << "a release read-modify-write of the flag did not release the data";
}

static void StoreOneThenTwo(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    WriteNoFence(&audit->X, 1);
    WriteNoFence(&audit->X, 2);
}

static void ReadTwice(void* Parameter)
{
    LitmusAudit* audit = (LitmusAudit*)Parameter;

    audit->Seen0 = ReadNoFence(&audit->X);
    audit->Seen1 = ReadNoFence(&audit->X);
}

TEST(SchedulerAudit, WeakMemoryNeverReadsALocationBackwards)
{
    EXPECT_EQ(6, LitmusOutcomes(StoreOneThenTwo, ReadTwice, 1))
        << "two reads of one location saw its writes out of order, or missed an order";
}

TEST(SchedulerAudit, ReductionStillFindsADeadlockThatNeedsOneOrder)
{
    static QueuedWriterAudit audit;

    audit.UseResource = 0;

    const KM_SCHED_RESULT full =
        KmExploreInterleavings(QueuedWriterSetup, nullptr, &audit, 1000);
    const KM_SCHED_RESULT reduced =
        ExploreReduced(QueuedWriterSetup, nullptr, &audit, 1000);

    ASSERT_GT(full.Deadlocks, 0);
    EXPECT_GT(reduced.Deadlocks, 0)
        << "the reduction skipped the only order in which a queued writer "
           "holds back a reader's re-take";
}

struct IndependentAudit
{
    volatile long Own[3];
};

static void OwnCounterWorker(void* Parameter)
{
    volatile long* own = (volatile long*)Parameter;

    InterlockedIncrement(own);
    InterlockedIncrement(own);
    InterlockedIncrement(own);
}

static void IndependentSetup(void* Parameter)
{
    IndependentAudit* audit = (IndependentAudit*)Parameter;

    for (int i = 0; i < 3; ++i)
    {
        audit->Own[i] = 0;
        KmSchedSpawn(OwnCounterWorker, (void*)&audit->Own[i]);
    }
}

static void IndependentTeardown(void* Parameter)
{
    IndependentAudit* audit = (IndependentAudit*)Parameter;

    KmSchedNoteOutcome(((unsigned __int64)audit->Own[0] << 32) |
        ((unsigned __int64)audit->Own[1] << 16) | (unsigned __int64)audit->Own[2]);
}

TEST(SchedulerAudit, ReductionRunsIndependentStepsInOneOrder)
{
    static IndependentAudit audit;

    KmSchedSetAtomicYields(1);

    const KM_SCHED_RESULT full =
        KmExploreInterleavings(IndependentSetup, IndependentTeardown, &audit, 100000);
    const KM_SCHED_RESULT reduced =
        ExploreReduced(IndependentSetup, IndependentTeardown, &audit, 100000);

    KmSchedSetAtomicYields(0);

    ASSERT_LT(full.Schedules, 100000) << "the full space was sampled, not exhausted";
    EXPECT_EQ(1, full.Outcomes);
    EXPECT_EQ(full.OutcomeDigest, reduced.OutcomeDigest);

    EXPECT_EQ(1, reduced.Schedules - reduced.Pruned)
        << "the reduction explored more than one order of steps that commute";
}

struct UnrecordedWriteAudit
{
    long Flag;
    volatile long Left;
    volatile long Right;
};

static void FlagDependentReader(void* Parameter)
{
    UnrecordedWriteAudit* audit = (UnrecordedWriteAudit*)Parameter;

    (void)ReadNoFence(audit->Flag ? &audit->Left : &audit->Right);
}

static void UnrecordedFlagWriter(void* Parameter)
{
    UnrecordedWriteAudit* audit = (UnrecordedWriteAudit*)Parameter;

    audit->Flag = 1;
    KmSchedYield();
}

static void UnrecordedWriteSetup(void* Parameter)
{
    UnrecordedWriteAudit* audit = (UnrecordedWriteAudit*)Parameter;

    audit->Flag = 0;

    KmSchedSpawn(FlagDependentReader, audit);
    KmSchedSpawn(UnrecordedFlagWriter, audit);
}

TEST(SchedulerAudit, ReductionReportsAnUnrecordedSharedWrite)
{
    static UnrecordedWriteAudit audit;

    KmExpectViolation(KmViolationLifetime);

    ExploreReduced(UnrecordedWriteSetup, nullptr, &audit, 1000);

    EXPECT_EQ(KmViolationLifetime, KmTakeViolation())
        << "a step whose footprint changed under an unrecorded write went unreported";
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

    KmSchedSpawn(BlockFreer, audit);
    KmSchedSpawn(BlockReader, audit);
}

TEST(SchedulerAudit, ReadOfAFreedPoolBlockIsReported)
{
    static FreedBlockAudit audit;

    KmExpectViolation(KmViolationPool);

    KmExploreInterleavings(FreedBlockSetup, nullptr, &audit, 1000);

    EXPECT_EQ(KmViolationPool, KmTakeViolation())
        << "a read of a freed pool block went unreported";
}

}
