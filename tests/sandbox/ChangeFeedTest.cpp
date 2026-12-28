#include <gtest/gtest.h>

#include <cstring>
#include <cwchar>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include "SandboxSocket.h"
}

#include "ListingBuilder.h"

namespace
{

class ChangeFeedTest : public ::testing::Test
{
protected:
    static constexpr ULONG64 kEpoch = 7;
    static constexpr ULONG64 kSecond = 10ULL * 1000ULL * 1000ULL;

    void SetUp() override
    {
        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);

        SavedSwitch = global.ChangeFeed;
        global.ChangeFeed = TRUE;

        BlorgChangeFeedStart(Volume);
        BlorgPathCacheInvalidateAll();
        ShimNotifyReportsReset();
    }

    void TearDown() override
    {
        BlorgChangeFeedStop();
        global.ChangeFeed = SavedSwitch;

        ShimNotifyReportsReset();
        StructsModelDestroyVolume(Volume);
    }

    static PCHANGE_BATCH MakeBatch(ULONG64 Epoch, ULONG64 Generation, BOOLEAN Reset,
        const std::vector<std::pair<std::wstring, CHANGE_KIND>>& Changes = {})
    {
        SIZE_T pathBytes = 0;

        for (const auto& change : Changes)
        {
            pathBytes += change.first.size() * sizeof(WCHAR);
        }

        SIZE_T size = sizeof(CHANGE_BATCH) + Changes.size() * sizeof(CHANGE_ENTRY) + pathBytes;
        PCHANGE_BATCH batch = C_CAST(PCHANGE_BATCH, ExAllocatePoolZero(PagedPool, size, 'TCRT'));

        if (!batch)
        {
            return nullptr;
        }

        batch->Epoch = Epoch;
        batch->Generation = Generation;
        batch->Reset = Reset;
        batch->Count = Changes.size();
        batch->Entries = C_CAST(PCHANGE_ENTRY, batch + 1);

        PWCHAR text = C_CAST(PWCHAR, batch->Entries + Changes.size());

        for (SIZE_T i = 0; i < Changes.size(); ++i)
        {
            const std::wstring& path = Changes[i].first;
            USHORT bytes = C_CAST(USHORT, path.size() * sizeof(WCHAR));

            memcpy(text, path.data(), bytes);
            batch->Entries[i].Path.Buffer = text;
            batch->Entries[i].Path.Length = bytes;
            batch->Entries[i].Path.MaximumLength = bytes;
            batch->Entries[i].Kind = Changes[i].second;
            text += path.size();
        }

        return batch;
    }

    static void GoLive(ULONG64 Generation = 1)
    {
        BlorgChangeFeedReceive(STATUS_SUCCESS, MakeBatch(kEpoch, Generation, TRUE));
        ASSERT_EQ(1, global.ChangeFeedLive);
    }

    static void Apply(ULONG64 Generation, const std::vector<std::pair<std::wstring, CHANGE_KIND>>& Changes)
    {
        BlorgChangeFeedReceive(STATUS_SUCCESS, MakeBatch(kEpoch, Generation, FALSE, Changes));
    }

    static UNICODE_STRING Path(const std::wstring& Text)
    {
        UNICODE_STRING path;
        path.Buffer = const_cast<PWSTR>(Text.c_str());
        path.Length = C_CAST(USHORT, Text.size() * sizeof(wchar_t));
        path.MaximumLength = path.Length;
        return path;
    }

    static void Exists(const std::wstring& Text)
    {
        UNICODE_STRING path = Path(Text);
        DIRECTORY_ENTRY_METADATA meta = {};
        meta.Size = 1;
        BlorgPathCacheInsertExists(&path, &meta, TicketNow());
    }

    static void NotFound(const std::wstring& Text)
    {
        UNICODE_STRING path = Path(Text);
        BlorgPathCacheInsertNotFound(&path, TicketNow());
    }

    static PATH_CACHE_RESULT Lookup(const std::wstring& Text)
    {
        UNICODE_STRING path = Path(Text);
        return BlorgPathCacheLookup(&path, nullptr, nullptr, nullptr);
    }

    static void PublishListing(const std::wstring& Dir)
    {
        UNICODE_STRING dir = Path(Dir);
        PDIRECTORY_INFO listing = BuildSyntheticListing(1, 0);
        ASSERT_NE(nullptr, listing);
        EXPECT_TRUE(BlorgPathCachePublishListing(&dir, listing, TicketNow()));
        BlorgReleaseDirectoryInfo(listing);
    }

    static bool HasListing(const std::wstring& Dir)
    {
        UNICODE_STRING dir = Path(Dir);
        PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&dir, TRUE, nullptr, nullptr, nullptr, nullptr);
        BlorgReleaseDirectoryInfo(listing);
        return nullptr != listing;
    }

    static std::wstring ReportedPath(const SHIM_NOTIFY_REPORT* Report)
    {
        return std::wstring(Report->Path, Report->PathLength / sizeof(WCHAR));
    }

    PDEVICE_OBJECT Volume = nullptr;
    BOOLEAN SavedSwitch = FALSE;
};

TEST_F(ChangeFeedTest, TheFollowerIsStartedWithAKernelHandle)
{
    EXPECT_NE(0u, ShimSystemThreadAttributes & OBJ_KERNEL_HANDLE);
}

TEST_F(ChangeFeedTest, FirstResetBringsTheFeedLiveFromAnEmptyCache)
{
    Exists(L"\\cf\\reset\\before.bin");
    ASSERT_EQ(0, global.ChangeFeedLive);

    GoLive();

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\reset\\before.bin"));

    Exists(L"\\cf\\reset\\after.bin");
    ShimAdvanceInterruptTime(60 * kSecond);
    EXPECT_EQ(PathCacheExists, Lookup(L"\\cf\\reset\\after.bin"))
        << "an entry read after the feed came up is trusted past the short TTL";
}

TEST_F(ChangeFeedTest, ModifiedDropsThePathAndItsParentListingOnly)
{
    GoLive();

    Exists(L"\\cf\\mod\\changed.bin");
    Exists(L"\\cf\\mod\\sibling.bin");
    PublishListing(L"\\cf\\mod");

    Apply(2, { { L"\\cf\\mod\\changed.bin", ChangeModified } });

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\mod\\changed.bin"));
    EXPECT_FALSE(HasListing(L"\\cf\\mod"));
    EXPECT_EQ(PathCacheExists, Lookup(L"\\cf\\mod\\sibling.bin"));
    EXPECT_EQ(1, global.ChangeFeedLive);
}

TEST_F(ChangeFeedTest, CreatedDropsCachedNotFoundsBeneathIt)
{
    GoLive();

    NotFound(L"\\cf\\new");
    NotFound(L"\\cf\\new\\inside.bin");
    PublishListing(L"\\cf");

    Apply(2, { { L"\\cf\\new", ChangeCreated } });

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\new"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\new\\inside.bin"));
    EXPECT_FALSE(HasListing(L"\\cf")) << "the parent listing now lacks the new entry";
}

TEST_F(ChangeFeedTest, RemovedDirectoryTakesItsSubtree)
{
    GoLive();

    Exists(L"\\cf\\gone");
    Exists(L"\\cf\\gone\\deep\\file.bin");
    PublishListing(L"\\cf\\gone");
    Exists(L"\\cf\\kept\\file.bin");

    Apply(2, { { L"\\cf\\gone", ChangeRemoved } });

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\gone"));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\gone\\deep\\file.bin"));
    EXPECT_FALSE(HasListing(L"\\cf\\gone"));
    EXPECT_EQ(PathCacheExists, Lookup(L"\\cf\\kept\\file.bin"));
}

TEST_F(ChangeFeedTest, LargeStructuralBatchFlushesWhatASmallerOneKeeps)
{
    GoLive();

    auto structural = [](int Count)
    {
        std::vector<std::pair<std::wstring, CHANGE_KIND>> changes;

        for (int i = 0; i < Count; ++i)
        {
            changes.push_back({ L"\\cf\\unpacked\\f" + std::to_wstring(i), ChangeCreated });
        }

        return changes;
    };

    Exists(L"\\cf\\bystander.bin");
    Apply(2, structural(64));
    EXPECT_EQ(PathCacheExists, Lookup(L"\\cf\\bystander.bin")) << "64 paths are applied one by one";

    Apply(3, structural(65));
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\bystander.bin")) << "65 paths flush the cache";
    EXPECT_EQ(1, global.ChangeFeedLive) << "a flush is not a reset; the feed stays live";
}

TEST_F(ChangeFeedTest, FailedPollTakesTheFeedDownAndTheNextAnswerResets)
{
    GoLive();

    Exists(L"\\cf\\fail\\held.bin");
    ShimAdvanceInterruptTime(10 * kSecond);
    ASSERT_EQ(PathCacheExists, Lookup(L"\\cf\\fail\\held.bin"));

    BlorgChangeFeedReceive(STATUS_IO_TIMEOUT, nullptr);

    EXPECT_EQ(0, global.ChangeFeedLive);
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\fail\\held.bin"));

    Exists(L"\\cf\\fail\\meanwhile.bin");
    Apply(2, {});

    EXPECT_EQ(1, global.ChangeFeedLive);
    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\fail\\meanwhile.bin"))
        << "an entry read while the feed was down was carried onto the long lifetime";
}

TEST_F(ChangeFeedTest, BatchFromAnotherEpochIsActedOnAsAReset)
{
    GoLive();

    Exists(L"\\cf\\epoch\\held.bin");

    BlorgChangeFeedReceive(STATUS_SUCCESS, MakeBatch(kEpoch + 1, 1, FALSE));

    EXPECT_EQ(PathCacheMiss, Lookup(L"\\cf\\epoch\\held.bin"));
    EXPECT_EQ(1, global.ChangeFeedLive);
}

TEST_F(ChangeFeedTest, ChangesAreReportedIntoTheirParentDirectory)
{
    GoLive();
    ShimNotifyReportsReset();

    Apply(2, {
        { L"\\cf\\note\\edited.bin", ChangeModified },
        { L"\\cf\\note\\added", ChangeCreated },
        { L"\\gone.bin", ChangeRemoved },
        { L"\\", ChangeModified },
    });

    ASSERT_EQ(3u, ShimNotifyReportCount());

    const SHIM_NOTIFY_REPORT* edited = ShimNotifyReport(0);
    EXPECT_EQ(L"\\cf\\note\\edited.bin", ReportedPath(edited));
    EXPECT_EQ(sizeof(L"\\cf\\note\\") - sizeof(WCHAR), edited->NameOffset);
    EXPECT_EQ(C_CAST(ULONG, FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE), edited->Filter);
    EXPECT_EQ(C_CAST(ULONG, FILE_ACTION_MODIFIED), edited->Action);

    const SHIM_NOTIFY_REPORT* added = ShimNotifyReport(1);
    EXPECT_EQ(C_CAST(ULONG, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME), added->Filter);
    EXPECT_EQ(C_CAST(ULONG, FILE_ACTION_ADDED), added->Action);

    const SHIM_NOTIFY_REPORT* removed = ShimNotifyReport(2);
    EXPECT_EQ(sizeof(WCHAR), removed->NameOffset) << "a root child's parent is the root";
    EXPECT_EQ(C_CAST(ULONG, FILE_ACTION_REMOVED), removed->Action);
}

TEST_F(ChangeFeedTest, AWatchIsEndedByALossButNotByTheRoutineReset)
{
    PDCB dcb = nullptr;
    CCB ccb = {};
    const std::wstring text = L"\\cf";
    UNICODE_STRING name = Path(text);
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateDCB(&dcb, (CSHORT)BLORGFS_DCB_SIGNATURE, &name, Volume));
    InitializeListHead(&dcb->Links);
    global.VolumeDeviceObject = Volume;

    FILE_OBJECT file = {};
    file.FsContext = dcb;
    file.FsContext2 = &ccb;
    file.DeviceObject = Volume;

    IO_STACK_LOCATION stack = {};

    const auto watch = [&](PIRP irp)
    {
        *irp = {};
        irp->StackLocation = &stack;
        stack = {};
        stack.MajorFunction = IRP_MJ_DIRECTORY_CONTROL;
        stack.MinorFunction = IRP_MN_NOTIFY_CHANGE_DIRECTORY;
        stack.FileObject = &file;
        stack.DeviceObject = Volume;
        return ShimCallDriver(BlorgDirectoryControl, Volume, irp);
    };

    IRP irp;
    GoLive();
    ASSERT_EQ(STATUS_PENDING, watch(&irp));

    BlorgChangeFeedReceive(STATUS_SUCCESS, MakeBatch(kEpoch, 2, TRUE));
    EXPECT_EQ(0u, irp.CompletionCount) << "a reset once a minute would have every watcher rescan";

    BlorgChangeFeedReceive(STATUS_IO_TIMEOUT, nullptr);
    EXPECT_EQ(0u, irp.CompletionCount) << "it has nothing to rescan from yet";

    GoLive(3);
    EXPECT_EQ(1u, irp.CompletionCount);
    EXPECT_EQ(STATUS_NOTIFY_CLEANUP, irp.IoStatus.Status);

    EXPECT_EQ(STATUS_NOTIFY_ENUM_DIR, watch(&irp));
    EXPECT_EQ(STATUS_PENDING, watch(&irp)) << "one loss is told once";

    FsRtlNotifyCleanup(nullptr, &BlorgGetVolumeDeviceExtension(Volume)->NotifyList, &ccb);
    EXPECT_EQ(1u, irp.CompletionCount);

    global.VolumeDeviceObject = nullptr;
    BlorgFreeFileContext(dcb, Volume);
}

#define RESET_ANSWER(Inline) \
    { SandboxStepDeliver, (const unsigned char*)(kResetAnswer), sizeof(kResetAnswer) - 1, STATUS_SUCCESS, Inline }

static const char kResetAnswer[] =
    "HTTP/1.1 200 OK\r\nContent-Length: 80\r\n\r\n"
    "\x14\x00\x00\x00\x10\x00\x24\x00\x1c\x00\x14\x00\x13\x00\x0c\x00"
    "\x08\x00\x04\x00\x10\x00\x00\x00\x20\x00\x00\x00\x20\x00\x00\x00"
    "\x20\x00\x00\x00\x00\x00\x00\x01\x03\x00\x00\x00\x00\x00\x00\x00"
    "\x09\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    "\x01\x00\x00\x00\x04\x00\x00\x00\x01\x00\x00\x00\x78\x00\x00\x00";

class ChangeFeedPollTest : public ChangeFeedTest
{
protected:
    void SetUp() override
    {
        SandboxInitialize();
        ChangeFeedTest::SetUp();
        HeldLive = -1;
        ShimSetWaitRoutine(Deliver);
    }

    void TearDown() override
    {
        SandboxDrainCompletions();
        ShimDrainWorkItems();
        BlorgCleanupWskClient();
        ShimSetWaitRoutine(nullptr);
        ChangeFeedTest::TearDown();
    }

    static BOOLEAN Deliver()
    {
        if (SandboxCompletionsPending())
        {
            SandboxCompleteOne();
            return TRUE;
        }

        if (0 == SandboxSocketsParked())
        {
            return FALSE;
        }

        HeldLive = global.ChangeFeedLive;
        SandboxResumeStalled();
        return TRUE;
    }

    static std::string LastRequestLine()
    {
        SIZE_T length = 0;
        const char* text = C_CAST(const char*, SandboxLastRequest(&length));
        std::string request(text, length);
        return request.substr(0, request.find("\r\n"));
    }

    static LONG HeldLive;
};

LONG ChangeFeedPollTest::HeldLive;

TEST_F(ChangeFeedPollTest, FailedPollsBackOffDoublingToTheCapAndAnAnswerResetsIt)
{
    const ULONG expected[] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000 };

    for (ULONG backoff : expected)
    {
        SandboxFailNextAcquiresWith(1, STATUS_CONNECTION_REFUSED);
        EXPECT_EQ(backoff, BlorgChangeFeedPoll());
        EXPECT_EQ(0, global.ChangeFeedLive);
    }

    static const SANDBOX_STEP answer[] = { RESET_ANSWER(TRUE) };
    SandboxSetPeerScript(answer, RTL_NUMBER_OF(answer));

    EXPECT_EQ(0u, BlorgChangeFeedPoll());
    EXPECT_EQ(1, global.ChangeFeedLive);

    SandboxFailNextAcquiresWith(1, STATUS_CONNECTION_REFUSED);
    EXPECT_EQ(1000u, BlorgChangeFeedPoll()) << "a success must start the doubling over";
    EXPECT_EQ(0, global.ChangeFeedLive);
}

TEST_F(ChangeFeedPollTest, ThePollAfterAnAnswerAsksFromWhereItLeftOff)
{
    static const SANDBOX_STEP answer[] = { RESET_ANSWER(TRUE) };

    SandboxSetPeerScript(answer, RTL_NUMBER_OF(answer));
    ASSERT_EQ(0u, BlorgChangeFeedPoll());
    EXPECT_EQ("GET /get_changes?epoch=0&since=0 HTTP/1.1", LastRequestLine());

    SandboxSetPeerScript(answer, RTL_NUMBER_OF(answer));
    ASSERT_EQ(0u, BlorgChangeFeedPoll());
    EXPECT_EQ("GET /get_changes?epoch=9&since=3 HTTP/1.1", LastRequestLine());
}

TEST_F(ChangeFeedPollTest, AHeldPollIsWaitedForUntilTheServerAnswers)
{
    static const SANDBOX_STEP held[] =
    {
        { SandboxStepStall, nullptr, 0, STATUS_SUCCESS, FALSE },
        RESET_ANSWER(FALSE)
    };

    SandboxSetPeerScript(held, RTL_NUMBER_OF(held));

    EXPECT_EQ(0u, BlorgChangeFeedPoll());
    EXPECT_EQ(0, HeldLive) << "the poll returned, or went live, with the server still holding it";
    EXPECT_EQ(1, global.ChangeFeedLive);
}

TEST_F(ChangeFeedPollTest, APollThatCannotBeIssuedFailsWithoutWaiting)
{
    GoLive();

    ShimFailNextWorkItem();

    ULONG backoff = BlorgChangeFeedPoll();

    EXPECT_EQ(1000u, backoff);
    EXPECT_EQ(0, global.ChangeFeedLive);
    EXPECT_EQ(0u, ShimPendingWorkItems()) << "nothing was sent";
}

}
