#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "Scheduler.h"
}

#include "InsertUnderVcb.h"
#include "SchedProof.h"

namespace
{

struct PinProof
{
    PDEVICE_OBJECT Volume;
    PDCB Root;
    PFCB Vcb;

    PCOMMON_CONTEXT Node;
    UNICODE_STRING Path;

    volatile long PinHeld;
    volatile LONG Freed;
    volatile long Violations;

    volatile long PinsObserved;
    volatile long RetiresObserved;
    volatile long LeftBehind;
    volatile long PoolAtSetup;

    long PinsBefore;
    long RetiresBefore;
    long ViolationsBefore;
};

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

void PinningThread(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    PCOMMON_CONTEXT found = BlorgNodeTableLookup(&proof->Path);

    if (!found)
    {
        return;
    }

    InterlockedIncrement(&proof->PinsObserved);
    InterlockedExchange(&proof->PinHeld, 1);

    if (ReadNoFence(&proof->Freed))
    {
        InterlockedIncrement(&proof->Violations);
        InterlockedExchange(&proof->PinHeld, 0);
        return;
    }

    KmSchedNoteFootprint(&found->RefCount, sizeof(found->RefCount), 0);

    if (found->RefCount <= 0)
    {
        InterlockedIncrement(&proof->Violations);
        InterlockedExchange(&proof->PinHeld, 0);
        return;
    }

    KmSchedYield();

    if (ReadNoFence(&proof->Freed))
    {
        InterlockedIncrement(&proof->Violations);
        InterlockedExchange(&proof->PinHeld, 0);
        return;
    }

    InterlockedExchange(&proof->PinHeld, 0);

    BlorgNodeDereference(found);
}

void RetiringThread(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    BlorgNodeDereference(proof->Node);

    ShimDrainWorkItems();

    if (ReadNoFence(&proof->Freed))
    {
        InterlockedIncrement(&proof->RetiresObserved);

        if (ReadNoFence(&proof->PinHeld))
        {
            InterlockedIncrement(&proof->Violations);
        }
    }
}

void PinProofSetup(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    proof->PinHeld = 0;
    proof->Freed = 0;
    proof->PinsBefore = proof->PinsObserved;
    proof->RetiresBefore = proof->RetiresObserved;
    proof->ViolationsBefore = proof->Violations;

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    PCOMMON_CONTEXT node = nullptr;

    if (!NT_SUCCESS(InsertUnderVcb(proof->Root, &proof->Path, &meta, proof->Volume, &node)) || !node)
    {
        return;
    }

    BlorgNodeTablePublish(node);

    proof->Node = node;

    ShimWatchFree(node, &proof->Freed);

    KmSchedSpawn(PinningThread, proof);
    KmSchedSpawn(RetiringThread, proof);
}

unsigned __int64 PinOutcome(const PinProof* proof)
{
    unsigned __int64 outcome =
        (unsigned __int64)(proof->PinsObserved - proof->PinsBefore) |
        ((unsigned __int64)(proof->RetiresObserved - proof->RetiresBefore) << 2) |
        ((unsigned __int64)(proof->Violations - proof->ViolationsBefore) << 4) |
        ((unsigned __int64)(proof->Freed != 0) << 6) |
        ((unsigned __int64)(proof->PinHeld != 0) << 7);

    if (!proof->Freed)
    {
        outcome |= ((unsigned __int64)(proof->Node->RefCount & 0xFF) << 8) |
            ((unsigned __int64)(proof->Node->OnReapList != 0) << 16);
    }

    return outcome;
}

void PinProofTeardown(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    ShimWatchFree(nullptr, nullptr);

    if (!proof->Node)
    {
        return;
    }

    KmSchedNoteOutcome(PinOutcome(proof));

    while (ShimDrainWorkItems() > 0)
    {
    }

    PCOMMON_CONTEXT stale = BlorgNodeTableLookup(&proof->Path);

    if (stale)
    {
        InterlockedIncrement(&proof->LeftBehind);
        BlorgNodeDereference(stale);
        ShimDrainWorkItems();
    }

    proof->Node = nullptr;
}

void AncestorRetiringThread(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    FsRtlEnterFileSystem();
    ExAcquireResourceExclusiveLite(proof->Vcb->Header.Resource, TRUE);

    BlorgReapEmptyAncestorDcbs(C_CAST(PDCB, proof->Node), proof->Volume);

    ExReleaseResourceLite(proof->Vcb->Header.Resource);
    FsRtlExitFileSystem();

    if (ReadNoFence(&proof->Freed))
    {
        InterlockedIncrement(&proof->RetiresObserved);

        if (ReadNoFence(&proof->PinHeld))
        {
            InterlockedIncrement(&proof->Violations);
        }
    }
}

void DirectoryPinProofSetup(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    proof->PinHeld = 0;
    proof->Freed = 0;
    proof->PinsBefore = proof->PinsObserved;
    proof->RetiresBefore = proof->RetiresObserved;
    proof->ViolationsBefore = proof->Violations;

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.IsDirectory = TRUE;

    PCOMMON_CONTEXT node = nullptr;

    if (!NT_SUCCESS(InsertUnderVcb(proof->Root, &proof->Path, &meta, proof->Volume, &node)) || !node)
    {
        return;
    }

    PublishIdle(node);

    proof->Node = node;

    ShimWatchFree(node, &proof->Freed);

    KmSchedSpawn(PinningThread, proof);
    KmSchedSpawn(AncestorRetiringThread, proof);
}

void FreeNodes(PDCB Root, PDEVICE_OBJECT Volume)
{
    while (!IsListEmpty(&Root->ChildrenList))
    {
        PCOMMON_CONTEXT node = CONTAINING_RECORD(Root->ChildrenList.Flink, COMMON_CONTEXT, Links);

        while ((BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(node)) &&
               !IsListEmpty(&C_CAST(PDCB, node)->ChildrenList))
        {
            node = CONTAINING_RECORD(C_CAST(PDCB, node)->ChildrenList.Flink, COMMON_CONTEXT, Links);
        }

        BlorgFreeFileContext(node, Volume);
    }
}

class NodeTableSchedTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();

        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);
        ASSERT_EQ(STATUS_SUCCESS, BlorgNodeTableInit(Volume));

        UNICODE_STRING rootName = MakePath(L"\\");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateDCB(&Root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, Volume));

        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&Vcb, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, Volume, 0));

        BlorgGetVolumeDeviceExtension(Volume)->RootDcb = Root;
        BlorgGetVolumeDeviceExtension(Volume)->Vcb = Vcb;
    }

    void TearDown() override
    {
        BlorgNodeTableTeardown();
        FreeNodes(Root, Volume);

        BlorgFreeFileContext(Root, Volume);
        BlorgFreeFileContext(Vcb, Volume);

        StructsModelDestroyVolume(Volume);

        KmAssertQuiescent("NodeTableSchedTest teardown");
    }

    PDEVICE_OBJECT Volume = nullptr;
    PDCB Root = nullptr;
    PFCB Vcb = nullptr;
};

TEST_F(NodeTableSchedTest, NoInterleavingRetiresAPinnedNode)
{
    const wchar_t* path = L"\\media\\contended.bin";

    PinProof proof = {};
    proof.Volume = Volume;
    proof.Root = Root;
    proof.Vcb = Vcb;
    proof.Path = MakePath(path);

    KM_SCHED_RESULT result =
        KmExploreInterleavings(PinProofSetup, PinProofTeardown, &proof, 10000000);

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving exists in which a pinned node was retired";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 10000000)
        << "hit the schedule cap -- the space was sampled, not exhausted, "
           "so this proves nothing";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);

    ExpectReductionReachesFullOutcomes(PinProofSetup, PinProofTeardown, &proof, result);

    EXPECT_EQ(0, proof.Violations);

    EXPECT_GT(proof.PinsObserved, 0) << "no schedule ever pinned the node";
    EXPECT_GT(proof.RetiresObserved, 0) << "no schedule ever retired the node";

    EXPECT_EQ(0, proof.LeftBehind)
        << "replays left nodes in the table; the next replay is a different program";
}

struct RevivalProof
{
    PDEVICE_OBJECT Volume;
    PDCB Root;
    PFCB Vcb;

    PCOMMON_CONTEXT Node;
    UNICODE_STRING Path;

    volatile long HandleHeld;
    volatile long Queued;
    volatile LONG Freed;
    volatile long Violations;

    volatile long RevivalsObserved;
    volatile long RevivedWhileQueued;
    volatile long RetiresObserved;
    volatile long LeftBehind;

    long RevivalsBefore;
    long QueuedBefore;
    long RetiresBefore;
    long ViolationsBefore;
};

void RevivingThread(void* Parameter)
{
    RevivalProof* proof = (RevivalProof*)Parameter;

    FsRtlEnterFileSystem();
    ExAcquireResourceExclusiveLite(proof->Vcb->Header.Resource, TRUE);

    PCOMMON_CONTEXT found = BlorgSearchByPath(proof->Root, &proof->Path);

    if (!found)
    {
        ExReleaseResourceLite(proof->Vcb->Header.Resource);
        FsRtlExitFileSystem();
        return;
    }

    if (ReadNoFence(&proof->Freed))
    {
        InterlockedIncrement(&proof->Violations);
        ExReleaseResourceLite(proof->Vcb->Header.Resource);
        FsRtlExitFileSystem();
        return;
    }

    if (ReadNoFence(&proof->Queued))
    {
        InterlockedIncrement(&proof->RevivedWhileQueued);
    }

    BlorgNodeTablePublish(found);
    InterlockedExchange(&proof->HandleHeld, 1);
    InterlockedIncrement(&proof->RevivalsObserved);

    ExReleaseResourceLite(proof->Vcb->Header.Resource);
    FsRtlExitFileSystem();

    KmSchedYield();

    if (ReadNoFence(&proof->Freed))
    {
        InterlockedIncrement(&proof->Violations);
        InterlockedExchange(&proof->HandleHeld, 0);
        return;
    }

    KmSchedNoteFootprint(&found->RefCount, sizeof(found->RefCount), 0);

    if (found->RefCount <= 0)
    {
        InterlockedIncrement(&proof->Violations);
        InterlockedExchange(&proof->HandleHeld, 0);
        return;
    }

    InterlockedExchange(&proof->HandleHeld, 0);

    BlorgNodeDereference(found);
}

void RevivalRetiringThread(void* Parameter)
{
    RevivalProof* proof = (RevivalProof*)Parameter;

    BlorgNodeDereference(proof->Node);
    InterlockedExchange(&proof->Queued, 1);

    ShimDrainWorkItems();

    if (ReadNoFence(&proof->Freed))
    {
        InterlockedIncrement(&proof->RetiresObserved);

        if (ReadNoFence(&proof->HandleHeld))
        {
            InterlockedIncrement(&proof->Violations);
        }
    }
}

void RevivalProofSetup(void* Parameter)
{
    RevivalProof* proof = (RevivalProof*)Parameter;

    ShimReset();

    proof->HandleHeld = 0;
    proof->Queued = 0;
    proof->Freed = 0;
    proof->RevivalsBefore = proof->RevivalsObserved;
    proof->QueuedBefore = proof->RevivedWhileQueued;
    proof->RetiresBefore = proof->RetiresObserved;
    proof->ViolationsBefore = proof->Violations;

    proof->Volume = StructsModelCreateVolume();

    if (!proof->Volume || !NT_SUCCESS(BlorgNodeTableInit(proof->Volume)))
    {
        return;
    }

    UNICODE_STRING rootName = MakePath(L"\\");

    BlorgCreateDCB(&proof->Root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, proof->Volume);
    BlorgCreateFCB(&proof->Vcb, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, proof->Volume, 0);

    if (!proof->Root || !proof->Vcb)
    {
        return;
    }

    BlorgGetVolumeDeviceExtension(proof->Volume)->RootDcb = proof->Root;
    BlorgGetVolumeDeviceExtension(proof->Volume)->Vcb = proof->Vcb;

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    PCOMMON_CONTEXT node = nullptr;

    if (!NT_SUCCESS(InsertUnderVcb(proof->Root, &proof->Path, &meta, proof->Volume, &node)) || !node)
    {
        return;
    }

    BlorgNodeTablePublish(node);

    proof->Node = node;

    ShimWatchFree(node, &proof->Freed);

    KmSchedSpawn(RevivingThread, proof);
    KmSchedSpawn(RevivalRetiringThread, proof);
}

unsigned __int64 RevivalOutcome(const RevivalProof* proof)
{
    unsigned __int64 outcome =
        (unsigned __int64)(proof->RevivalsObserved - proof->RevivalsBefore) |
        ((unsigned __int64)(proof->RevivedWhileQueued - proof->QueuedBefore) << 2) |
        ((unsigned __int64)(proof->RetiresObserved - proof->RetiresBefore) << 4) |
        ((unsigned __int64)(proof->Violations - proof->ViolationsBefore) << 6) |
        ((unsigned __int64)(proof->Freed != 0) << 8) |
        ((unsigned __int64)(proof->HandleHeld != 0) << 9);

    if (!proof->Freed)
    {
        outcome |= ((unsigned __int64)(proof->Node->RefCount & 0xFF) << 16) |
            ((unsigned __int64)(proof->Node->OnReapList != 0) << 24);
    }

    return outcome;
}

void RevivalProofTeardown(void* Parameter)
{
    RevivalProof* proof = (RevivalProof*)Parameter;

    ShimWatchFree(nullptr, nullptr);

    if (proof->Node)
    {
        KmSchedNoteOutcome(RevivalOutcome(proof));
    }

    while (ShimDrainWorkItems() > 0)
    {
    }

    if (proof->Root && !IsListEmpty(&proof->Root->ChildrenList))
    {
        InterlockedIncrement(&proof->LeftBehind);
    }

    BlorgNodeTableTeardown();

    if (proof->Root)
    {
        while (!IsListEmpty(&proof->Root->ChildrenList))
        {
            PCOMMON_CONTEXT child =
                CONTAINING_RECORD(proof->Root->ChildrenList.Flink, COMMON_CONTEXT, Links);

            BlorgFreeFileContext(child, proof->Volume);
        }

        BlorgFreeFileContext(proof->Root, proof->Volume);
        proof->Root = nullptr;
    }

    if (proof->Vcb)
    {
        BlorgFreeFileContext(proof->Vcb, proof->Volume);
        proof->Vcb = nullptr;
    }

    if (proof->Volume)
    {
        StructsModelDestroyVolume(proof->Volume);
        proof->Volume = nullptr;
    }

    proof->Node = nullptr;
}

class NodeTableRevivalSchedTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("NodeTableRevivalSchedTest teardown");
    }
};

TEST_F(NodeTableRevivalSchedTest, NoInterleavingFreesARevivedNode)
{
    const wchar_t* path = L"\\revived.bin";

    static RevivalProof proof;

    proof = {};
    proof.Path = MakePath(path);

    KM_SCHED_RESULT result =
        KmExploreInterleavings(RevivalProofSetup, RevivalProofTeardown, &proof, 10000000);

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving exists in which a revived node was freed under its opener";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 10000000)
        << "hit the schedule cap -- the space was sampled, not exhausted";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);

    ExpectReductionReachesFullOutcomes(RevivalProofSetup, RevivalProofTeardown, &proof, result);

    EXPECT_EQ(0, proof.Violations);

    EXPECT_GT(proof.RevivalsObserved, 0) << "no schedule ever revived the node";
    EXPECT_GT(proof.RetiresObserved, 0) << "no schedule ever retired the node";

    EXPECT_GT(proof.RevivedWhileQueued, 0)
        << "no schedule revived a node that was already claimed for reap";

    EXPECT_EQ(0, proof.LeftBehind)
        << "replays left nodes in the table; the next replay is a different program";
}

TEST_F(NodeTableSchedTest, NoAtomicInterleavingRetiresAPinnedNode)
{
    const wchar_t* path = L"\\media\\contended.bin";

    PinProof proof = {};
    proof.Volume = Volume;
    proof.Root = Root;
    proof.Vcb = Vcb;
    proof.Path = MakePath(path);

    KmSchedSetAtomicYields(1);
    KmSchedSetRaceDetection(1);
    KmSchedSetWeakMemory(1);

    KM_SCHED_RESULT result =
        ExploreReduced(PinProofSetup, PinProofTeardown, &proof, 1000000);

    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);
    KmSchedSetRaceDetection(0);

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving exists in which a pinned node was retired";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ(0, proof.LeftBehind) << "replays left nodes in the table";
    EXPECT_EQ((long)0, KmSchedRaceCount()) << "the race detector fired on the pin body";
    EXPECT_EQ(0, result.Truncated) << "a schedule hit the depth cap";
    EXPECT_LT(result.Schedules, 1000000)
        << "hit the schedule cap -- the space was sampled, not exhausted";

    EXPECT_GT(proof.PinsObserved, 0);
    EXPECT_GT(proof.RetiresObserved, 0);

    printf("[  sched   ] atomic pin proof: %d runs, %d pruned, max depth %d, "
           "%ld pins, %ld retires\n",
        result.Schedules, result.Pruned, result.MaxDepth,
        proof.PinsObserved, proof.RetiresObserved);
}

TEST_F(NodeTableSchedTest, NoInterleavingRetiresAPinnedDirectory)
{
    PinProof proof = {};
    proof.Volume = Volume;
    proof.Root = Root;
    proof.Vcb = Vcb;
    proof.Path = MakePath(L"\\media");

    KM_SCHED_RESULT result =
        KmExploreInterleavings(DirectoryPinProofSetup, PinProofTeardown, &proof, 1000000);

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving exists in which a pinned directory was retired";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ(0, result.Truncated) << "a schedule hit the depth cap";
    EXPECT_LT(result.Schedules, 1000000)
        << "hit the schedule cap -- the space was sampled, not exhausted";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);

    ExpectReductionReachesFullOutcomes(DirectoryPinProofSetup, PinProofTeardown, &proof, result);

    KmSchedSetAtomicYields(1);
    KmSchedSetRaceDetection(1);
    KmSchedSetWeakMemory(1);

    const KM_SCHED_RESULT atomic =
        ExploreReduced(DirectoryPinProofSetup, PinProofTeardown, &proof, 1000000);

    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);
    KmSchedSetRaceDetection(0);

    EXPECT_EQ(0, proof.Violations)
        << "an atomic interleaving exists in which a pinned directory was retired";
    ASSERT_EQ(0, atomic.Deadlocks) << "an atomic schedule deadlocked;";
    EXPECT_EQ((long)0, KmSchedRaceCount()) << "the race detector fired on the directory body";
    EXPECT_EQ(0, atomic.Truncated) << "an atomic schedule hit the depth cap";
    EXPECT_LT(atomic.Schedules, 1000000)
        << "hit the schedule cap -- the atomic space was sampled, not exhausted";

    EXPECT_GT(proof.PinsObserved, 0) << "no schedule ever pinned the directory";
    EXPECT_GT(proof.RetiresObserved, 0) << "no schedule ever retired the directory";
    EXPECT_EQ(0, proof.LeftBehind)
        << "replays left nodes in the table; the next replay is a different program";

    printf("[  sched   ] atomic: %d runs, %d pruned, max depth %d, %ld pins, %ld retires\n",
        atomic.Schedules, atomic.Pruned, atomic.MaxDepth, proof.PinsObserved, proof.RetiresObserved);
}

struct DropProof
{
    PDEVICE_OBJECT Volume;
    PCOMMON_CONTEXT Node;
    UNICODE_STRING Path;

    volatile LONG Freed;
    long Stranded;
    long Reaped;
};

void DroppingThread(void* Parameter)
{
    BlorgNodeDereference(((DropProof*)Parameter)->Node);
}

void DropProofSetup(void* Parameter)
{
    DropProof* proof = (DropProof*)Parameter;

    proof->Freed = 0;
    proof->Node = nullptr;

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    PDCB root = BlorgGetVolumeDeviceExtension(proof->Volume)->RootDcb;
    PCOMMON_CONTEXT node = nullptr;

    if (!NT_SUCCESS(InsertUnderVcb(root, &proof->Path, &meta, proof->Volume, &node)) || !node)
    {
        return;
    }

    BlorgNodeTablePublish(node);

    if (node != BlorgNodeTableLookup(&proof->Path))
    {
        return;
    }

    proof->Node = node;

    ShimWatchFree(node, &proof->Freed);

    KmSchedSpawn(DroppingThread, proof);
    KmSchedSpawn(DroppingThread, proof);
}

void DropProofTeardown(void* Parameter)
{
    DropProof* proof = (DropProof*)Parameter;

    if (!proof->Node)
    {
        ShimWatchFree(nullptr, nullptr);
        return;
    }

    while (ShimDrainWorkItems() > 0)
    {
    }

    const bool freed = 0 != proof->Freed;

    ShimWatchFree(nullptr, nullptr);
    KmSchedNoteOutcome(freed);

    if (freed)
    {
        proof->Reaped++;
    }
    else
    {
        proof->Stranded++;

        if (BlorgNodeTableLookup(&proof->Path))
        {
            BlorgNodeDereference(proof->Node);
        }

        while (ShimDrainWorkItems() > 0)
        {
        }
    }

    proof->Node = nullptr;
}

TEST_F(NodeTableSchedTest, NoInterleavingStrandsAnIdleNode)
{
    DropProof proof = {};
    proof.Volume = Volume;
    proof.Path = MakePath(L"\\dropped.bin");

    KmSchedSetAtomicYields(1);
    KmSchedSetRaceDetection(1);
    KmSchedSetWeakMemory(1);

    const KM_SCHED_RESULT result =
        KmExploreInterleavings(DropProofSetup, DropProofTeardown, &proof, 1000000);

    ExpectReductionReachesFullOutcomes(DropProofSetup, DropProofTeardown, &proof, result);

    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);
    KmSchedSetRaceDetection(0);

    EXPECT_EQ(0, proof.Stranded)
        << "an execution left the node idle and unreaped";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ((long)0, KmSchedRaceCount()) << "the race detector fired on the drop body";
    EXPECT_EQ(0, result.Truncated) << "a schedule hit the depth cap";
    EXPECT_LT(result.Schedules, 1000000)
        << "hit the schedule cap -- the space was sampled, not exhausted";
    EXPECT_GT(proof.Reaped, 0) << "no execution reaped the node";

    printf("[  sched   ] drop proof: %d runs, max depth %d\n", result.Schedules, result.MaxDepth);
}

struct ReapProof
{
    PDEVICE_OBJECT Volume;
    UNICODE_STRING Paths[2];
    PCOMMON_CONTEXT Node;

    long Stranded;
};

void ReapDropThread(void* Parameter)
{
    BlorgNodeDereference(((ReapProof*)Parameter)->Node);
}

void ReapWorkerThread(void* Parameter)
{
    (void)Parameter;

    ShimDrainWorkItems();
}

void ReapNodes(ReapProof* proof)
{
    PDCB root = BlorgGetVolumeDeviceExtension(proof->Volume)->RootDcb;
    DIRECTORY_ENTRY_METADATA meta = {};

    for (const UNICODE_STRING& path : proof->Paths)
    {
        proof->Node = nullptr;
        InsertUnderVcb(root, &path, &meta, proof->Volume, &proof->Node);
        BlorgNodeTablePublish(proof->Node);

        if (&path == &proof->Paths[0])
        {
            BlorgNodeDereference(proof->Node);
        }
    }
}

void ReapProofSetup(void* Parameter)
{
    ReapNodes((ReapProof*)Parameter);

    KmSchedSpawn(ReapDropThread, Parameter);
    KmSchedSpawn(ReapWorkerThread, Parameter);
}

void ReapProofTeardown(void* Parameter)
{
    ReapProof* proof = (ReapProof*)Parameter;

    while (ShimDrainWorkItems() > 0)
    {
    }

    for (const UNICODE_STRING& path : proof->Paths)
    {
        PCOMMON_CONTEXT left = BlorgNodeTableLookup(&path);

        if (left)
        {
            proof->Stranded++;
            BlorgNodeDereference(left);
        }
    }

    while (ShimDrainWorkItems() > 0)
    {
    }
}

TEST_F(NodeTableSchedTest, NoInterleavingStrandsANodeDroppedDuringAReap)
{
    ReapProof proof = {};
    proof.Volume = Volume;
    proof.Paths[0] = MakePath(L"\\reaped.bin");
    proof.Paths[1] = MakePath(L"\\dropped.bin");

    ASSERT_NO_FATAL_FAILURE(Prove(ReapProofSetup, ReapProofTeardown, &proof));

    EXPECT_EQ(0, proof.Stranded) << "a node dropped during a pass was left idle and unreaped";
}

struct ReapStopProof
{
    ReapProof Reap;
    long Stopped;

    long LeftQueued;
    long Reaped;
    long Left;
};

int ReapMayServe(void* Parameter)
{
    const ReapStopProof* proof = (const ReapStopProof*)Parameter;

    KmSchedNoteFootprint(&proof->Stopped, sizeof(long), 0);

    return proof->Stopped || ShimPendingWorkItems() > 0;
}

void ReapServeThread(void* Parameter)
{
    do
    {
        KmSchedWaitUntilClaim(ReapMayServe, Parameter, [](void*) {}, nullptr, "a pass to run");
    } while (ShimDrainWorkItems() > 0);
}

void ReapStopThread(void* Parameter)
{
    ReapStopProof* proof = (ReapStopProof*)Parameter;

    BlorgNodeDereference(proof->Reap.Node);
    BlorgNodeTableTeardown();
    proof->LeftQueued += ShimPendingWorkItems();

    KmSchedNoteFootprint(&proof->Stopped, sizeof(long), 1);
    proof->Stopped = 1;
}

void ReapStopSetup(void* Parameter)
{
    ReapStopProof* proof = (ReapStopProof*)Parameter;

    BlorgNodeTableInit(proof->Reap.Volume);
    ReapNodes(&proof->Reap);

    proof->Stopped = 0;

    KmSchedSpawn(ReapStopThread, proof);
    KmSchedSpawn(ReapServeThread, proof);
}

void ReapStopTeardown(void* Parameter)
{
    ReapStopProof* proof = (ReapStopProof*)Parameter;
    PDCB root = BlorgGetVolumeDeviceExtension(proof->Reap.Volume)->RootDcb;

    (IsListEmpty(&root->ChildrenList) ? proof->Reaped : proof->Left)++;
    FreeNodes(root, proof->Reap.Volume);
}

TEST_F(NodeTableSchedTest, NoInterleavingReapsAfterTheTableIsTornDown)
{
    ReapStopProof proof = {};
    proof.Reap.Volume = Volume;
    proof.Reap.Paths[0] = MakePath(L"\\reaped.bin");
    proof.Reap.Paths[1] = MakePath(L"\\dropped.bin");

    BlorgNodeTableTeardown();

    ASSERT_NO_FATAL_FAILURE(Prove(ReapStopSetup, ReapStopTeardown, &proof));

    EXPECT_EQ(0, proof.LeftQueued) << "a pass was still to run when the teardown returned";
    EXPECT_GT(proof.Reaped, 0) << "no schedule reaped both nodes first";
    EXPECT_GT(proof.Left, 0) << "no schedule tore the table down with a node still on the list";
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

TEST_F(NodeTableSchedTest, RandomAtomicPinSmoke)
{
    const wchar_t* path = L"\\media\\contended.bin";

    PinProof proof = {};
    proof.Volume = Volume;
    proof.Root = Root;
    proof.Vcb = Vcb;
    proof.Path = MakePath(path);

    KmSchedSetAtomicYields(1);
    KmSchedSetRaceDetection(1);

    KM_SCHED_RESULT result =
        KmExploreInterleavingsSeeded(PinProofSetup, PinProofTeardown, &proof, 50000, 0x5DEECE66u);

    KmSchedSetAtomicYields(0);
    KmSchedSetRaceDetection(0);

    EXPECT_EQ(0, proof.Violations)
        << "a sampled interleaving retired a pinned node";

    ASSERT_EQ(0, result.Deadlocks) << "a sampled schedule deadlocked;";
    EXPECT_EQ((long)0, KmSchedRaceCount())
        << "the race detector fired on the pin body";
    EXPECT_EQ(0, result.Truncated) << "a sampled schedule hit the depth cap";

    EXPECT_GT(proof.PinsObserved, 0);
    EXPECT_GT(proof.RetiresObserved, 0);

    printf("[  sched   ] atomic pin random smoke: %d interleavings, max depth %d\n",
        result.Schedules, result.MaxDepth);
}

TEST_F(NodeTableRevivalSchedTest, NoAtomicInterleavingFreesARevivedNode)
{
    const wchar_t* path = L"\\revived.bin";

    static RevivalProof proof;

    proof = {};
    proof.Path = MakePath(path);

    KmSchedSetAtomicYields(1);
    KmSchedSetRaceDetection(1);
    KmSchedSetWeakMemory(1);

    KM_SCHED_RESULT result =
        ExploreReduced(RevivalProofSetup, RevivalProofTeardown, &proof, 1000000);

    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);
    KmSchedSetRaceDetection(0);

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving exists in which a revived node was freed under its opener";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ(0, proof.LeftBehind) << "replays left nodes linked under the root";
    EXPECT_EQ((long)0, KmSchedRaceCount()) << "the race detector fired on the revival body";
    EXPECT_EQ(0, result.Truncated) << "a schedule hit the depth cap";
    EXPECT_LT(result.Schedules, 1000000)
        << "hit the schedule cap -- the space was sampled, not exhausted";

    EXPECT_GT(proof.RevivalsObserved, 0);
    EXPECT_GT(proof.RetiresObserved, 0);
    EXPECT_GT(proof.RevivedWhileQueued, 0)
        << "no schedule revived a node that was already claimed for reap";

    printf("[  sched   ] atomic revival proof: %d runs, %d pruned, max depth %d, "
           "%ld revivals (%ld while queued), %ld retires\n",
        result.Schedules, result.Pruned, result.MaxDepth, proof.RevivalsObserved,
        proof.RevivedWhileQueued, proof.RetiresObserved);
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
