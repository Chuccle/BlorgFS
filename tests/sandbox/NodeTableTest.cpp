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

        UNICODE_STRING rootName = Path(L"\\");

        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateDCB(&Root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, Volume));
        ASSERT_NE(nullptr, Root);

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

TEST_F(NodeTableTest, AnInsertWithoutTheVcbResourceIsReported)
{
    UNICODE_STRING name = Path(L"\\unlocked.bin");
    DIRECTORY_ENTRY_METADATA meta = {};
    PCOMMON_CONTEXT node = nullptr;

    KmExpectViolation(KmViolationLifetime);
    EXPECT_EQ(STATUS_SUCCESS, BlorgInsertByPath(Root, &name, &meta, Volume, &node));
    EXPECT_EQ(KmViolationLifetime, KmTakeViolation());
}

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

    EXPECT_EQ(1, found->RefCount);
    EXPECT_FALSE(found->OnReapList);
    EXPECT_EQ(node, found);

    BlorgNodeDereference(found);
    ShimDrainWorkItems();

    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&name));
}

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

    EXPECT_GT(state.Hits, 0) << "no lookup ever hit -- readers exercised nothing";
    EXPECT_GT(state.ObservedReaps, 0)
        << "no node was ever reaped during the run -- readers never raced the "
           "reap worker, so this test proves nothing about the reference protocol";
}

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

TEST_F(NodeTableTest, TeardownDrainsPublishedNodes)
{
    for (int i = 0; i < 16; ++i)
    {
        wchar_t path[64];
        swprintf_s(path, L"\\teardown\\n%d.bin", i);
        MakePublishedNode(path);
    }

    EXPECT_GT(ShimPoolOutstanding(), 0u);
}

TEST_F(NodeTableTest, TeardownCompletedBeforeALateKickRefusesToQueueTheFreedWorkItem)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 1024;

    UNICODE_STRING name = Path(L"\\late.bin");

    PCOMMON_CONTEXT node = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &name, &meta, Volume, &node));
    ASSERT_NE(nullptr, node);

    BlorgNodeTablePublish(node);

    BlorgNodeTableTeardown();

    EXPECT_EQ(0, KmObjectsLive(KmObjectWorkItem))
        << "teardown must have freed the reap work item";

    BlorgNodeDereference(node);

    EXPECT_EQ(0, KmObjectsLive(KmObjectWorkItem))
        << "a kick after teardown completed queued the freed work item";
}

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

}
