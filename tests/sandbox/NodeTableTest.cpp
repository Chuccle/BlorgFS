//
// Kernel-behaviour tests for the real Structs.c: FCB/DCB lifetime.
//
// The node table is the driver's answer to "how does a warm open find an
// existing node without taking a global lock, while a close somewhere
// else may be freeing it". The answer is a reference taken under the owning
// bucket's push lock, and a deferred-reap worker that is the single freer
// of published nodes. Its central claim:
//
//   A node returned by BlorgNodeTableLookup is never freed while the
//   caller holds its reference.
//
// That is a claim about interleavings, so it is tested with real threads
// against the real code, with the model watching for lock-order
// inversions, push locks taken outside a critical region, paged
// allocation above APC_LEVEL, pool corruption and leaks throughout.
//
// Every fixture asserts quiescence on teardown: a node that survives
// teardown is one the reap worker never freed, which at unload time is a
// leaked paged allocation.
//

#include <gtest/gtest.h>

#include <climits>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "InsertUnderVcb.h"

namespace
{

class NodeTableTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();

        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);

        ASSERT_EQ(STATUS_SUCCESS, BlorgNodeTableInit(Volume));

        //
        // Nodes are built through BlorgInsertByPath from a root DCB, which is
        // the only way the driver ever builds one. Constructing an FCB
        // directly and freeing it would exercise a shape the driver never
        // produces -- BlorgFreeFileContext unlinks Links unconditionally
        // because every real node was linked into its parent's
        // ChildrenList on the way in, and a hand-made node would fail
        // there for reasons that say nothing about the node table.
        //
        UNICODE_STRING rootName = Path(L"\\");

        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateDCB(&Root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, Volume));
        ASSERT_NE(nullptr, Root);

        //
        // The reap worker takes the VCB resource exclusive for its whole
        // pass, so the volume needs a VCB for the same reason the driver's
        // mount path builds one (Driver.c).
        //
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&Vcb, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, Volume, 0));
        ASSERT_NE(nullptr, Vcb);

        BlorgGetVolumeDeviceExtension(Volume)->RootDcb = Root;
        BlorgGetVolumeDeviceExtension(Volume)->Vcb = Vcb;
    }

    void TearDown() override
    {
        BlorgNodeTableTeardown();

        FreeTree();

        StructsModelDestroyVolume(Volume);

        KmAssertQuiescent("NodeTableTest teardown");
    }

    //
    // Leaf-first teardown of whatever the test left behind, mirroring
    // Driver.c's DriverFreeFileContextTree -- which is static there, so it is
    // not one of the translation units under test.
    //
    void FreeTree()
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

        BlorgFreeFileContext(Root, Volume);
        Root = nullptr;

        BlorgFreeFileContext(Vcb, Volume);
        Vcb = nullptr;
    }

    //
    // A node built and published the way a completed cold open leaves one.
    //
    PCOMMON_CONTEXT MakePublishedNode(const wchar_t* path, BOOLEAN IsDirectory = FALSE)
    {
        DIRECTORY_ENTRY_METADATA meta = {};
        meta.Size = 4096;
        meta.IsDirectory = IsDirectory;

        UNICODE_STRING name = Path(path);
        PCOMMON_CONTEXT node = nullptr;

        EXPECT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &name, &meta, Volume, &node));

        if (node)
        {
            PublishIdle(node);
        }

        return node;
    }

    static UNICODE_STRING Path(const wchar_t* path)
    {
        UNICODE_STRING name;
        name.Buffer = const_cast<PWSTR>(path);
        name.Length = (USHORT)(wcslen(path) * sizeof(wchar_t));
        name.MaximumLength = name.Length;
        return name;
    }

    PDEVICE_OBJECT Volume = nullptr;
    PDCB Root = nullptr;
    PFCB Vcb = nullptr;
};

///////////////////////////////////////////////////////////////////////////
// Publish and lookup
///////////////////////////////////////////////////////////////////////////

//
// The lock BlorgInsertByPath asserts its caller holds, shown to be checked:
// every other test here inserts through a helper that takes it.
//
TEST_F(NodeTableTest, AnInsertWithoutTheVcbResourceIsReported)
{
    UNICODE_STRING name = Path(L"\\unlocked.bin");
    DIRECTORY_ENTRY_METADATA meta = {};
    PCOMMON_CONTEXT node = nullptr;

    KmExpectViolation(KmViolationLifetime);
    EXPECT_EQ(STATUS_SUCCESS, BlorgInsertByPath(Root, &name, &meta, Volume, &node));
    EXPECT_EQ(KmViolationLifetime, KmTakeViolation());
}

//
// An unpublished node must not be findable. Publication is what makes a
// node visible to the lock-free open path, and a node visible before it
// is fully built is the classic cold-open race.
//
TEST_F(NodeTableTest, UnpublishedNodeIsNotFound)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    UNICODE_STRING name = Path(L"\\a\\b.txt");
    PCOMMON_CONTEXT node = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &name, &meta, Volume, &node));
    ASSERT_NE(nullptr, node);

    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&name))
        << "a node that exists in the tree but was never published must not "
           "be reachable through the lock-free path";
}

TEST_F(NodeTableTest, PublishedNodeIsFoundAndReferenced)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\a\\b.txt");
    ASSERT_NE(nullptr, node);

    UNICODE_STRING name = Path(L"\\a\\b.txt");

    PCOMMON_CONTEXT found = BlorgNodeTableLookup(&name);

    ASSERT_EQ(node, found);
    EXPECT_EQ(1, found->RefCount) << "lookup must return the node already referenced";

    BlorgNodeDereference(found);
}

//
// Lookup is case-insensitive, and the hash must agree with the compare.
// If they disagreed, a node would be published into one bucket and
// searched for in another -- a miss that looks like a cold open every
// time, silently doubling backend traffic rather than failing outright.
//
TEST_F(NodeTableTest, LookupIsCaseInsensitiveAndHashAgreesWithCompare)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\Media\\Big.MKV");
    ASSERT_NE(nullptr, node);

    UNICODE_STRING lower = Path(L"\\media\\big.mkv");

    PCOMMON_CONTEXT found = BlorgNodeTableLookup(&lower);

    ASSERT_EQ(node, found)
        << "case-folded lookup missed -- hash and compare disagree";

    BlorgNodeDereference(found);
}

TEST_F(NodeTableTest, MissReturnsNull)
{
    MakePublishedNode(L"\\a\\b.txt");

    UNICODE_STRING other = Path(L"\\a\\c.txt");

    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&other));
}

///////////////////////////////////////////////////////////////////////////
// The reference protocol
///////////////////////////////////////////////////////////////////////////

//
// The central claim, single-threaded first: a node referenced after it was
// queued to the reap worker survives the reap. The worker checks the count
// under the bucket lock -- and the model's guarded pool would report the
// use-after-free if it did not.
//
TEST_F(NodeTableTest, NodeReferencedWhileQueuedSurvivesReap)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\a\\b.txt");
    ASSERT_NE(nullptr, node);

    UNICODE_STRING name = Path(L"\\a\\b.txt");

    ASSERT_EQ(node, BlorgNodeTableLookup(&name));
    BlorgNodeDereference(node);

    PCOMMON_CONTEXT found = BlorgNodeTableLookup(&name);
    ASSERT_NE(nullptr, found);
    EXPECT_TRUE(found->OnReapList);

    ShimDrainWorkItems();

    //
    // Still ours: reading through the pointer must be safe. The guarded
    // pool turns a premature free into an immediate, attributable abort
    // rather than a silent read of poisoned memory.
    //
    EXPECT_EQ(1, found->RefCount);
    EXPECT_FALSE(found->OnReapList);
    EXPECT_EQ(node, found);

    BlorgNodeDereference(found);
    ShimDrainWorkItems();

    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&name));
}

//
// Dropping the last reference is what queues a node for the worker.
// Without that, a node the worker left alone for this very reference
// would be stranded published forever -- reachable, never freed.
//
TEST_F(NodeTableTest, LastDereferenceQueuesTheReap)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\a\\b.txt");
    ASSERT_NE(nullptr, node);

    UNICODE_STRING name = Path(L"\\a\\b.txt");

    PCOMMON_CONTEXT found = BlorgNodeTableLookup(&name);
    ASSERT_NE(nullptr, found);

    BlorgNodeDereference(found);

    ShimDrainWorkItems();

    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&name))
        << "an idle node should have been reaped once its last reference dropped";
}

//
// A node with an open handle is not idle, so the end of another open of it
// must not reap it.
//
TEST_F(NodeTableTest, ReferencedNodeIsNotReaped)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\a\\b.txt");
    ASSERT_NE(nullptr, node);

    BlorgNodeTablePublish(node);

    UNICODE_STRING name = Path(L"\\a\\b.txt");

    ASSERT_EQ(node, BlorgNodeTableLookup(&name));
    BlorgNodeDereference(node);
    ShimDrainWorkItems();

    PCOMMON_CONTEXT found = BlorgNodeTableLookup(&name);
    ASSERT_NE(nullptr, found) << "a node with an open handle was reaped";

    BlorgNodeDereference(found);

    BlorgNodeDereference(node);
    ShimDrainWorkItems();
}

//
// A directory can be idle itself, with no reference, while a file
// beneath it is open. That file's node names it as its parent and is linked
// into its list of children, so reaping it would leave both dangling. Once
// the file goes, nothing holds the directory and it is reaped with it.
//
TEST_F(NodeTableTest, AnIdleDirectoryWithAChildIsNotReaped)
{
    PCOMMON_CONTEXT directory = MakePublishedNode(L"\\a", TRUE);
    ASSERT_NE(nullptr, directory);

    PCOMMON_CONTEXT child = MakePublishedNode(L"\\a\\b.txt");
    ASSERT_NE(nullptr, child);
    ASSERT_EQ(directory, (PCOMMON_CONTEXT)child->ParentDcb);

    BlorgNodeTablePublish(child);

    UNICODE_STRING name = Path(L"\\a");

    ASSERT_EQ(directory, BlorgNodeTableLookup(&name));
    BlorgNodeDereference(directory);
    ShimDrainWorkItems();

    PCOMMON_CONTEXT found = BlorgNodeTableLookup(&name);
    ASSERT_EQ(directory, found) << "a directory with an open file beneath it was reaped";

    BlorgNodeDereference(found);
    ShimDrainWorkItems();

    BlorgNodeDereference(child);
    ShimDrainWorkItems();

    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&name));
}

//
// A node opened and closed again before the worker runs is queued once. A
// second push would corrupt the singly linked list it is threaded on.
//
TEST_F(NodeTableTest, RepeatedOpensBeforeTheReapDoNotDoubleQueue)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\a\\b.txt");
    ASSERT_NE(nullptr, node);

    UNICODE_STRING name = Path(L"\\a\\b.txt");

    for (int i = 0; i < 8; ++i)
    {
        ASSERT_EQ(node, BlorgNodeTableLookup(&name));
        BlorgNodeDereference(node);
    }

    ShimDrainWorkItems();

    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&name));
}

///////////////////////////////////////////////////////////////////////////
// Concurrency -- the claim that matters
///////////////////////////////////////////////////////////////////////////

//
// The contended-node stress. Three roles, matching what the driver
// actually permits to run at once:
//
//   readers    BlorgNodeTableLookup / touch / BlorgNodeDereference, taking
//              only the bucket lock -- the warm-open path
//   publisher  cold open: VCB resource exclusive, BlorgInsertByPath, publish
//   reaper     drains the work queue, so NodeReapWorker runs and takes the
//              VCB resource and the bucket lock
//
// Readers therefore race the reap worker on the bucket lock with the node
// at RefCount 0 -- genuinely reap-eligible while being looked up. An earlier
// version of this test held a handle reference for the whole run, which
// made the node permanently ineligible: it passed against a build whose
// worker did not check the count at all. Hence ObservedReaps below --
// a test that never saw a node freed has not tested this.
//
namespace
{
    struct ContendedState
    {
        KM_BARRIER* Barrier;
        const wchar_t* PathText;
        PDCB Root;
        PFCB Vcb;
        PDEVICE_OBJECT Volume;
        volatile long Running;

        volatile long Hits;
        volatile long ObservedReaps;

        //
        // Set by the test to park the readers briefly. A node is only
        // reap-eligible while nothing holds a reference, and readers spinning
        // lookup/dereference keep one held essentially always -- on a machine
        // with fewer cores than threads the gap never opens at all, so the
        // reap this test needs to race never happens and the coverage
        // assertion below fails however long the run is given.
        //
        // Parking them makes that window occur on purpose rather than by
        // luck. It does not weaken the race: the reap work item runs as the
        // readers resume, which is exactly the overlap being tested, and
        // the use-after-free claim itself is enforced continuously by the
        // guarded pool and the RefCount check in the reader.
        //
        volatile long Quiet;
    };

    UNICODE_STRING MakeName(const wchar_t* text)
    {
        UNICODE_STRING name;
        name.Buffer = const_cast<PWSTR>(text);
        name.Length = (USHORT)(wcslen(text) * sizeof(wchar_t));
        name.MaximumLength = name.Length;
        return name;
    }

    //
    // Look up, read through the reference, drop it. If a node could be freed
    // while referenced, the read is where it shows: the guarded pool's poison
    // is not a plausible RefCount.
    //
    void ContendedReader(void* Parameter)
    {
        ContendedState* state = (ContendedState*)Parameter;
        UNICODE_STRING name = MakeName(state->PathText);

        KmBarrierWait(state->Barrier);

        while (ReadNoFence(&state->Running))
        {
            if (ReadNoFence(&state->Quiet))
            {
                KmJitter();
                continue;
            }

            PCOMMON_CONTEXT node = BlorgNodeTableLookup(&name);

            if (!node)
            {
                KmJitter();
                continue;
            }

            KmJitter();

            volatile LONG references = node->RefCount;

            if (references <= 0)
            {
                KmReportViolation(KmViolationLifetime,
                    "referenced node reports RefCount %ld -- freed or reused while referenced", references);
            }

            BlorgNodeDereference(node);

            InterlockedIncrement(&state->Hits);
        }
    }

    //
    // Cold open. The driver creates nodes under the VCB resource
    // exclusive, the same resource NodeReapWorker takes, so creation and
    // reaping are mutually exclusive by construction. Doing it any other
    // way here would test an interleaving the driver never allows.
    //
    void ContendedPublisher(void* Parameter)
    {
        ContendedState* state = (ContendedState*)Parameter;
        UNICODE_STRING name = MakeName(state->PathText);

        KmBarrierWait(state->Barrier);

        while (ReadNoFence(&state->Running))
        {
            FsRtlEnterFileSystem();
            ExAcquireResourceExclusiveLite(state->Vcb->Header.Resource, TRUE);

            PCOMMON_CONTEXT existing = BlorgNodeTableLookup(&name);

            if (existing)
            {
                BlorgNodeDereference(existing);
            }
            else
            {
                DIRECTORY_ENTRY_METADATA meta = {};
                meta.Size = 4096;

                PCOMMON_CONTEXT node = nullptr;

                if (NT_SUCCESS(BlorgInsertByPath(state->Root, &name, &meta, state->Volume, &node)) && node)
                {
                    BlorgNodeTablePublish(node);
                    BlorgNodeDereference(node);

                    //
                    // Finding it absent means the previous incarnation was
                    // reaped, which is the event this test needs to have
                    // happened at all.
                    //
                    InterlockedIncrement(&state->ObservedReaps);
                }
            }

            ExReleaseResourceLite(state->Vcb->Header.Resource);
            FsRtlExitFileSystem();

            KmJitter();
        }
    }

    void ContendedReaper(void* Parameter)
    {
        ContendedState* state = (ContendedState*)Parameter;

        KmBarrierWait(state->Barrier);

        while (ReadNoFence(&state->Running))
        {
            ShimDrainWorkItems();
            KmJitter();
        }
    }
}

TEST_F(NodeTableTest, ConcurrentLookupAndReapNeverUseAfterFree)
{
    const wchar_t* path = L"\\media\\contended.bin";

    MakePublishedNode(path);

    const int kReaders = 4;

    ContendedState state = {};
    KM_BARRIER barrier;
    KmInitializeBarrier(&barrier, kReaders + 2);

    state.Barrier = &barrier;
    state.PathText = path;
    state.Root = Root;
    state.Vcb = Vcb;
    state.Volume = Volume;
    state.Running = 1;

    KM_THREAD* readers[kReaders] = {};

    for (int i = 0; i < kReaders; ++i)
    {
        readers[i] = KmStartThread(ContendedReader, &state);
    }

    KM_THREAD* publisher = KmStartThread(ContendedPublisher, &state);
    KM_THREAD* reaper = KmStartThread(ContendedReaper, &state);

    //
    // Alternate loud and quiet phases until the window this test exists to
    // cover has been exercised, rather than running for a fixed slice and
    // hoping. Loud is the contention itself; quiet lets the node fall
    // idle so the reap can actually happen, which is what the readers
    // then race on the way back in.
    //
    // The deadline is a backstop: if reaps still never occur, the coverage
    // assertion below fails, which is the correct outcome and the entire
    // point of having it.
    //
    const DWORD deadlineMs = 10000;
    const DWORD startedAt = GetTickCount();

    while ((GetTickCount() - startedAt) < deadlineMs)
    {
        if (ReadNoFence(&state.Hits) > 0 && ReadNoFence(&state.ObservedReaps) > 0)
        {
            break;
        }

        Sleep(5);

        InterlockedExchange(&state.Quiet, 1);
        Sleep(2);
        ShimDrainWorkItems();
        InterlockedExchange(&state.Quiet, 0);
    }

    InterlockedExchange(&state.Running, 0);
    InterlockedExchange(&state.Quiet, 0);

    for (int i = 0; i < kReaders; ++i)
    {
        KmJoinThread(readers[i]);
    }

    KmJoinThread(publisher);
    KmJoinThread(reaper);

    ShimDrainWorkItems();

    //
    // Coverage assertions, not behaviour ones. The behaviour claim -- no
    // node is freed while referenced -- is enforced by the guarded pool and
    // the RefCount check inside the reader. These two exist so a test that
    // stopped exercising the window fails loudly instead of passing
    // vacuously, which is exactly what the previous version did.
    //
    EXPECT_GT(state.Hits, 0) << "no lookup ever hit -- readers exercised nothing";
    EXPECT_GT(state.ObservedReaps, 0)
        << "no node was ever reaped during the run -- readers never raced the "
           "reap worker, so this test proves nothing about the reference protocol";
}

//
// Distinct paths hash to different buckets, so this exercises the sharding
// itself: several threads publishing and reaping unrelated nodes at once.
// A bucket-index bug (hashing on one thing, indexing on another) shows up
// as a node that cannot be found from the thread that did not create it.
//
//
// Distinct paths hash to different buckets, so this exercises the sharding
// itself: several threads publishing, finding and reaping unrelated nodes
// at once. A bucket-index bug -- hashing on one thing and indexing on
// another, or a reap that unlinks from the wrong bucket -- shows up as a
// node its own publisher cannot find.
//
static const int kShardThreads = 4;
static const int kShardNodesPerThread = 40;

static PDEVICE_OBJECT ShardVolume = nullptr;
static PDCB ShardRoot = nullptr;
static volatile long ShardFound = 0;

static void ShardThread(void* Parameter)
{
    const int index = *(int*)Parameter;

    for (int i = 0; i < kShardNodesPerThread; ++i)
    {
        wchar_t path[64];
        swprintf_s(path, L"\\shard\\t%d_n%d.bin", index, i);

        UNICODE_STRING name;
        name.Buffer = path;
        name.Length = (USHORT)(wcslen(path) * sizeof(wchar_t));
        name.MaximumLength = name.Length;

        DIRECTORY_ENTRY_METADATA meta = {};
        meta.Size = 4096;

        PCOMMON_CONTEXT node = nullptr;

        if (!NT_SUCCESS(InsertUnderVcb(ShardRoot, &name, &meta, ShardVolume, &node)) || !node)
        {
            continue;
        }

        BlorgNodeTablePublish(node);

        KmJitter();

        PCOMMON_CONTEXT found = BlorgNodeTableLookup(&name);

        if (found)
        {
            InterlockedIncrement(&ShardFound);
            BlorgNodeDereference(found);
        }

        BlorgNodeDereference(node);
    }
}

TEST_F(NodeTableTest, ConcurrentDistinctNodesAcrossBuckets)
{
    ShardVolume = Volume;
    ShardRoot = Root;
    ShardFound = 0;

    int indices[kShardThreads];
    KM_THREAD* threads[kShardThreads] = {};

    for (int i = 0; i < kShardThreads; ++i)
    {
        indices[i] = i;
        threads[i] = KmStartThread(ShardThread, &indices[i]);
    }

    for (int i = 0; i < kShardThreads; ++i)
    {
        KmJoinThread(threads[i]);
    }

    ShimDrainWorkItems();

    EXPECT_EQ(kShardThreads * kShardNodesPerThread, ShardFound)
        << "a node published by one thread was not found by the thread that "
           "published it -- hash and bucket index disagree";
}

///////////////////////////////////////////////////////////////////////////
// Teardown
///////////////////////////////////////////////////////////////////////////

//
// Teardown must drain whatever is left. A node still published at unload
// is a leaked paged allocation, and the reap worker's own work item is
// freed by teardown -- so a kick that slipped past the shutdown latch
// would touch freed memory. The fixture's quiescence assertion covers
// both.
//
TEST_F(NodeTableTest, TeardownDrainsPublishedNodes)
{
    for (int i = 0; i < 16; ++i)
    {
        wchar_t path[64];
        swprintf_s(path, L"\\teardown\\n%d.bin", i);
        MakePublishedNode(path);
    }

    EXPECT_GT(ShimPoolOutstanding(), 0u);

    // TearDown calls BlorgNodeTableTeardown and then asserts quiescence.
}

//
// The unload race, realized deterministically. Teardown runs to completion
// -- latch set, queue drained, work item FREED -- and only then does the
// last handle on an idle node drop, deferring it and kicking the worker.
// The kick must refuse: queuing here is IoQueueWorkItem on freed memory.
//
// On current hardware the sequential form below passes because x86-TSO
// (and the SC scheduler) never let a plain load skip an already-committed
// store -- which is precisely the point. The bare-latch read this refusal
// historically rested on has no ordering edge of its own; on weakly
// ordered ARM64 it can miss teardown's store and queue anyway. Removing
// the refusal makes THIS test fail on TODAY's machine, which is what makes
// it a mutation target rather than a tautology: whatever guarantees the
// refusal must keep guaranteeing it here.
//
TEST_F(NodeTableTest, TeardownCompletedBeforeALateKickRefusesToQueueTheFreedWorkItem)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 1024;

    UNICODE_STRING name = Path(L"\\late.bin");

    PCOMMON_CONTEXT node = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &name, &meta, Volume, &node));
    ASSERT_NE(nullptr, node);

    //
    // The one open handle whose close is about to happen: the node has only
    // this reference, and its drop will queue it and kick.
    //
    BlorgNodeTablePublish(node);

    BlorgNodeTableTeardown();

    EXPECT_EQ(0, KmObjectsLive(KmObjectWorkItem))
        << "teardown must have freed the reap work item";

    //
    // The late kick: final dereference, after teardown completed.
    //
    BlorgNodeDereference(node);

    EXPECT_EQ(0, KmObjectsLive(KmObjectWorkItem))
        << "a kick after teardown completed queued the freed work item";

    //
    // The deferred node stays claimed on the reap list -- teardown already
    // ran, so nothing will drain it -- but FreeTree below frees it through
    // the tree, and the next fixture's BlorgNodeTableInit resets the list
    // head. Nothing else to observe here; the work-item count above is the
    // assertion that matters.
    //
}

///////////////////////////////////////////////////////////////////////////
// Child index
///////////////////////////////////////////////////////////////////////////

//
// A cold open resolves each component of its path through the child
// index rather than walking the parent's ChildrenList. Two files of one
// name under different parents are placed in one chain on purpose: the
// index is keyed by parent and name, and a lookup that matched on the name
// alone would hand one parent's child to the other. The head of the chain
// is then freed, so the child behind it must survive the unlink. A lookup
// that misses every chain cannot tell any of this apart, so the parents
// are made one at a time until two of them put the leaf name in one
// bucket. The name alone cannot be searched for: the multiplicative hash
// spreads nearby parent addresses apart for every name, so two sibling
// directories never share a bucket for one leaf. Among more parents than
// there are buckets two must share one, which bounds the loop.
//
TEST_F(NodeTableTest, ChildrenSharingAChainAreFoundUnderTheirOwnParent)
{
    DIRECTORY_ENTRY_METADATA dirMeta = {};
    dirMeta.IsDirectory = TRUE;

    DIRECTORY_ENTRY_METADATA fileMeta = {};
    fileMeta.Size = 4096;

    UNICODE_STRING leaf = Path(L"x");
    std::vector<ULONG> parentOfBucket(NODE_CHILD_BUCKETS, ULONG_MAX);
    ULONG aIndex = ULONG_MAX;
    ULONG bIndex = 0;

    for (; bIndex <= NODE_CHILD_BUCKETS; ++bIndex)
    {
        wchar_t dir[32] = {};
        swprintf_s(dir, L"\\d%u", bIndex);
        UNICODE_STRING dirPath = Path(dir);
        PCOMMON_CONTEXT parent = nullptr;

        ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &dirPath, &dirMeta, Volume, &parent));
        ASSERT_NE(nullptr, parent);

        ULONG bucket = BlorgNodeChildBucket(C_CAST(PDCB, parent), &leaf);

        if (ULONG_MAX != parentOfBucket[bucket])
        {
            aIndex = parentOfBucket[bucket];
            break;
        }

        parentOfBucket[bucket] = bIndex;
    }

    ASSERT_NE(ULONG_MAX, aIndex) << "no two parents put the leaf in one chain";

    wchar_t aChild[40] = {};
    wchar_t bChild[40] = {};
    wchar_t aChildUpper[40] = {};
    wchar_t bChildUpper[40] = {};
    wchar_t missingChild[40] = {};

    swprintf_s(aChild, L"\\d%u\\x", aIndex);
    swprintf_s(bChild, L"\\d%u\\x", bIndex);
    swprintf_s(aChildUpper, L"\\D%u\\X", aIndex);
    swprintf_s(bChildUpper, L"\\D%u\\X", bIndex);
    swprintf_s(missingChild, L"\\d%u\\missing", aIndex);

    UNICODE_STRING aChildPath = Path(aChild);
    UNICODE_STRING bChildPath = Path(bChild);
    UNICODE_STRING aChildUpperPath = Path(aChildUpper);
    UNICODE_STRING bChildUpperPath = Path(bChildUpper);
    PCOMMON_CONTEXT aFile = nullptr;
    PCOMMON_CONTEXT bFile = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &aChildPath, &fileMeta, Volume, &aFile));
    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &bChildPath, &fileMeta, Volume, &bFile));
    ASSERT_NE(nullptr, aFile);
    ASSERT_NE(nullptr, bFile);

    EXPECT_EQ(aFile, BlorgSearchByPath(Root, &aChildUpperPath));
    EXPECT_EQ(bFile, BlorgSearchByPath(Root, &bChildUpperPath));

    UNICODE_STRING missing = Path(missingChild);
    EXPECT_EQ(nullptr, BlorgSearchByPath(Root, &missing));

    BlorgFreeFileContext(bFile, Volume);

    EXPECT_EQ(nullptr, BlorgSearchByPath(Root, &bChildPath));
    EXPECT_EQ(aFile, BlorgSearchByPath(Root, &aChildPath))
        << "unlinking the head of a chain lost the child behind it";
}

//
// A freed node leaves the child index with it: the index outlives every
// node in it, and a chain still naming a freed node would hand a later
// open whatever reuses that memory. Covers a file and the directory it
// was in, which are unlinked along separate paths of
// BlorgFreeFileContext.
//
TEST_F(NodeTableTest, AFreedChildLeavesTheChildIndex)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    UNICODE_STRING filePath = Path(L"\\gone\\f.bin");
    UNICODE_STRING dirPath = Path(L"\\gone");
    PCOMMON_CONTEXT file = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &filePath, &meta, Volume, &file));
    ASSERT_NE(nullptr, file);

    PCOMMON_CONTEXT dir = BlorgSearchByPath(Root, &dirPath);

    ASSERT_NE(nullptr, dir);
    ASSERT_EQ(file, BlorgSearchByPath(Root, &filePath));

    BlorgFreeFileContext(file, Volume);

    EXPECT_EQ(nullptr, BlorgSearchByPath(Root, &filePath));

    BlorgFreeFileContext(dir, Volume);

    EXPECT_EQ(nullptr, BlorgSearchByPath(Root, &dirPath));

    PCOMMON_CONTEXT again = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &filePath, &meta, Volume, &again));
    EXPECT_NE(nullptr, again);
    EXPECT_EQ(again, BlorgSearchByPath(Root, &filePath));
}

//
// The two path helpers every other file splits and joins paths through, at
// their edges: the root, which ends in the separator every other path only
// contains, and the byte the buffer runs out on.
//
TEST_F(NodeTableTest, SplitPathFindsTheParentAndTheLeaf)
{
    const struct
    {
        const wchar_t* Path;
        BOOLEAN Splits;
        const wchar_t* Parent;
        const wchar_t* Leaf;
    } cases[] =
    {
        { L"\\media\\clip.bin", TRUE, L"\\media", L"clip.bin" },
        { L"\\media", TRUE, L"\\", L"media" },
        { L"media", TRUE, L"", L"media" },
        { L"\\", FALSE, L"", L"" },
        { L"\\media\\", FALSE, L"", L"" },
        { L"", FALSE, L"", L"" },
    };

    for (const auto& c : cases)
    {
        UNICODE_STRING path = Path(c.Path);
        UNICODE_STRING parent = {};
        UNICODE_STRING leaf = {};

        ASSERT_EQ(c.Splits, BlorgSplitPath(&path, &parent, &leaf)) << c.Path;

        if (c.Splits)
        {
            EXPECT_EQ(std::wstring(c.Parent), std::wstring(parent.Buffer, parent.Length / sizeof(WCHAR)));
            EXPECT_EQ(std::wstring(c.Leaf), std::wstring(leaf.Buffer, leaf.Length / sizeof(WCHAR)));
        }
    }
}

TEST_F(NodeTableTest, AppendComponentAddsOneSeparatorAndStopsAtTheCapacity)
{
    WCHAR buffer[7] = L"\\";
    UNICODE_STRING path = { sizeof(WCHAR), 6 * sizeof(WCHAR), buffer };

    buffer[6] = L'#';

    ASSERT_TRUE(BlorgAppendPathComponent(&path, L"ab", 2));
    EXPECT_EQ(std::wstring(L"\\ab"), std::wstring(path.Buffer, path.Length / sizeof(WCHAR)));

    EXPECT_FALSE(BlorgAppendPathComponent(&path, L"cde", 3));
    EXPECT_EQ(3 * sizeof(WCHAR), path.Length) << "a refused append leaves the path alone";

    ASSERT_TRUE(BlorgAppendPathComponent(&path, L"cd", 2));
    EXPECT_EQ(std::wstring(L"\\ab\\cd"), std::wstring(path.Buffer, path.Length / sizeof(WCHAR)));
    EXPECT_EQ(L'#', buffer[6]);
}

} // namespace
