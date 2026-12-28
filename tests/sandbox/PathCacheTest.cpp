#include <gtest/gtest.h>

#include <string>
#include <vector>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "ListingBuilder.h"

namespace
{

class FreshDriverState : public ::testing::EmptyTestEventListener
{
public:
    void OnTestStart(const ::testing::TestInfo&) override
    {
        global = Settings;
        BlorgPathCacheInit();
        BlorgReadInit();
        BlorgStatisticsReset();
    }

    void OnTestEnd(const ::testing::TestInfo& Test) override
    {
        BlorgPathCacheCleanup();
        KmAssertQuiescent(Test.name());
    }

private:
    const decltype(global) Settings = global;
};

const bool FreshDriverStateRegistered =
    (::testing::UnitTest::GetInstance()->listeners().Append(new FreshDriverState), true);

class PathCacheTest : public ::testing::Test
{
};

DIRECTORY_ENTRY_METADATA MakeMeta(ULONG64 Size, BOOLEAN IsDirectory)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = Size;
    meta.CreationTime = 100;
    meta.LastAccessedTime = 200;
    meta.LastModifiedTime = 300;
    meta.IsDirectory = IsDirectory;
    return meta;
}

TEST_F(PathCacheTest, InsertExistsThenLookupHitsWithMetadataWithinTtl)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\media\\movies\\alpha.mkv");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(123456789ULL, FALSE);

    BlorgPathCacheInsertExists(&path, &meta, TicketNow());

    DIRECTORY_ENTRY_METADATA out = {};
    EXPECT_EQ(PathCacheExists, BlorgPathCacheLookup(&path, &out, nullptr, nullptr));
    EXPECT_EQ(meta.Size, out.Size);
    EXPECT_EQ(meta.CreationTime, out.CreationTime);
    EXPECT_EQ(meta.LastAccessedTime, out.LastAccessedTime);
    EXPECT_EQ(meta.LastModifiedTime, out.LastModifiedTime);
    EXPECT_EQ(meta.IsDirectory, out.IsDirectory);
}

TEST_F(PathCacheTest, InsertNotFoundThenLookupReturnsNotFoundWithinTtl)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\media\\movies\\missing.mkv");

    BlorgPathCacheInsertNotFound(&path, TicketNow());

    EXPECT_EQ(PathCacheNotFound, BlorgPathCacheLookup(&path, nullptr, nullptr, nullptr));
}

TEST_F(PathCacheTest, LookupOfNeverInsertedPathMisses)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\media\\movies\\never-inserted.mkv");

    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&path, nullptr, nullptr, nullptr));
}

TEST_F(PathCacheTest, ReinsertingACachedPathRefreshesItInPlace)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\media\\movies\\epsilon.mkv");
    DIRECTORY_ENTRY_METADATA first = MakeMeta(111, FALSE);
    DIRECTORY_ENTRY_METADATA second = MakeMeta(222, TRUE);

    BlorgPathCacheInsertExists(&path, &first, TicketNow());
    BlorgPathCacheInsertExists(&path, &second, TicketNow());

    DIRECTORY_ENTRY_METADATA out = {};
    EXPECT_EQ(PathCacheExists, BlorgPathCacheLookup(&path, &out, nullptr, nullptr));
    EXPECT_EQ(second.Size, out.Size) << "the refresh must overwrite the stale metadata";
    EXPECT_EQ(second.IsDirectory, out.IsDirectory);
}

TEST_F(PathCacheTest, LookupAfterTtlExpiryMisses)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\media\\movies\\beta.mkv");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(42, FALSE);

    BlorgPathCacheInsertExists(&path, &meta, TicketNow());
    ASSERT_EQ(PathCacheExists, BlorgPathCacheLookup(&path, nullptr, nullptr, nullptr))
        << "sanity: the entry must be live before it can prove expiry";

    ShimAdvanceInterruptTime(60ULL * 10ULL * 1000ULL * 1000ULL);

    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&path, nullptr, nullptr, nullptr));
}

TEST_F(PathCacheTest, TargetedInvalidationRemovesExactlyThatPath)
{
    UNICODE_STRING victim = RTL_CONSTANT_STRING(L"\\media\\movies\\gamma.mkv");
    UNICODE_STRING bystander = RTL_CONSTANT_STRING(L"\\media\\movies\\delta.mkv");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(7, FALSE);

    BlorgPathCacheInsertExists(&victim, &meta, TicketNow());
    BlorgPathCacheInsertExists(&bystander, &meta, TicketNow());

    BlorgPathCacheInvalidate(&victim);

    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&victim, nullptr, nullptr, nullptr));
    EXPECT_EQ(PathCacheExists, BlorgPathCacheLookup(&bystander, nullptr, nullptr, nullptr))
        << "invalidating one path evicted an unrelated one";
}

TEST_F(PathCacheTest, InvalidatingAnUncachedPathIsANoOp)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\media\\movies\\never-cached.mkv");

    BlorgPathCacheInvalidate(&path);

    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&path, nullptr, nullptr, nullptr));
}

TEST_F(PathCacheTest, PrefixInvalidationRemovesSubtreeButNotSiblings)
{
    UNICODE_STRING dir = RTL_CONSTANT_STRING(L"\\media\\movies\\Foo");
    UNICODE_STRING dirItself = RTL_CONSTANT_STRING(L"\\media\\movies\\Foo");
    UNICODE_STRING inDirA = RTL_CONSTANT_STRING(L"\\media\\movies\\Foo\\reel1.mkv");
    UNICODE_STRING inDirB = RTL_CONSTANT_STRING(L"\\media\\movies\\Foo\\reel2.mkv");
    UNICODE_STRING sibling = RTL_CONSTANT_STRING(L"\\media\\movies\\Foobar\\reel1.mkv");
    UNICODE_STRING unrelated = RTL_CONSTANT_STRING(L"\\media\\movies\\Bar\\reel1.mkv");

    DIRECTORY_ENTRY_METADATA meta = MakeMeta(9, FALSE);
    DIRECTORY_ENTRY_METADATA dirMeta = MakeMeta(0, TRUE);

    BlorgPathCacheInsertExists(&inDirA, &meta, TicketNow());
    BlorgPathCacheInsertExists(&inDirB, &meta, TicketNow());
    BlorgPathCacheInsertExists(&dirItself, &dirMeta, TicketNow());
    BlorgPathCacheInsertExists(&sibling, &meta, TicketNow());
    BlorgPathCacheInsertExists(&unrelated, &meta, TicketNow());

    BlorgPathCacheInvalidatePrefix(&dir);

    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&inDirA, nullptr, nullptr, nullptr));
    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&inDirB, nullptr, nullptr, nullptr));
    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&dirItself, nullptr, nullptr, nullptr))
        << "the directory itself is within its own prefix";

    EXPECT_EQ(PathCacheExists, BlorgPathCacheLookup(&sibling, nullptr, nullptr, nullptr))
        << "\\Foobar is not under \\Foo -- a prefix match without the "
           "boundary check would wrongly evict it";
    EXPECT_EQ(PathCacheExists, BlorgPathCacheLookup(&unrelated, nullptr, nullptr, nullptr));
}

TEST_F(PathCacheTest, RootPrefixInvalidationRemovesItsChildren)
{
    UNICODE_STRING root = RTL_CONSTANT_STRING(L"\\");
    UNICODE_STRING rootChild = RTL_CONSTANT_STRING(L"\\rootlevel.bin");
    UNICODE_STRING deeperChild = RTL_CONSTANT_STRING(L"\\media\\nested.bin");

    BlorgPathCacheInsertNotFound(&rootChild, TicketNow());
    BlorgPathCacheInsertNotFound(&deeperChild, TicketNow());

    ASSERT_EQ(PathCacheNotFound, BlorgPathCacheLookup(&rootChild, nullptr, nullptr, nullptr))
        << "sanity: the negative entry must be live before invalidation can prove anything";

    BlorgPathCacheInvalidatePrefix(&root);

    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&rootChild, nullptr, nullptr, nullptr))
        << "a root listing refresh must drop memoized results for root-level children -- "
           "otherwise a file that has since appeared on the backend stays unopenable "
           "until the TTL lapses, while being visible in the listing";
    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&deeperChild, nullptr, nullptr, nullptr))
        << "the root's subtree is the whole volume, so deeper paths must go too";
}

TEST_F(PathCacheTest, NonRootPrefixInvalidationRemovesItsChildren)
{
    UNICODE_STRING dir = RTL_CONSTANT_STRING(L"\\media");
    UNICODE_STRING child = RTL_CONSTANT_STRING(L"\\media\\controlcase.bin");

    BlorgPathCacheInsertNotFound(&child, TicketNow());
    ASSERT_EQ(PathCacheNotFound, BlorgPathCacheLookup(&child, nullptr, nullptr, nullptr));

    BlorgPathCacheInvalidatePrefix(&dir);

    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&child, nullptr, nullptr, nullptr));
}

TEST_F(PathCacheTest, InsertUnderPressureEvictsRatherThanGrowingUnbounded)
{
    const int kPaths = 8000;
    std::vector<std::wstring> names(kPaths);
    std::vector<UNICODE_STRING> paths(kPaths);

    for (int i = 0; i < kPaths; ++i)
    {
        wchar_t buf[64];
        swprintf_s(buf, L"\\media\\pressure\\%05d.bin", i);
        names[i] = buf;
        paths[i].Buffer = const_cast<PWSTR>(names[i].c_str());
        paths[i].Length = (USHORT)(names[i].size() * sizeof(wchar_t));
        paths[i].MaximumLength = paths[i].Length;
    }

    DIRECTORY_ENTRY_METADATA meta = MakeMeta(1, FALSE);

    for (int i = 0; i < kPaths; ++i)
    {
        BlorgPathCacheInsertExists(&paths[i], &meta, TicketNow());
    }

    EXPECT_EQ(PathCacheExists, BlorgPathCacheLookup(&paths[kPaths - 1], nullptr, nullptr, nullptr))
        << "the most recently inserted entry must survive its own insert";

    int hits = 0;
    for (int i = 0; i < kPaths; ++i)
    {
        if (PathCacheExists == BlorgPathCacheLookup(&paths[i], nullptr, nullptr, nullptr))
        {
            hits++;
        }
    }

    EXPECT_LT(hits, kPaths)
        << "all " << kPaths << " distinct paths are still cached -- "
           "eviction under the per-bucket cap did not fire";
}

class PathCacheListingTest : public PathCacheTest
{
protected:
    static UNICODE_STRING Path(const std::wstring& Text)
    {
        UNICODE_STRING path;
        path.Buffer = const_cast<PWSTR>(Text.c_str());
        path.Length = C_CAST(USHORT, Text.size() * sizeof(wchar_t));
        path.MaximumLength = path.Length;
        return path;
    }

    static PATH_CACHE_RESULT Lookup(const std::wstring& Text, DIRECTORY_ENTRY_METADATA* Meta = nullptr)
    {
        UNICODE_STRING path = Path(Text);
        return BlorgPathCacheLookup(&path, Meta, nullptr, nullptr);
    }

    static void Publish(const std::wstring& Dir, PDIRECTORY_INFO Listing, const PATH_CACHE_TICKET* Ticket, BOOLEAN ExpectCurrent)
    {
        UNICODE_STRING dir = Path(Dir);

        ASSERT_NE(nullptr, Listing);
        EXPECT_EQ(ExpectCurrent, BlorgPathCachePublishListing(&dir, Listing, Ticket));
        BlorgReleaseDirectoryInfo(Listing);
    }

    static PDIRECTORY_INFO LookupListing(const std::wstring& Dir, BOOLEAN* Stale = nullptr, BOOLEAN* RefreshOwed = nullptr)
    {
        BOOLEAN stale, owed;
        UNICODE_STRING dir = Path(Dir);
        return BlorgPathCacheLookupListing(&dir, Stale ? Stale : &stale, RefreshOwed ? RefreshOwed : &owed);
    }

    static std::wstring FirstFileName(const DIRECTORY_INFO* Listing)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(const_cast<PDIRECTORY_INFO>(Listing), 0);
        return std::wstring(file->Name, file->NameLength);
    }

    static constexpr ULONG64 kSecond = 10ULL * 1000ULL * 1000ULL;
};

TEST_F(PathCacheListingTest, FreshListingIsServedWithoutOwingARefresh)
{
    Publish(L"\\lst\\fresh", BuildSyntheticListing(2, 0), TicketNow(), TRUE);

    BOOLEAN stale = TRUE;
    BOOLEAN owed = TRUE;
    PDIRECTORY_INFO listing = LookupListing(L"\\lst\\fresh", &stale, &owed);

    ASSERT_NE(nullptr, listing) << "a listing within the TTL must answer a re-list";
    EXPECT_EQ(2u, listing->FileCount);
    EXPECT_FALSE(stale);
    EXPECT_FALSE(owed);

    BlorgReleaseDirectoryInfo(listing);
}

TEST_F(PathCacheListingTest, StaleListingAnswersOnlyQueriesAndOwesOneRefresh)
{
    Publish(L"\\lst\\stale", BuildSyntheticListing(1, 0), TicketNow(), TRUE);
    ShimAdvanceInterruptTime(5 * kSecond);

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\stale\\file0.bin"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\stale\\gained.bin"))
        << "a stale listing must not answer an open's not-found";

    BOOLEAN stale = FALSE;
    BOOLEAN owed = FALSE;
    PDIRECTORY_INFO first = LookupListing(L"\\lst\\stale", &stale, &owed);
    ASSERT_NE(nullptr, first);
    EXPECT_TRUE(stale);
    EXPECT_TRUE(owed) << "the first stale query owes the refresh";

    PDIRECTORY_INFO second = LookupListing(L"\\lst\\stale", &stale, &owed);
    ASSERT_NE(nullptr, second);
    EXPECT_TRUE(stale);
    EXPECT_FALSE(owed) << "the refresh is owed once per snapshot, not once per query";

    BlorgReleaseDirectoryInfo(first);
    BlorgReleaseDirectoryInfo(second);
}

TEST_F(PathCacheListingTest, ListingPastTheStaleWindowIsGone)
{
    Publish(L"\\lst\\old", BuildSyntheticListing(1, 0), TicketNow(), TRUE);
    ShimAdvanceInterruptTime(31 * kSecond);

    EXPECT_EQ(nullptr, LookupListing(L"\\lst\\old"));
}

TEST_F(PathCacheListingTest, LaterIssuedFetchWinsWhicheverCompletesFirst)
{
    PATH_CACHE_TICKET older;
    PATH_CACHE_TICKET newer;

    BlorgPathCacheTakeTicket(&older);
    ShimAdvanceInterruptTime(1);
    BlorgPathCacheTakeTicket(&newer);

    Publish(L"\\lst\\order", BuildSyntheticListingNamed(L"newer.bin", L"d"), &newer, TRUE);
    Publish(L"\\lst\\order", BuildSyntheticListingNamed(L"older.bin", L"d"), &older, FALSE);

    PDIRECTORY_INFO listing = LookupListing(L"\\lst\\order");
    ASSERT_NE(nullptr, listing);
    EXPECT_EQ(L"newer.bin", FirstFileName(listing));
    BlorgReleaseDirectoryInfo(listing);
}

TEST_F(PathCacheListingTest, TicketTakenBeforeAnInvalidationIsRefused)
{
    PATH_CACHE_TICKET ticket;
    BlorgPathCacheTakeTicket(&ticket);

    UNICODE_STRING changed = RTL_CONSTANT_STRING(L"\\lst\\raced\\gone.bin");
    BlorgPathCacheInvalidate(&changed);

    Publish(L"\\lst\\raced", BuildSyntheticListing(1, 0), &ticket, FALSE);
    EXPECT_EQ(nullptr, LookupListing(L"\\lst\\raced"));

    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\lst\\raced\\file0.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(1, FALSE);
    BlorgPathCacheInsertExists(&file, &meta, &ticket);
    BlorgPathCacheInsertNotFound(&changed, &ticket);

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\raced\\file0.bin"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\raced\\gone.bin"));

    PATH_CACHE_TICKET after;
    BlorgPathCacheTakeTicket(&after);
    Publish(L"\\lst\\raced", BuildSyntheticListing(1, 0), &after, TRUE);

    PDIRECTORY_INFO listing = LookupListing(L"\\lst\\raced");
    ASSERT_NE(nullptr, listing);
    BlorgReleaseDirectoryInfo(listing);
}

TEST_F(PathCacheListingTest, WhatAListingAnswersCarriesTheListingsTicket)
{
    PATH_CACHE_TICKET fetched;
    BlorgPathCacheTakeTicket(&fetched);
    Publish(L"\\lst\\provenance", BuildSyntheticListing(1, 0), &fetched, TRUE);

    UNICODE_STRING elsewhere = RTL_CONSTANT_STRING(L"\\lst\\elsewhere\\gone.bin");
    BlorgPathCacheInvalidate(&elsewhere);

    PATH_CACHE_TICKET ticket;
    BlorgPathCacheTakeTicket(&ticket);

    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\lst\\provenance\\file0.bin");
    ASSERT_EQ(PathCacheExists, BlorgPathCacheLookup(&file, nullptr, &ticket, nullptr));

    EXPECT_EQ(fetched.Sequence, ticket.Sequence);
    EXPECT_EQ(fetched.IssueTime, ticket.IssueTime);
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&ticket));
}

TEST_F(PathCacheListingTest, AListingAnswersForEverythingInIt)
{
    PDIRECTORY_INFO listing = BuildSyntheticListing(2000, 2);
    ASSERT_NE(nullptr, listing);

    PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(listing, 1999);
    file->CreationTime = 1;
    file->LastAccessedTime = 2;
    file->LastModifiedTime = 3;

    PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(listing, 1);
    sub->CreationTime = 4;
    sub->LastAccessedTime = 5;
    sub->LastModifiedTime = 6;

    UNICODE_STRING kept = RTL_CONSTANT_STRING(L"\\lst\\kept.bin");
    DIRECTORY_ENTRY_METADATA out = MakeMeta(1, FALSE);
    BlorgPathCacheInsertExists(&kept, &out, TicketNow());

    Publish(L"\\lst\\all", listing, TicketNow(), TRUE);

    memset(&out, 0xff, sizeof(out));
    ASSERT_EQ(PathCacheExists, Lookup(L"\\lst\\all\\file1999.bin", &out));
    EXPECT_EQ(2999u, out.Size);
    EXPECT_EQ(1u, out.CreationTime);
    EXPECT_EQ(2u, out.LastAccessedTime);
    EXPECT_EQ(3u, out.LastModifiedTime);
    EXPECT_FALSE(out.IsDirectory);
    EXPECT_FALSE(out.NoStore);

    memset(&out, 0xff, sizeof(out));
    ASSERT_EQ(PathCacheExists, Lookup(L"\\lst\\all\\dir1", &out));
    EXPECT_EQ(0u, out.Size);
    EXPECT_EQ(4u, out.CreationTime);
    EXPECT_EQ(5u, out.LastAccessedTime);
    EXPECT_EQ(6u, out.LastModifiedTime);
    EXPECT_TRUE(out.IsDirectory);
    EXPECT_FALSE(out.NoStore);

    EXPECT_EQ(PathCacheNotFound, Lookup(L"\\lst\\all\\file2000.bin"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\all\\dir1\\file0.bin"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\all"));
    EXPECT_EQ(PathCacheExists, Lookup(L"\\lst\\kept.bin")) << "a large listing pushed out another folder's file";
}

TEST_F(PathCacheListingTest, AListingAnswersBeforeWhatWasAskedForEarlier)
{
    UNICODE_STRING dir = RTL_CONSTANT_STRING(L"\\lst\\newer");
    UNICODE_STRING gained = RTL_CONSTANT_STRING(L"\\lst\\newer\\file0.bin");
    UNICODE_STRING lost = RTL_CONSTANT_STRING(L"\\lst\\newer\\lost.bin");
    DIRECTORY_ENTRY_METADATA dirMeta = MakeMeta(0, TRUE);
    DIRECTORY_ENTRY_METADATA fileMeta = MakeMeta(5, FALSE);

    BlorgPathCacheInsertExists(&dir, &dirMeta, TicketNow());
    BlorgPathCacheInsertNotFound(&gained, TicketNow());
    BlorgPathCacheInsertExists(&lost, &fileMeta, TicketNow());

    ShimAdvanceInterruptTime(kSecond);
    Publish(L"\\lst\\newer", BuildSyntheticListing(1, 0), TicketNow(), TRUE);

    EXPECT_EQ(PathCacheExists, Lookup(L"\\lst\\newer\\file0.bin"));
    EXPECT_EQ(PathCacheNotFound, Lookup(L"\\lst\\newer\\lost.bin"));
    EXPECT_EQ(PathCacheExists, Lookup(L"\\lst\\newer")) << "a repeated dir would ask for the folder again";

    ShimAdvanceInterruptTime(4 * kSecond);

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\newer\\file0.bin"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\newer\\lost.bin")) << "an earlier answer outlived the listing that replaced it";
}

TEST_F(PathCacheListingTest, AListingAnswersWithTheServersSpelling)
{
    Publish(L"\\Lst\\Spelt", BuildSyntheticListingNamed(L"Clip.bin", L"Sub"), TicketNow(), TRUE);
    Publish(L"\\", BuildSyntheticListingNamed(L"Top.bin", L"Lst"), TicketNow(), TRUE);

    const std::wstring expected[] = { L"\\Lst\\Spelt\\Clip.bin", L"\\Lst\\Spelt\\Sub", L"\\Top.bin", L"\\Lst" };

    for (const std::wstring& name : expected)
    {
        std::wstring asked = name;

        for (wchar_t& c : asked)
        {
            c = towupper(c);
        }

        std::wstring apart(name.size() + 1, L'#');
        UNICODE_STRING path = Path(asked);

        ASSERT_EQ(PathCacheExists, BlorgPathCacheLookup(&path, nullptr, nullptr, &apart[0]));
        EXPECT_EQ(name + L"#", apart);

        ASSERT_EQ(PathCacheExists, BlorgPathCacheLookup(&path, nullptr, nullptr, path.Buffer));
        EXPECT_EQ(name, asked);
    }
}

TEST_F(PathCacheListingTest, CaseCollisionResolvesToTheFileAsTheListingScanDoes)
{
    Publish(L"\\lst\\case", BuildSyntheticListingNamed(L"Clip", L"clip"), TicketNow(), TRUE);

    DIRECTORY_ENTRY_METADATA out = {};
    ASSERT_EQ(PathCacheExists, Lookup(L"\\lst\\case\\CLIP", &out));
    EXPECT_FALSE(out.IsDirectory);
    EXPECT_EQ(2048u, out.Size);
}

TEST_F(PathCacheListingTest, InvalidatingAChildDropsTheParentsListing)
{
    Publish(L"\\lst\\parent", BuildSyntheticListing(1, 0), TicketNow(), TRUE);
    Publish(L"\\lst\\parent\\dir0", BuildSyntheticListing(1, 0), TicketNow(), TRUE);
    Publish(L"\\lst\\sibling", BuildSyntheticListing(1, 0), TicketNow(), TRUE);

    UNICODE_STRING child = RTL_CONSTANT_STRING(L"\\lst\\parent\\dir0");
    BlorgPathCacheInvalidate(&child);

    EXPECT_EQ(nullptr, LookupListing(L"\\lst\\parent"));
    EXPECT_EQ(nullptr, LookupListing(L"\\lst\\parent\\dir0"))
        << "a directory's own listing goes with it";

    PDIRECTORY_INFO sibling = LookupListing(L"\\lst\\sibling");
    EXPECT_NE(nullptr, sibling) << "an unrelated listing must survive";
    BlorgReleaseDirectoryInfo(sibling);
}

TEST_F(PathCacheListingTest, EveryListingOfADeepTreeStaysCached)
{
    std::vector<std::wstring> dirs = { L"\\prof\\r1\\tree" };

    for (int i = 0; i < 40; ++i)
    {
        wchar_t buf[64];
        swprintf_s(buf, L"\\prof\\r1\\tree\\d%02d", i);
        dirs.push_back(buf);

        for (int k = 0; k < 2; ++k)
        {
            swprintf_s(buf, L"\\prof\\r1\\tree\\d%02d\\s%d", i, k);
            dirs.push_back(buf);
        }
    }

    for (const auto& dir : dirs)
    {
        Publish(dir, BuildSyntheticListing(5, 0), TicketNow(), TRUE);
    }

    int missing = 0;

    for (const auto& dir : dirs)
    {
        PDIRECTORY_INFO listing = LookupListing(dir);
        missing += (listing == nullptr);
        BlorgReleaseDirectoryInfo(listing);
    }

    EXPECT_EQ(0, missing) << "of " << dirs.size() << " listings published back to back";
}

TEST_F(PathCacheListingTest, DeadListingsDoNotHoldTheByteBudget)
{
    int published = 0;

    for (; published < 200; ++published)
    {
        wchar_t buf[64];
        swprintf_s(buf, L"\\budget\\full\\d%03d", published);

        Publish(buf, BuildSyntheticListing(2000, 0, 250), TicketNow(), TRUE);

        PDIRECTORY_INFO listing = LookupListing(buf);
        const bool kept = (nullptr != listing);
        BlorgReleaseDirectoryInfo(listing);

        if (!kept)
        {
            break;
        }
    }

    ASSERT_LT(published, 200) << "the byte budget never filled";

    ShimAdvanceInterruptTime(60 * kSecond);

    Publish(L"\\budget\\after", BuildSyntheticListing(2000, 0, 250), TicketNow(), TRUE);

    PDIRECTORY_INFO listing = LookupListing(L"\\budget\\after");
    EXPECT_NE(nullptr, listing) << "a listing was refused room held only by expired listings";
    BlorgReleaseDirectoryInfo(listing);
}

TEST_F(PathCacheListingTest, SnapshotOutlivesItsCacheEntry)
{
    Publish(L"\\lst\\held", BuildSyntheticListing(3, 0), TicketNow(), TRUE);

    PDIRECTORY_INFO held = LookupListing(L"\\lst\\held");
    ASSERT_NE(nullptr, held);

    UNICODE_STRING dir = RTL_CONSTANT_STRING(L"\\lst\\held");
    BlorgPathCacheInvalidatePrefix(&dir);

    EXPECT_EQ(nullptr, LookupListing(L"\\lst\\held"));
    EXPECT_EQ(3u, held->FileCount);
    EXPECT_EQ(L"file0.bin", FirstFileName(held));

    BlorgReleaseDirectoryInfo(held);
}

TEST_F(PathCacheListingTest, AListingTheBudgetCannotHoldEvictsNothing)
{
    std::vector<std::wstring> kept;

    for (int i = 0; i < 1000; ++i)
    {
        wchar_t buf[64];
        swprintf_s(buf, L"\\budget\\small\\d%03d", i);
        Publish(buf, BuildSyntheticListing(1, 0), TicketNow(), TRUE);
    }

    for (int i = 0; i < 1000; ++i)
    {
        wchar_t buf[64];
        swprintf_s(buf, L"\\budget\\small\\d%03d", i);

        PDIRECTORY_INFO listing = LookupListing(buf);

        if (listing)
        {
            kept.push_back(buf);
        }

        BlorgReleaseDirectoryInfo(listing);
    }

    Publish(L"\\budget\\huge", BuildSyntheticListing(70000, 0, 250), TicketNow(), TRUE);

    PDIRECTORY_INFO huge = LookupListing(L"\\budget\\huge");
    EXPECT_EQ(nullptr, huge);
    BlorgReleaseDirectoryInfo(huge);

    int missing = 0;

    for (const auto& dir : kept)
    {
        PDIRECTORY_INFO listing = LookupListing(dir);
        missing += (nullptr == listing);
        BlorgReleaseDirectoryInfo(listing);
    }

    EXPECT_EQ(0, missing) << "of " << kept.size() << " listings kept before the large one";
}

class PathCacheSubtreeTest : public PathCacheListingTest
{
protected:
    static SIZE_T PublishDescendants(const std::wstring& Dir, PDIRECTORY_INFO Root, std::vector<DIRECTORY_DESCENDANT> Descendants, const PATH_CACHE_TICKET* Ticket)
    {
        UNICODE_STRING dir = Path(Dir);
        SIZE_T published = BlorgPathCachePublishDescendants(&dir, Root, Descendants.data(), Descendants.size(), Ticket);

        for (const auto& descendant : Descendants)
        {
            BlorgReleaseDirectoryInfo(descendant.Listing);
        }

        BlorgReleaseDirectoryInfo(Root);
        return published;
    }

    static constexpr SIZE_T kNotCached = ~C_CAST(SIZE_T, 0);

    static SIZE_T CachedFileCount(const std::wstring& Dir)
    {
        PDIRECTORY_INFO listing = LookupListing(Dir);
        SIZE_T files = listing ? listing->FileCount : kNotCached;
        BlorgReleaseDirectoryInfo(listing);
        return files;
    }
};

TEST_F(PathCacheSubtreeTest, DescendantsAreCachedUnderThePathsTheirParentsName)
{
    PDIRECTORY_INFO root = BuildSyntheticListing(1, 2);

    SIZE_T published = PublishDescendants(L"\\sub\\root", root, {
        { BuildSyntheticListing(2, 1), 0, 1 },
        { BuildSyntheticListing(3, 0), 1, 0 },
        { BuildSyntheticListing(4, 0), 0, 0 },
    }, TicketNow());

    EXPECT_EQ(3u, published);
    EXPECT_EQ(2u, CachedFileCount(L"\\sub\\root\\dir1"));
    EXPECT_EQ(3u, CachedFileCount(L"\\sub\\root\\dir1\\dir0"));
    EXPECT_EQ(4u, CachedFileCount(L"\\sub\\root\\dir0"));
    EXPECT_EQ(kNotCached, CachedFileCount(L"\\sub\\root")) << "the root listing is the caller's to publish";
}

TEST_F(PathCacheSubtreeTest, DescendantsOfTheVolumeRootTakeSingleSeparatorPaths)
{
    SIZE_T published = PublishDescendants(L"\\", BuildSyntheticListing(0, 1), {
        { BuildSyntheticListing(5, 0), 0, 0 },
    }, TicketNow());

    EXPECT_EQ(1u, published);
    EXPECT_EQ(5u, CachedFileCount(L"\\dir0"));
}

TEST_F(PathCacheSubtreeTest, AnInvalidationThatOvertookTheAnswerRefusesEveryDescendant)
{
    PATH_CACHE_TICKET ticket;
    BlorgPathCacheTakeTicket(&ticket);

    UNICODE_STRING changed = RTL_CONSTANT_STRING(L"\\sub\\raced\\dir0\\file0.bin");
    BlorgPathCacheInvalidate(&changed);

    SIZE_T published = PublishDescendants(L"\\sub\\raced", BuildSyntheticListing(0, 1), {
        { BuildSyntheticListing(1, 0), 0, 0 },
    }, &ticket);

    EXPECT_EQ(0u, published);
    EXPECT_EQ(kNotCached, CachedFileCount(L"\\sub\\raced\\dir0"));
}

TEST_F(PathCacheListingTest, NoStoreResultsAreNeverCached)
{
    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\lst\\nostore\\file0.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(1, FALSE);
    meta.NoStore = TRUE;

    BlorgPathCacheInsertExists(&file, &meta, TicketNow());
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\nostore\\file0.bin"));

    PDIRECTORY_INFO listing = BuildSyntheticListing(1, 0);
    ASSERT_NE(nullptr, listing);
    listing->NoStore = TRUE;

    Publish(L"\\lst\\nostore", listing, TicketNow(), FALSE);
    EXPECT_EQ(nullptr, LookupListing(L"\\lst\\nostore"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\lst\\nostore\\file0.bin"))
        << "a refused listing must not answer for its children either";
}

class PathCacheFeedTest : public PathCacheListingTest
{
protected:
    void TearDown() override
    {
        BlorgPathCacheFollowFeed(FALSE);
    }
};

TEST_F(PathCacheFeedTest, LiveFeedKeepsEntriesPastTheShortTtl)
{
    BlorgPathCacheFollowFeed(TRUE);

    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\feed\\file.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(5, FALSE);
    BlorgPathCacheInsertExists(&file, &meta, TicketNow());
    Publish(L"\\feed\\long", BuildSyntheticListing(1, 0), TicketNow(), TRUE);

    ShimAdvanceInterruptTime(60 * kSecond);

    EXPECT_EQ(PathCacheExists, Lookup(L"\\feed\\file.bin"));

    BOOLEAN stale = TRUE;
    PDIRECTORY_INFO listing = LookupListing(L"\\feed\\long", &stale);
    ASSERT_NE(nullptr, listing);
    EXPECT_FALSE(stale) << "a minute is well inside the feed's lifetime";
    BlorgReleaseDirectoryInfo(listing);
}

TEST_F(PathCacheFeedTest, LiveFeedLifetimeIsStillBounded)
{
    BlorgPathCacheFollowFeed(TRUE);

    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\feed\\bounded\\file.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(5, FALSE);
    BlorgPathCacheInsertExists(&file, &meta, TicketNow());

    ShimAdvanceInterruptTime(6 * 60 * kSecond);

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\feed\\bounded\\file.bin"));
}

TEST_F(PathCacheFeedTest, LiveFeedKeepsANotFoundOnlyForTheShortTtl)
{
    BlorgPathCacheFollowFeed(TRUE);

    UNICODE_STRING missing = RTL_CONSTANT_STRING(L"\\feed\\link\\missing.bin");
    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\feed\\link\\file.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(5, FALSE);
    BlorgPathCacheInsertNotFound(&missing, TicketNow());
    BlorgPathCacheInsertExists(&file, &meta, TicketNow());

    ShimAdvanceInterruptTime(5 * kSecond);

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\feed\\link\\missing.bin"));
    EXPECT_EQ(PathCacheExists, Lookup(L"\\feed\\link\\file.bin"));
}

TEST_F(PathCacheFeedTest, FeedGoingDownShortensEntriesAlreadyHeld)
{
    BlorgPathCacheFollowFeed(TRUE);

    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\feed\\down\\file0.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(5, FALSE);
    BlorgPathCacheInsertExists(&file, &meta, TicketNow());
    Publish(L"\\feed\\down", BuildSyntheticListing(1, 0), TicketNow(), TRUE);

    ShimAdvanceInterruptTime(10 * kSecond);
    ASSERT_EQ(PathCacheExists, Lookup(L"\\feed\\down\\file0.bin"));

    BlorgPathCacheFollowFeed(FALSE);

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\feed\\down\\file0.bin"));

    BOOLEAN stale = FALSE;
    PDIRECTORY_INFO listing = LookupListing(L"\\feed\\down", &stale);
    ASSERT_NE(nullptr, listing) << "ten seconds is still inside the stale grace";
    EXPECT_TRUE(stale);
    BlorgReleaseDirectoryInfo(listing);
}

TEST_F(PathCacheFeedTest, GoingLiveDropsWhatWasReadBeforeIt)
{
    UNICODE_STRING file = RTL_CONSTANT_STRING(L"\\feed\\before\\file.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(5, FALSE);
    BlorgPathCacheInsertExists(&file, &meta, TicketNow());
    Publish(L"\\feed\\before", BuildSyntheticListing(1, 0), TicketNow(), TRUE);

    PATH_CACHE_TICKET ticket;
    BlorgPathCacheTakeTicket(&ticket);

    BlorgPathCacheFollowFeed(TRUE);

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\feed\\before\\file.bin"));
    EXPECT_EQ(nullptr, LookupListing(L"\\feed\\before"));

    UNICODE_STRING late = RTL_CONSTANT_STRING(L"\\feed\\before\\late.bin");
    BlorgPathCacheInsertExists(&late, &meta, &ticket);
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\feed\\before\\late.bin"))
        << "a read ticketed before the feed came up was cached under it";
}

TEST_F(PathCacheFeedTest, AListingKeepsEntriesBelowItsChildren)
{
    BlorgPathCacheFollowFeed(TRUE);

    UNICODE_STRING grandchild = RTL_CONSTANT_STRING(L"\\feed\\keep\\dir0\\inner.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(5, FALSE);
    BlorgPathCacheInsertExists(&grandchild, &meta, TicketNow());

    Publish(L"\\feed\\keep", BuildSyntheticListing(1, 1), TicketNow(), TRUE);

    EXPECT_EQ(PathCacheExists, Lookup(L"\\feed\\keep\\dir0\\inner.bin"));
}

TEST_F(PathCacheFeedTest, TicketStaysCurrentUntilAnInvalidationOrTheLifetime)
{
    PATH_CACHE_TICKET never = {};
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&never));

    PATH_CACHE_TICKET ticket;
    BlorgPathCacheTakeTicket(&ticket);
    EXPECT_TRUE(BlorgPathCacheTicketCurrent(&ticket));

    UNICODE_STRING elsewhere = RTL_CONSTANT_STRING(L"\\feed\\ticket\\other.bin");
    BlorgPathCacheInvalidate(&elsewhere);
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&ticket))
        << "the stamp cannot tell which path changed, so any change must fail it";

    BlorgPathCacheTakeTicket(&ticket);
    ShimAdvanceInterruptTime(5 * kSecond);
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&ticket)) << "past the short TTL with the feed down";

    BlorgPathCacheFollowFeed(TRUE);
    BlorgPathCacheTakeTicket(&ticket);
    ShimAdvanceInterruptTime(60 * kSecond);
    EXPECT_TRUE(BlorgPathCacheTicketCurrent(&ticket)) << "the feed's lifetime applies while it is live";

    BlorgPathCacheFollowFeed(FALSE);
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&ticket)) << "the feed going down shortens a held stamp at once";
}

TEST_F(PathCacheFeedTest, ALookupHandsBackTheTicketItsEntryWasReadUnder)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\feed\\dated\\resident.bin");
    DIRECTORY_ENTRY_METADATA meta = MakeMeta(4096, FALSE);

    PATH_CACHE_TICKET read;
    BlorgPathCacheTakeTicket(&read);
    BlorgPathCacheInsertExists(&path, &meta, &read);

    UNICODE_STRING elsewhere = RTL_CONSTANT_STRING(L"\\feed\\dated\\other.bin");
    BlorgPathCacheInvalidate(&elsewhere);

    PATH_CACHE_TICKET ticket;
    BlorgPathCacheTakeTicket(&ticket);
    ASSERT_EQ(PathCacheExists, BlorgPathCacheLookup(&path, &meta, &ticket, nullptr));

    EXPECT_EQ(read.Sequence, ticket.Sequence);
    EXPECT_EQ(read.IssueTime, ticket.IssueTime);
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&ticket))
        << "a stamp from an entry read before an invalidation passed for current";
}

}
