#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "Scheduler.h"
}

#include "ListingBuilder.h"
#include "SchedProof.h"

namespace
{

struct PathCacheProof
{
    UNICODE_STRING Inserted;
    wchar_t InsertedBuffer[32];

    UNICODE_STRING Invalidated;
    wchar_t InvalidatedBuffer[32];

    DIRECTORY_ENTRY_METADATA Meta;

    volatile long InsertRan;
    volatile long InvalidateRan;
    volatile long LookupRan;
};

void InsertThread(void* Parameter)
{
    PathCacheProof* proof = (PathCacheProof*)Parameter;

    BlorgPathCacheInsertExists(&proof->Inserted, &proof->Meta, TicketNow());

    InterlockedIncrement(&proof->InsertRan);
}

void InvalidateThread(void* Parameter)
{
    PathCacheProof* proof = (PathCacheProof*)Parameter;

    BlorgPathCacheInvalidate(&proof->Invalidated);

    InterlockedIncrement(&proof->InvalidateRan);
}

void LookupThread(void* Parameter)
{
    PathCacheProof* proof = (PathCacheProof*)Parameter;

    DIRECTORY_ENTRY_METADATA out = {};
    BlorgPathCacheLookup(&proof->Inserted, &out, nullptr, nullptr);

    InterlockedIncrement(&proof->LookupRan);
}

void PathCacheProofSetup(void* Parameter)
{
    PathCacheProof* proof = (PathCacheProof*)Parameter;

    ShimReset();
    BlorgPathCacheInit();

    proof->InsertRan = 0;
    proof->InvalidateRan = 0;
    proof->LookupRan = 0;

    wcscpy_s(proof->InsertedBuffer, L"\\media\\shard-a\\reel.mkv");
    proof->Inserted.Buffer = proof->InsertedBuffer;
    proof->Inserted.Length = (USHORT)(wcslen(proof->InsertedBuffer) * sizeof(wchar_t));
    proof->Inserted.MaximumLength = proof->Inserted.Length;

    wcscpy_s(proof->InvalidatedBuffer, L"\\media\\shard-b\\other-reel.mkv");
    proof->Invalidated.Buffer = proof->InvalidatedBuffer;
    proof->Invalidated.Length = (USHORT)(wcslen(proof->InvalidatedBuffer) * sizeof(wchar_t));
    proof->Invalidated.MaximumLength = proof->Invalidated.Length;

    proof->Meta = {};
    proof->Meta.Size = 4096;

    BlorgPathCacheInsertExists(&proof->Invalidated, &proof->Meta, TicketNow());

    KmSchedSpawn(InsertThread, proof);
    KmSchedSpawn(InvalidateThread, proof);
    KmSchedSpawn(LookupThread, proof);
}

void PathCacheProofTeardown(void* Parameter)
{
    (void)Parameter;

    BlorgPathCacheCleanup();
}

KM_SCHED_RESULT ExploreAtomic(KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context)
{
    KmSchedSetAtomicYields(1);
    KmSchedSetWeakMemory(1);
    KmSchedSetReduction(1);

    KM_SCHED_RESULT result = KmExploreInterleavings(Setup, Teardown, Context, 100000);

    KmSchedSetReduction(0);
    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);

    return result;
}

class PathCacheSchedTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("PathCacheSchedTest teardown");
    }
};

TEST_F(PathCacheSchedTest, NoInterleavingOfCrossShardOpsCorruptsState)
{
    static PathCacheProof proof;

    proof = {};

    KM_SCHED_RESULT result =
        ExploreAtomic(PathCacheProofSetup, PathCacheProofTeardown, &proof);

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 100000)
        << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_GT(proof.InsertRan, 0) << "no schedule ever ran the insert";
    EXPECT_GT(proof.InvalidateRan, 0) << "no schedule ever ran the invalidate";
    EXPECT_GT(proof.LookupRan, 0) << "no schedule ever ran the lookup";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

struct TicketProof
{
    UNICODE_STRING Dir;
    wchar_t DirBuffer[32];

    UNICODE_STRING Child;
    wchar_t ChildBuffer[48];

    DIRECTORY_ENTRY_METADATA Meta;
    PDIRECTORY_INFO Listing;
    PATH_CACHE_TICKET Ticket;

    BOOLEAN WholeDirectory;

    volatile long ReaderRan;
    volatile long InvalidateRan;
    long Violations;
};

void TicketReaderThread(void* Parameter)
{
    TicketProof* proof = (TicketProof*)Parameter;

    BlorgPathCacheTakeTicket(&proof->Ticket);
    BlorgPathCacheInsertExists(&proof->Child, &proof->Meta, &proof->Ticket);
    BlorgPathCachePublishListing(&proof->Dir, proof->Listing, &proof->Ticket);
    BlorgReleaseDirectoryInfo(proof->Listing);

    InterlockedIncrement(&proof->ReaderRan);
}

void TicketInvalidateThread(void* Parameter)
{
    TicketProof* proof = (TicketProof*)Parameter;

    if (proof->WholeDirectory)
    {
        BlorgPathCacheInvalidatePrefix(&proof->Dir);
    }
    else
    {
        BlorgPathCacheInvalidate(&proof->Child);
    }

    InterlockedIncrement(&proof->InvalidateRan);
}

void TicketProofSetup(void* Parameter)
{
    TicketProof* proof = (TicketProof*)Parameter;

    ShimReset();
    BlorgPathCacheInit();

    wcscpy_s(proof->DirBuffer, L"\\media\\tickets");
    proof->Dir.Buffer = proof->DirBuffer;
    proof->Dir.Length = (USHORT)(wcslen(proof->DirBuffer) * sizeof(wchar_t));
    proof->Dir.MaximumLength = proof->Dir.Length;

    wcscpy_s(proof->ChildBuffer, L"\\media\\tickets\\file0.bin");
    proof->Child.Buffer = proof->ChildBuffer;
    proof->Child.Length = (USHORT)(wcslen(proof->ChildBuffer) * sizeof(wchar_t));
    proof->Child.MaximumLength = proof->Child.Length;

    proof->Meta = {};
    proof->Meta.Size = 1000;
    proof->Listing = BuildSyntheticListing(1, 0);

    KmSchedSpawn(TicketReaderThread, proof);
    KmSchedSpawn(TicketInvalidateThread, proof);
}

void TicketProofTeardown(void* Parameter)
{
    TicketProof* proof = (TicketProof*)Parameter;

    PATH_CACHE_TICKET current;
    BlorgPathCacheTakeTicket(&current);

    const bool readerCurrent = (proof->Ticket.Sequence == current.Sequence);

    BOOLEAN stale, owed;
    PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&proof->Dir, &stale, &owed);

    if (listing && !readerCurrent)
    {
        proof->Violations++;
    }

    BlorgReleaseDirectoryInfo(listing);

    if ((PathCacheMiss != BlorgPathCacheLookup(&proof->Child, nullptr, nullptr, nullptr)) && !readerCurrent)
    {
        proof->Violations++;
    }

    BlorgPathCacheCleanup();
}

static void ExpectNoOvertakenResultKept(BOOLEAN WholeDirectory)
{
    static TicketProof proof;

    proof = {};
    proof.WholeDirectory = WholeDirectory;

    KM_SCHED_RESULT result =
        ExploreAtomic(TicketProofSetup, TicketProofTeardown, &proof);

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ(0, result.Truncated);
    EXPECT_LT(result.Schedules, 100000) << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_EQ(0, proof.Violations)
        << "a result read before an invalidation was still cached after it";
    EXPECT_GT(proof.ReaderRan, 0);
    EXPECT_GT(proof.InvalidateRan, 0);

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

TEST_F(PathCacheSchedTest, NoInterleavingKeepsAResultReadBeforeAnInvalidation)
{
    ExpectNoOvertakenResultKept(FALSE);
}

TEST_F(PathCacheSchedTest, NoInterleavingKeepsAResultReadBeforeAPrefixInvalidation)
{
    ExpectNoOvertakenResultKept(TRUE);
}

struct RefreshClaimProof
{
    UNICODE_STRING Dir;
    wchar_t DirBuffer[32];

    volatile long Owed;
    volatile long LookupsRan;
    long Violations;
};

void RefreshClaimThread(void* Parameter)
{
    RefreshClaimProof* proof = (RefreshClaimProof*)Parameter;

    BOOLEAN stale = FALSE;
    BOOLEAN owed = FALSE;
    PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&proof->Dir, &stale, &owed);

    if (owed)
    {
        InterlockedIncrement(&proof->Owed);
    }

    BlorgReleaseDirectoryInfo(listing);

    InterlockedIncrement(&proof->LookupsRan);
}

void RefreshClaimSetup(void* Parameter)
{
    RefreshClaimProof* proof = (RefreshClaimProof*)Parameter;

    ShimReset();
    BlorgPathCacheInit();

    proof->Owed = 0;

    wcscpy_s(proof->DirBuffer, L"\\media\\stale");
    proof->Dir.Buffer = proof->DirBuffer;
    proof->Dir.Length = (USHORT)(wcslen(proof->DirBuffer) * sizeof(wchar_t));
    proof->Dir.MaximumLength = proof->Dir.Length;

    PDIRECTORY_INFO listing = BuildSyntheticListing(1, 0);
    BlorgPathCachePublishListing(&proof->Dir, listing, TicketNow());
    BlorgReleaseDirectoryInfo(listing);

    ShimAdvanceInterruptTime(5ULL * 10ULL * 1000ULL * 1000ULL);

    KmSchedSpawn(RefreshClaimThread, proof);
    KmSchedSpawn(RefreshClaimThread, proof);
}

void RefreshClaimTeardown(void* Parameter)
{
    RefreshClaimProof* proof = (RefreshClaimProof*)Parameter;

    if (1 != proof->Owed)
    {
        proof->Violations++;
    }

    BlorgPathCacheCleanup();
}

TEST_F(PathCacheSchedTest, ConcurrentStaleLookupsOweExactlyOneRefresh)
{
    static RefreshClaimProof proof;

    proof = {};

    KM_SCHED_RESULT result =
        ExploreAtomic(RefreshClaimSetup, RefreshClaimTeardown, &proof);

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ(0, result.Truncated);
    EXPECT_LT(result.Schedules, 100000) << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_EQ(0, proof.Violations) << "a stale listing's refresh was owed zero or two times";
    EXPECT_GT(proof.LookupsRan, 0);

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

struct StampProof
{
    UNICODE_STRING Path;
    wchar_t PathBuffer[48];

    bool FromListing;
    PATH_CACHE_TICKET Ticket;
    BOOLEAN Hit;

    volatile long LookupRan;
    volatile long InvalidateRan;
    volatile long Hits;
    long Violations;
};

void StampLookupThread(void* Parameter)
{
    StampProof* proof = (StampProof*)Parameter;

    DIRECTORY_ENTRY_METADATA meta = {};
    BlorgPathCacheTakeTicket(&proof->Ticket);
    proof->Hit = (PathCacheExists == BlorgPathCacheLookup(&proof->Path, &meta, &proof->Ticket, nullptr));

    if (proof->Hit)
    {
        InterlockedIncrement(&proof->Hits);
    }

    InterlockedIncrement(&proof->LookupRan);
}

void StampInvalidateThread(void* Parameter)
{
    StampProof* proof = (StampProof*)Parameter;

    BlorgPathCacheInvalidate(&proof->Path);

    InterlockedIncrement(&proof->InvalidateRan);
}

void StampSetup(void* Parameter)
{
    StampProof* proof = (StampProof*)Parameter;

    ShimReset();
    BlorgPathCacheInit();

    proof->Hit = FALSE;

    wcscpy_s(proof->PathBuffer, L"\\media\\stamp\\resident.bin");
    proof->Path.Buffer = proof->PathBuffer;
    proof->Path.Length = (USHORT)(wcslen(proof->PathBuffer) * sizeof(wchar_t));
    proof->Path.MaximumLength = proof->Path.Length;

    PATH_CACHE_TICKET read;
    BlorgPathCacheTakeTicket(&read);

    if (proof->FromListing)
    {
        UNICODE_STRING dir;
        BlorgSplitPath(&proof->Path, &dir, nullptr);

        PDIRECTORY_INFO listing = BuildListing({ L"resident.bin" }, {});
        BlorgPathCachePublishListing(&dir, listing, &read);
        BlorgReleaseDirectoryInfo(listing);
    }
    else
    {
        DIRECTORY_ENTRY_METADATA meta = {};
        meta.Size = 4096;
        BlorgPathCacheInsertExists(&proof->Path, &meta, &read);
    }

    KmSchedSpawn(StampLookupThread, proof);
    KmSchedSpawn(StampInvalidateThread, proof);
}

void StampTeardown(void* Parameter)
{
    StampProof* proof = (StampProof*)Parameter;

    if (proof->Hit && BlorgPathCacheTicketCurrent(&proof->Ticket))
    {
        proof->Violations++;
    }

    BlorgPathCacheCleanup();
}

static void ExpectNoOvertakenStampCurrent(bool FromListing)
{
    static StampProof proof;

    proof = {};
    proof.FromListing = FromListing;

    KM_SCHED_RESULT result =
        ExploreAtomic(StampSetup, StampTeardown, &proof);

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ(0, result.Truncated);
    EXPECT_LT(result.Schedules, 100000) << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_EQ(0, proof.Violations)
        << "a stamp from an entry the invalidation had not yet swept was current after it";
    EXPECT_GT(proof.Hits, 0) << "no schedule found the entry before the sweep";
    EXPECT_GT(proof.LookupRan, 0);
    EXPECT_GT(proof.InvalidateRan, 0);

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

TEST_F(PathCacheSchedTest, NoInterleavingStampsAnFcbCurrentWithWhatAnInvalidationOvertook)
{
    ExpectNoOvertakenStampCurrent(false);
}

TEST_F(PathCacheSchedTest, NoInterleavingStampsAnFcbCurrentWithAListingAnInvalidationOvertook)
{
    ExpectNoOvertakenStampCurrent(true);
}

struct RelistProof
{
    UNICODE_STRING Dir;
    UNICODE_STRING Path;

    PDIRECTORY_INFO Listing;

    long Wrong;
    long SawBefore;
    long SawAfter;
};

const ULONG64 kAskedSize = 1;
const ULONG64 kRelistedSize = 2048;

void RelistOpenThread(void* Parameter)
{
    RelistProof* proof = (RelistProof*)Parameter;

    KeEnterCriticalRegion();

    for (ULONG64 last = 0, i = 0; i < 2; ++i)
    {
        DIRECTORY_ENTRY_METADATA meta = {};

        proof->Wrong += (PathCacheExists != BlorgPathCacheLookup(&proof->Path, &meta, nullptr, nullptr));
        proof->Wrong += (kAskedSize == meta.Size || meta.Size < last);
        proof->SawBefore += (1000 == meta.Size);
        proof->SawAfter += (kRelistedSize == meta.Size);
        last = meta.Size;
    }

    KeLeaveCriticalRegion();
}

void RelistPublishThread(void* Parameter)
{
    RelistProof* proof = (RelistProof*)Parameter;

    KeEnterCriticalRegion();
    BlorgPathCachePublishListing(&proof->Dir, proof->Listing, TicketNow());
    BlorgReleaseDirectoryInfo(proof->Listing);
    KeLeaveCriticalRegion();
}

void RelistSetup(void* Parameter)
{
    RelistProof* proof = (RelistProof*)Parameter;

    ShimReset();
    BlorgPathCacheInit();

    proof->Dir = RTL_CONSTANT_STRING(L"\\media\\relist");
    proof->Path = RTL_CONSTANT_STRING(L"\\media\\relist\\file0.bin");

    DIRECTORY_ENTRY_METADATA asked = {};
    asked.Size = kAskedSize;
    BlorgPathCacheInsertExists(&proof->Path, &asked, TicketNow());

    PDIRECTORY_INFO first = BuildSyntheticListing(1, 0);
    BlorgPathCachePublishListing(&proof->Dir, first, TicketNow());
    BlorgReleaseDirectoryInfo(first);

    proof->Listing = BuildSyntheticListingNamed(L"file0.bin", L"dir0");

    KmSchedSpawn(RelistOpenThread, proof);
    KmSchedSpawn(RelistPublishThread, proof);
}

TEST_F(PathCacheSchedTest, NoInterleavingOfANewListingLetsAnEarlierAnswerThrough)
{
    static RelistProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(RelistSetup, PathCacheProofTeardown, &proof));

    EXPECT_EQ(0, proof.Wrong);
    EXPECT_GT(proof.SawBefore, 0) << "no schedule asked before the new listing";
    EXPECT_GT(proof.SawAfter, 0) << "nor after it";
}

struct FeedStampProof
{
    PATH_CACHE_TICKET Ticket;

    long Trusted;
    long JudgedDown;
    long JudgedLive;
};

void FeedStampJudgeThread(void* Parameter)
{
    FeedStampProof* proof = (FeedStampProof*)Parameter;

    const bool liveBefore = 0 != ReadNoFence(&global.ChangeFeedLive);

    proof->Trusted += BlorgPathCacheTicketCurrent(&proof->Ticket);

    const bool liveAfter = 0 != ReadNoFence(&global.ChangeFeedLive);

    proof->JudgedDown += !liveAfter;
    proof->JudgedLive += liveBefore;
}

void FeedStampLiveThread(void* Parameter)
{
    (void)Parameter;

    KeEnterCriticalRegion();
    BlorgPathCacheFollowFeed(TRUE);
    KeLeaveCriticalRegion();
}

void FeedStampSetup(void* Parameter)
{
    FeedStampProof* proof = (FeedStampProof*)Parameter;

    ShimReset();
    BlorgPathCacheInit();
    BlorgPathCacheFollowFeed(FALSE);
    BlorgPathCacheTakeTicket(&proof->Ticket);
    ShimAdvanceInterruptTime(5ULL * 10 * 1000 * 1000);

    KmSchedSpawn(FeedStampJudgeThread, proof);
    KmSchedSpawn(FeedStampLiveThread, proof);
}

void FeedStampTeardown(void* Parameter)
{
    (void)Parameter;

    BlorgPathCacheFollowFeed(FALSE);
    BlorgPathCacheCleanup();
}

TEST_F(PathCacheSchedTest, NoInterleavingTrustsAStampFromBeforeTheFeedForItsLongLifetime)
{
    static FeedStampProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(FeedStampSetup, FeedStampTeardown, &proof));

    EXPECT_EQ(0, proof.Trusted) << "a stamp past its lifetime was trusted as the feed went live";
    EXPECT_GT(proof.JudgedDown, 0) << "no schedule judged it before the feed went live";
    EXPECT_GT(proof.JudgedLive, 0) << "nor after";
}

struct ListingBudgetProof
{
    UNICODE_STRING First;
    wchar_t FirstBuffer[32];

    UNICODE_STRING Second;
    wchar_t SecondBuffer[32];

    PDIRECTORY_INFO Listing;

    volatile long PublishesRan;
    long BothKept;
};

void ListingBudgetFirstThread(void* Parameter)
{
    ListingBudgetProof* proof = (ListingBudgetProof*)Parameter;

    BlorgPathCachePublishListing(&proof->First, proof->Listing, TicketNow());

    InterlockedIncrement(&proof->PublishesRan);
}

void ListingBudgetSecondThread(void* Parameter)
{
    ListingBudgetProof* proof = (ListingBudgetProof*)Parameter;

    BlorgPathCachePublishListing(&proof->Second, proof->Listing, TicketNow());

    InterlockedIncrement(&proof->PublishesRan);
}

void ListingBudgetSetup(void* Parameter)
{
    ListingBudgetProof* proof = (ListingBudgetProof*)Parameter;

    ShimReset();
    BlorgPathCacheInit();

    proof->Listing = BuildSyntheticListing(1, 0);
    proof->Listing->Bytes = 20 * 1024 * 1024;

    KmSchedSpawn(ListingBudgetFirstThread, proof);
    KmSchedSpawn(ListingBudgetSecondThread, proof);
}

void ListingBudgetTeardown(void* Parameter)
{
    ListingBudgetProof* proof = (ListingBudgetProof*)Parameter;

    BOOLEAN stale, owed;
    PDIRECTORY_INFO first = BlorgPathCacheLookupListing(&proof->First, &stale, &owed);
    PDIRECTORY_INFO second = BlorgPathCacheLookupListing(&proof->Second, &stale, &owed);

    if (first && second)
    {
        proof->BothKept++;
    }

    BlorgReleaseDirectoryInfo(first);
    BlorgReleaseDirectoryInfo(second);
    BlorgReleaseDirectoryInfo(proof->Listing);

    BlorgPathCacheCleanup();
}

TEST_F(PathCacheSchedTest, NoInterleavingOfPublishesInTwoBucketsOverrunsTheListingBudget)
{
    static ListingBudgetProof proof;

    proof = {};

    wcscpy_s(proof.FirstBuffer, L"\\budget\\first");
    proof.First.Buffer = proof.FirstBuffer;
    proof.First.Length = (USHORT)(wcslen(proof.FirstBuffer) * sizeof(wchar_t));
    proof.First.MaximumLength = proof.First.Length;

    wcscpy_s(proof.SecondBuffer, L"\\budget\\second");
    proof.Second.Buffer = proof.SecondBuffer;
    proof.Second.Length = (USHORT)(wcslen(proof.SecondBuffer) * sizeof(wchar_t));
    proof.Second.MaximumLength = proof.Second.Length;

    KM_SCHED_RESULT result =
        ExploreAtomic(ListingBudgetSetup, ListingBudgetTeardown, &proof);

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";
    EXPECT_EQ(0, result.Truncated);
    EXPECT_LT(result.Schedules, 100000) << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_EQ(0, proof.BothKept) << "two listings over the budget together were both kept";
    EXPECT_GT(proof.PublishesRan, 0);

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

}
