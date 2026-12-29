#include <gtest/gtest.h>

#include <cwchar>
#include <string>
#include <vector>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "OpenNode.h"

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

        BlorgNodeTableInit();
        PoolBefore = ShimPoolOutstanding();
    }

    void TearDown() override
    {
        EXPECT_EQ(PoolBefore, ShimPoolOutstanding()) << "a node outlived its last reference";

        StructsModelDestroyVolume(Volume);

        KmAssertQuiescent("NodeTableTest teardown");
    }

    PCOMMON_CONTEXT Open(const wchar_t* path, BOOLEAN isDirectory = FALSE)
    {
        DIRECTORY_ENTRY_METADATA meta = {};
        meta.Size = isDirectory ? 0 : 4096;
        meta.IsDirectory = isDirectory;

        const UNICODE_STRING name = Path(path);

        return OpenNode(&name, &meta, Volume);
    }

    static PCOMMON_CONTEXT Lookup(const wchar_t* path)
    {
        const UNICODE_STRING name = Path(path);

        return BlorgNodeTableLookup(&name);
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
    SIZE_T PoolBefore = 0;
};

TEST_F(NodeTableTest, AnOpenNodeIsFoundInAnyCaseAndReferenced)
{
    PCOMMON_CONTEXT node = Open(L"\\Media\\Big.MKV");
    ASSERT_NE(nullptr, node);
    EXPECT_EQ(1, node->RefCount);

    EXPECT_EQ(node, Lookup(L"\\media\\big.mkv"));
    EXPECT_EQ(2, node->RefCount);

    EXPECT_EQ(nullptr, Lookup(L"\\media\\big.mk"));
    EXPECT_EQ(nullptr, Lookup(L"\\media")) << "nobody opened the folder";

    BlorgNodeDereference(node);
    BlorgNodeDereference(node);
}

TEST_F(NodeTableTest, ANewNodeTakesWhatTheServerSaid)
{
    const UNICODE_STRING path = Path(L"\\a.bin");
    const PATH_CACHE_TICKET ticket = { 5, 6 };
    DIRECTORY_ENTRY_METADATA meta = {};

    meta.Size = 4097;
    meta.CreationTime = 1;
    meta.LastAccessedTime = 2;
    meta.LastModifiedTime = 3;

    PCOMMON_CONTEXT node = nullptr;
    ASSERT_EQ(STATUS_SUCCESS, BlorgNodeTableOpen(&path, &meta, &ticket, Volume, &node));

    EXPECT_EQ(BLORGFS_FCB_SIGNATURE, GET_NODE_TYPE(node));
    EXPECT_EQ(4097, node->Header.FileSize.QuadPart);
    EXPECT_EQ(1u, node->CreationTime);
    EXPECT_EQ(2u, node->LastAccessedTime);
    EXPECT_EQ(3u, node->LastModifiedTime);
    EXPECT_EQ(0, memcmp(&ticket, &C_CAST(PFCB, node)->MetaTicket, sizeof(ticket)));

    BlorgNodeDereference(node);
}

TEST_F(NodeTableTest, TheLastDereferenceFreesTheNode)
{
    PCOMMON_CONTEXT node = Open(L"\\a\\b.txt");
    ASSERT_NE(nullptr, node);

    volatile LONG freed = 0;
    ShimWatchFree(node, &freed);

    ASSERT_EQ(node, Lookup(L"\\a\\b.txt"));
    BlorgNodeDereference(node);
    EXPECT_EQ(0, freed);

    BlorgNodeDereference(node);
    EXPECT_EQ(1, freed);
    EXPECT_EQ(nullptr, Lookup(L"\\a\\b.txt"));
}

TEST_F(NodeTableTest, ASecondOpenGetsTheNodeThatIsThere)
{
    for (const BOOLEAN isDirectory : { FALSE, TRUE })
    {
        PCOMMON_CONTEXT node = Open(L"\\a\\b", isDirectory);
        ASSERT_NE(nullptr, node);

        const SIZE_T pool = ShimPoolOutstanding();

        EXPECT_EQ(node, Open(L"\\A\\B", isDirectory));
        EXPECT_EQ(2, node->RefCount);
        EXPECT_EQ(pool, ShimPoolOutstanding()) << "the node that lost was kept";

        BlorgNodeDereference(node);
        BlorgNodeDereference(node);
    }
}

TEST_F(NodeTableTest, ANodeOfTheOtherKindLeavesThePathToTheNewOne)
{
    for (const BOOLEAN isDirectory : { FALSE, TRUE })
    {
        for (const bool oldFirst : { true, false })
        {
            PCOMMON_CONTEXT old = Open(L"\\a", !isDirectory);
            ASSERT_NE(nullptr, old);
            PCOMMON_CONTEXT now = Open(L"\\a", isDirectory);
            ASSERT_NE(nullptr, now);

            EXPECT_NE(old, now);
            EXPECT_EQ(isDirectory, BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(now));
            EXPECT_EQ(now, Lookup(L"\\a"));
            BlorgNodeDereference(now);

            volatile LONG freed = 0;
            ShimWatchFree(oldFirst ? old : now, &freed);
            BlorgNodeDereference(oldFirst ? old : now);
            EXPECT_EQ(1, freed);

            if (oldFirst)
            {
                EXPECT_EQ(now, Lookup(L"\\a"));
                BlorgNodeDereference(now);
            }
            else
            {
                EXPECT_EQ(nullptr, Lookup(L"\\a")) << "the old node came back";
            }

            BlorgNodeDereference(oldFirst ? now : old);
        }
    }
}

TEST_F(NodeTableTest, NodesThatShareABucketLeaveItAlone)
{
    const int kNodes = 300;
    std::vector<std::wstring> paths;
    std::vector<PCOMMON_CONTEXT> nodes;

    for (int i = 0; i < kNodes; ++i)
    {
        paths.push_back(L"\\shard\\n" + std::to_wstring(i) + L".bin");
        nodes.push_back(Open(paths.back().c_str()));
        ASSERT_NE(nullptr, nodes.back());
    }

    for (int i = 0; i < kNodes; i += 2)
    {
        BlorgNodeDereference(nodes[i]);
    }

    for (int i = 0; i < kNodes; ++i)
    {
        EXPECT_EQ((i % 2) ? nodes[i] : nullptr, Lookup(paths[i].c_str())) << i;
    }

    for (int i = 1; i < kNodes; i += 2)
    {
        BlorgNodeDereference(nodes[i]);
        BlorgNodeDereference(nodes[i]);
    }
}

TEST_F(NodeTableTest, AnOpenThatRunsOutOfMemoryLeavesNothing)
{
    for (const BOOLEAN isDirectory : { FALSE, TRUE })
    {
        LONG failAt = 0;

        for (;; ++failAt)
        {
            ASSERT_LT(failAt, 16);
            ShimPoolFailAt(failAt);

            PCOMMON_CONTEXT node = Open(L"\\a.bin", isDirectory);

            ShimPoolFailAt(-1);

            if (node)
            {
                BlorgNodeDereference(node);
                break;
            }

            EXPECT_EQ(PoolBefore, ShimPoolOutstanding()) << failAt;
            EXPECT_EQ(nullptr, Lookup(L"\\a.bin")) << failAt;
        }

        EXPECT_GT(failAt, 0);
    }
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
