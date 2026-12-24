#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include "SandboxSocket.h"
#include "Scheduler.h"
}

#include "DeviceKindScope.h"

namespace
{

const ULONG kBlock = DISK_CACHE_BLOCK_SIZE;
const ULONGLONG kFileSize = 4ull * DISK_CACHE_BLOCK_SIZE;

const ULONG64 kModifiedTime = (1ull * 10000000) + 116444736000000000ull;
const char kEtag[] = "\"1.0-40000\"";

NTSTATUS DirectStatus = STATUS_PENDING;

VOID DirectComplete(PIRP Irp, NTSTATUS Status, ULONG Valid, ULONG Fetches, BOOLEAN Refetch)
{
    UNREFERENCED_PARAMETER(Irp);
    UNREFERENCED_PARAMETER(Valid);
    UNREFERENCED_PARAMETER(Fetches);
    UNREFERENCED_PARAMETER(Refetch);
    DirectStatus = Status;
}

class DiskCacheTest : public ::testing::Test
{
protected:
    struct ReadRequest
    {
        FILE_OBJECT FileObject;
        IO_STACK_LOCATION Stack;
        IRP Irp;
    };

    void SetUp() override
    {
        BlorgPathCacheCleanup();
        BlorgPathCacheInit();
        SandboxInitialize();
        BlorgReadInit();
        global.ReadFairFetches = READ_FAIR_FETCHES;
        DiskCacheModelReset();

        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);
        global.VolumeDeviceObject = Volume;
        global.FileSystemDeviceObject = &FileSystemDevice;

        UNICODE_STRING name = Path(L"\\media\\clip.bin");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&Fcb, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, kFileSize));
        InitializeListHead(&Fcb->Links);
        Fcb->LastModifiedTime = kModifiedTime;

        Body.resize(kFileSize);

        for (SIZE_T i = 0; i < Body.size(); ++i)
        {
            Body[i] = (unsigned char)(i * 7 + (i >> 13));
        }

        BlorgStatisticsReset();
    }

    void TearDown() override
    {
        Settle();

        global.ReadFairBudget = 0;
        BlorgDiskCacheCleanup();

        global.FileSystemDeviceObject = nullptr;
        global.VolumeDeviceObject = nullptr;

        BlorgCleanupWskClient();

        for (PIRP irp : Irps)
        {
            if (irp->MdlAddress)
            {
                IoFreeMdl(irp->MdlAddress);
            }
        }

        Irps.clear();

        if (Other)
        {
            BlorgFreeFileContext(Other, Volume);
        }

        BlorgFreeFileContext(Fcb, Volume);
        StructsModelDestroyVolume(Volume);
        DiskCacheModelReset();

        KmAssertQuiescent("DiskCacheTest teardown");
    }

    static UNICODE_STRING Path(const wchar_t* path)
    {
        UNICODE_STRING name;
        name.Buffer = const_cast<PWSTR>(path);
        name.Length = (USHORT)(wcslen(path) * sizeof(wchar_t));
        name.MaximumLength = name.Length;
        return name;
    }

    void StartCache(ULONG sizeMb = 1)
    {
        UNICODE_STRING path = Path(L"\\??\\C:\\ProgramData\\BlorgFS\\BlockCache.bin");
        ASSERT_EQ(STATUS_SUCCESS, BlorgDiskCacheInitialize(&path, sizeMb));
        ASSERT_TRUE(BlorgDiskCacheLive());
    }

    void Settle()
    {
        do
        {
            SandboxDrainCompletions();
        } while (ShimDrainWorkItems() > 0);
    }

    unsigned char* Read(ULONG64 Offset, ULONG Length, ULONG64 FetchOffset = MAXULONG64,
        ULONG FetchLength = 0, PFCB Fcb2 = nullptr)
    {
        Answer((MAXULONG64 == FetchOffset) ? Offset : FetchOffset, FetchLength ? FetchLength : Length);

        unsigned char* buffer = nullptr;
        ReadRequest* req = Start(Offset, Length, &buffer, FALSE, Fcb2);

        Settle();

        EXPECT_EQ(1, req->Irp.CompletionCount);
        LastStatus = req->Irp.IoStatus.Status;
        LastInformation = (ULONG)req->Irp.IoStatus.Information;

        return buffer;
    }

    ReadRequest* Start(ULONG64 Offset, ULONG Length, unsigned char** Buffer, BOOLEAN Speculative = FALSE,
        PFCB Fcb2 = nullptr)
    {
        PFCB fcb = Fcb2 ? Fcb2 : Fcb;
        unsigned char* buffer = PageAlignedBuffer(Length);

        Requests.push_back(std::make_unique<ReadRequest>());
        ReadRequest* req = Requests.back().get();
        memset(req, 0, sizeof(*req));

        req->FileObject.FsContext = fcb;
        req->FileObject.DeviceObject = Volume;
        req->FileObject.SectionObjectPointer = &fcb->NonPaged->SectionObjectPointers;

        req->Stack.MajorFunction = IRP_MJ_READ;
        req->Stack.FileObject = &req->FileObject;
        req->Stack.DeviceObject = Volume;
        req->Stack.Parameters.Read.Length = Length;
        req->Stack.Parameters.Read.ByteOffset.QuadPart = (LONGLONG)Offset;

        req->Irp.StackLocation = &req->Stack;
        req->Irp.Flags = IRP_PAGING_IO | IRP_NOCACHE;
        req->Irp.MdlAddress = IoAllocateMdl(buffer, Length, FALSE, FALSE, nullptr);

        Irps.push_back(&req->Irp);

        if (Speculative)
        {
            IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP));
        }

        EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));
        IoSetTopLevelIrp(nullptr);

        *Buffer = buffer;
        return req;
    }

    void Warm(ULONG64 Offset, ULONG Length, PFCB Fcb2 = nullptr)
    {
        Read(Offset, Length, MAXULONG64, 0, Fcb2);
        Read(Offset, Length, MAXULONG64, 0, Fcb2);
    }

    unsigned char* PageAlignedBuffer(ULONG Length)
    {
        Buffers.emplace_back(Length + PAGE_SIZE, 0);

        unsigned char* data = Buffers.back().data();

        return data + ((PAGE_SIZE - ((ULONG_PTR)data & (PAGE_SIZE - 1))) & (PAGE_SIZE - 1));
    }

    BLORGFS_STATISTICS Totals()
    {
        BLORGFS_STATISTICS_RESPONSE response;
        BlorgStatisticsQuery(&response);
        return response.Totals;
    }

    void Answer(ULONG64 Offset, ULONG Length, BOOLEAN Stall = FALSE)
    {
        AnswerInTurn({ { Offset, Length } }, Stall);
    }

    void AnswerInTurn(std::initializer_list<std::pair<ULONG64, ULONG>> Fetches, BOOLEAN Stall = FALSE)
    {
        Scripts.emplace_back();
        std::vector<SANDBOX_STEP>& steps = Scripts.back();

        SANDBOX_STEP step = {};
        step.Status = STATUS_SUCCESS;
        step.Inline = FALSE;

        if (Stall)
        {
            step.Kind = SandboxStepStall;
            steps.push_back(step);
        }

        for (const auto& fetch : Fetches)
        {
            const ULONG64 end = fetch.first + fetch.second < Body.size() ? fetch.first + fetch.second : Body.size();
            const ULONG length = (ULONG)(end - fetch.first);

            Responses.push_back(std::make_unique<std::string>(
                "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(length) +
                "\r\nEtag: " + std::string(ScriptedEtag) + "\r\n\r\n"));
            Responses.back()->append((const char*)Body.data() + fetch.first, length);

            step.Kind = SandboxStepDeliver;
            step.Data = (const unsigned char*)Responses.back()->data();
            step.Length = Responses.back()->size();
            steps.push_back(step);
        }

        SandboxSetPeerScript(steps.data(), steps.size());
    }

    void OccupyFetches(ULONG Count)
    {
        if (!Other)
        {
            UNICODE_STRING name = Path(L"\\media\\other.bin");
            const ULONG64 size = 2ull * READ_FAIR_FETCHES * kBlock;

            ASSERT_EQ(STATUS_SUCCESS,
                BlorgCreateFCB(&Other, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, size));
            InitializeListHead(&Other->Links);
            Other->LastModifiedTime = kModifiedTime;
        }

        Answer(0, kBlock, TRUE);

        for (ULONG i = 0; i < Count; ++i)
        {
            unsigned char* buffer = nullptr;
            Start((ULONG64)(OtherBlock++) * kBlock, kBlock, &buffer, FALSE, Other);
        }

        Settle();
    }

    struct SnapshotProof
    {
        DiskCacheTest* Fixture;
        ULONG64 Trimmed;
        ULONG Bad;
        ULONG SawOld;
        ULONG SawNew;
    };

    void Hold(ULONG64 Offset, ULONG Length, ULONG64 Size, ULONG64 ModifiedTime)
    {
        FILE_BUFFER body = {};
        body.BodyBuffer = C_CAST(PCHAR, Body.data() + Offset);
        body.BodyBufferSize = Length;
        body.HasVersion = TRUE;
        body.VersionSize = Size;
        body.VersionTime = ModifiedTime;

        BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &body, Offset, Length);
        BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &body, Offset, Length);
        Settle();
    }

    DISK_CACHE_KEY KeyOf(ULONG64 Size, ULONG64 ModifiedTime)
    {
        DISK_CACHE_KEY key = {};
        key.File[0] = Fcb->NonPaged->DiskCacheFile[0];
        key.File[1] = Fcb->NonPaged->DiskCacheFile[1];
        key.Size = Size;
        key.ModifiedTime = ModifiedTime;
        return key;
    }

    static void SnapshotWriter(void* Context)
    {
        SnapshotProof* proof = C_CAST(SnapshotProof*, Context);
        PFCB fcb = proof->Fixture->Fcb;
        ExAcquireResourceExclusiveLite(fcb->Header.PagingIoResource, TRUE);
        fcb->Header.FileSize.QuadPart = 2 * kBlock;
        KmSchedYield();
        fcb->LastModifiedTime = kModifiedTime + 10000000;
        ExReleaseResourceLite(fcb->Header.PagingIoResource);
    }

    static void SnapshotReader(void* Context)
    {
        SnapshotProof* proof = C_CAST(SnapshotProof*, Context);
        unsigned char* buffer = nullptr;
        proof->Fixture->Start(kBlock, 3 * kBlock, &buffer);
        proof->Trimmed = proof->Fixture->Totals().NonCachedReadBytes;
    }

    static void SnapshotSetup(void* Context)
    {
        SnapshotProof* proof = C_CAST(SnapshotProof*, Context);
        proof->Fixture->Fcb->Header.FileSize.QuadPart = kFileSize;
        proof->Fixture->Fcb->LastModifiedTime = kModifiedTime;
        BlorgStatisticsReset();
        proof->Fixture->Answer(kBlock, 3 * kBlock);
        KmSchedSpawn(SnapshotWriter, Context);
        KmSchedSpawn(SnapshotReader, Context);
    }

    static void SnapshotTeardown(void* Context)
    {
        SnapshotProof* proof = C_CAST(SnapshotProof*, Context);
        proof->Fixture->Settle();
        const BLORGFS_STATISTICS totals = proof->Fixture->Totals();
        const bool oldVersion = 3 * kBlock == proof->Trimmed;
        const bool newVersion = kBlock == proof->Trimmed;
        proof->Bad += (!oldVersion && !newVersion) || 1 != totals.DiskCacheHits ||
            proof->Trimmed != totals.DiskCacheHitBytes;
        proof->SawOld += oldVersion;
        proof->SawNew += newVersion;
        BlorgCleanupWskClient();
    }

    DEVICE_OBJECT FileSystemDevice = {};
    PFCB Other = nullptr;
    ULONG OtherBlock = 0;
    PDEVICE_OBJECT Volume = nullptr;
    PFCB Fcb = nullptr;
    NTSTATUS LastStatus = STATUS_SUCCESS;
    ULONG LastInformation = 0;
    const char* ScriptedEtag = kEtag;
    std::vector<unsigned char> Body;
    std::vector<std::unique_ptr<std::string>> Responses;
    std::vector<std::vector<SANDBOX_STEP>> Scripts;
    std::vector<std::unique_ptr<ReadRequest>> Requests;
    std::vector<PIRP> Irps;
    std::vector<std::vector<unsigned char>> Buffers;
};

TEST_F(DiskCacheTest, AStoreOwnedByAUserIsRefused)
{
    DiskCacheModelSetOwner(SeExports->SeAliasUsersSid);

    UNICODE_STRING path = Path(L"\\??\\C:\\ProgramData\\BlorgFS\\BlockCache.bin");

    EXPECT_EQ(STATUS_ACCESS_DENIED, BlorgDiskCacheInitialize(&path, 1));
    EXPECT_FALSE(BlorgDiskCacheLive());
}

TEST_F(DiskCacheTest, AStoreOnThisVolumeIsRefused)
{
    UNICODE_STRING path = Path(L"\\??\\B:\\BlockCache.bin");

    {
        ScopedDeviceKind asDisk(&global.DiskDeviceObject, DiskCacheModelDevice());

        EXPECT_EQ(STATUS_INVALID_PARAMETER, BlorgDiskCacheInitialize(&path, 1));
    }

    EXPECT_FALSE(BlorgDiskCacheLive());
}

TEST_F(DiskCacheTest, WithNoCacheEveryReadIsFetched)
{
    unsigned char* buffer = Read(0, kBlock);

    EXPECT_EQ(STATUS_SUCCESS, LastStatus);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), kBlock));
    EXPECT_EQ(0u, DiskCacheModelIrps(IRP_MJ_WRITE));
    EXPECT_EQ(0u, Totals().DiskCacheFills);
}

TEST_F(DiskCacheTest, ABlockIsWrittenOnItsSecondFetchNotItsFirst)
{
    StartCache();

    Read(0, kBlock);

    EXPECT_EQ(1u, Totals().DiskCacheFirstMisses);
    EXPECT_EQ(0u, DiskCacheModelIrps(IRP_MJ_WRITE));

    Read(0, kBlock);

    EXPECT_EQ(1u, DiskCacheModelIrps(IRP_MJ_WRITE));
    EXPECT_EQ(1u, Totals().DiskCacheFills);
}

TEST_F(DiskCacheTest, AFetchOfAnotherVersionIsKeptUnderThatVersion)
{
    StartCache();

    ScriptedEtag = "\"2.0-40000\"";

    Warm(0, kBlock);
    EXPECT_EQ(1u, Totals().DiskCacheFills);

    Read(0, kBlock);
    EXPECT_EQ(0u, Totals().DiskCacheHits) << "the open was served another version's block";

    Fcb->LastModifiedTime = (2ull * 10000000) + 116444736000000000ull;

    Read(0, kBlock);
    EXPECT_EQ(1u, Totals().DiskCacheHits);
}

TEST_F(DiskCacheTest, AFetchThatNamesNoVersionIsNotKept)
{
    StartCache();

    ScriptedEtag = "unversioned";

    Warm(0, kBlock);

    EXPECT_EQ(0u, Totals().DiskCacheFirstMisses);
    EXPECT_EQ(0u, DiskCacheModelIrps(IRP_MJ_WRITE));
}

TEST_F(DiskCacheTest, AFailedWriteFreesTheSlotAndTurnsTheCacheOff)
{
    StartCache();

    Read(0, kBlock);
    DiskCacheModelFailNext(IRP_MJ_WRITE, STATUS_DEVICE_REMOVED);
    Read(0, kBlock);

    EXPECT_EQ(1u, Totals().DiskCacheFillFailures);
    EXPECT_EQ(0u, Totals().DiskCacheFills);
    EXPECT_FALSE(BlorgDiskCacheLive());
}

TEST_F(DiskCacheTest, AReadWhoseBlocksAreAllHeldIsServedFromTheFile)
{
    StartCache();

    Warm(0, 2 * kBlock);

    const ULONG64 fetched = Totals().FetchesIssued;
    const ULONG64 diskReads = Totals().NonCachedDiskReads;

    unsigned char* buffer = Read(0, 2 * kBlock);

    EXPECT_EQ(STATUS_SUCCESS, LastStatus);
    EXPECT_EQ(2 * kBlock, LastInformation);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock));
    EXPECT_EQ(fetched, Totals().FetchesIssued) << "a held read must not reach the network";
    EXPECT_EQ(diskReads, Totals().NonCachedDiskReads);
    EXPECT_EQ(1u, Totals().DiskCacheHits);
    EXPECT_EQ(2 * (ULONG64)kBlock, Totals().DiskCacheHitBytes);
}

TEST_F(DiskCacheTest, APartlyHeldReadFetchesOnlyTheRunItLacks)
{
    StartCache();

    Warm(0, kBlock);

    const ULONG64 diskReads = Totals().NonCachedDiskReads;

    unsigned char* buffer = Read(0, 2 * kBlock, kBlock, kBlock);

    EXPECT_EQ(STATUS_SUCCESS, LastStatus);
    EXPECT_EQ(2 * kBlock, LastInformation);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock))
        << "the held run and the fetched one must both land at their own offset";
    EXPECT_EQ(1u, Totals().DiskCachePartialHits);
    EXPECT_EQ(0u, Totals().DiskCacheHits);
    EXPECT_EQ((ULONG64)kBlock, Totals().DiskCacheHitBytes)
        << "only the blocks read from the file count as hit bytes";
    EXPECT_EQ(diskReads + 1, Totals().NonCachedDiskReads)
        << "a read that fetched part of itself still left the cache";

    SIZE_T length = 0;
    const unsigned char* request = SandboxLastRequest(&length);
    const std::string text((const char*)request, length);

    EXPECT_NE(std::string::npos, text.find("Range: bytes=65536-131071")) << text;
}

TEST_F(DiskCacheTest, AFailedCacheReadIsFetchedWholeAndStillServesTheRightBytes)
{
    StartCache();

    Warm(0, kBlock);

    DiskCacheModelFailNext(IRP_MJ_READ, STATUS_DEVICE_REMOVED);

    unsigned char* buffer = Read(0, kBlock);

    EXPECT_EQ(STATUS_SUCCESS, LastStatus) << "the reader must not see the cache's failure";
    EXPECT_EQ(kBlock, LastInformation);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), kBlock));
    EXPECT_EQ(1u, Totals().DiskCacheReadFailures);
    EXPECT_FALSE(BlorgDiskCacheLive()) << "a failed read on the cache file turns it off";
}

TEST_F(DiskCacheTest, APartlyHeldReadWhoseFetchIsAnotherVersionIsFetchedWhole)
{
    StartCache();

    Warm(0, kBlock);

    ScriptedEtag = "\"2.0-40000\"";
    AnswerInTurn({ { kBlock, kBlock }, { 0, 2 * kBlock } });

    unsigned char* buffer = nullptr;
    ReadRequest* req = Start(0, 2 * kBlock, &buffer);

    Settle();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(2 * kBlock, req->Irp.IoStatus.Information);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock));
    EXPECT_EQ(0u, Totals().DiskCachePartialHits);
    EXPECT_EQ(0u, Totals().DiskCacheReadFailures) << "the cache file did nothing wrong";

    SIZE_T length = 0;
    const unsigned char* request = SandboxLastRequest(&length);
    const std::string text((const char*)request, length);

    EXPECT_NE(std::string::npos, text.find("Range: bytes=0-131071")) << text;
}

TEST_F(DiskCacheTest, AReadIsLookedUpUnderItsOwnVersion)
{
    StartCache();

    Warm(0, kBlock);

    const DISK_CACHE_KEY reopened = KeyOf(kFileSize, (2ull * 10000000) + 116444736000000000ull);
    const DISK_CACHE_KEY earlier = KeyOf(kFileSize, kModifiedTime);

    IRP irp = {};
    irp.MdlAddress = IoAllocateMdl(PageAlignedBuffer(kBlock), kBlock, FALSE, FALSE, nullptr);

    ULONG fetches = 0;
    EXPECT_FALSE(BlorgDiskCacheRead(&irp, &reopened, Fcb->NonPaged->FileRequest, 0, kBlock, kBlock, &fetches, DirectComplete))
        << "a read of the new version was served the old version's block";

    DirectStatus = STATUS_PENDING;
    ASSERT_TRUE(BlorgDiskCacheRead(&irp, &earlier, Fcb->NonPaged->FileRequest, 0, kBlock, kBlock, &fetches, DirectComplete));
    Settle();

    EXPECT_EQ(STATUS_SUCCESS, DirectStatus);
    EXPECT_EQ(0u, fetches);
    EXPECT_EQ(1u, Totals().DiskCacheHits);

    IoFreeMdl(irp.MdlAddress);
}

TEST_F(DiskCacheTest, AFetchedRunIsCheckedAgainstTheVersionTheReadStartedWith)
{
    StartCache();

    Warm(0, kBlock);

    ScriptedEtag = "\"2.0-40000\"";
    AnswerInTurn({ { kBlock, kBlock }, { 0, 2 * kBlock } }, TRUE);

    unsigned char* buffer = nullptr;
    ReadRequest* req = Start(0, 2 * kBlock, &buffer);
    Settle();

    Fcb->LastModifiedTime = (2ull * 10000000) + 116444736000000000ull;

    SandboxResumeStalled();
    Settle();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock));
    EXPECT_EQ(0u, Totals().DiskCachePartialHits)
        << "a run of the new version was served beside blocks of the old one";

    SIZE_T length = 0;
    const unsigned char* request = SandboxLastRequest(&length);
    const std::string text((const char*)request, length);

    EXPECT_NE(std::string::npos, text.find("Range: bytes=0-131071")) << text;
}

TEST_F(DiskCacheTest, AFetchedRunIsCheckedAfterTheCacheGoesOff)
{
    StartCache();

    Warm(0, kBlock);
    Read(2 * kBlock, kBlock);

    ScriptedEtag = "\"2.0-40000\"";
    AnswerInTurn({ { kBlock, kBlock }, { 0, 2 * kBlock } }, TRUE);

    unsigned char* buffer = nullptr;
    ReadRequest* req = Start(0, 2 * kBlock, &buffer);
    Settle();

    ScriptedEtag = kEtag;
    DiskCacheModelFailNext(IRP_MJ_WRITE, STATUS_DEVICE_REMOVED);
    Read(2 * kBlock, kBlock);

    ASSERT_FALSE(BlorgDiskCacheLive()) << "the second miss's fill should have failed and turned the cache off";

    ScriptedEtag = "\"2.0-40000\"";
    Answer(0, 2 * kBlock);

    SandboxResumeStalled();
    Settle();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock));
    EXPECT_EQ(0u, Totals().DiskCachePartialHits)
        << "a run of another version was served because the cache had gone off";
}

TEST_F(DiskCacheTest, AFailedFetchOfAPartlyHeldReadFailsTheReadOnce)
{
    StartCache();

    Warm(0, kBlock);

    const ULONG64 issued = Totals().FetchesIssued;

    SandboxFailNextAcquiresWith(1, STATUS_CONNECTION_REFUSED);
    Read(0, 2 * kBlock, kBlock, kBlock);

    EXPECT_FALSE(NT_SUCCESS(LastStatus));
    EXPECT_EQ(issued + 1, Totals().FetchesIssued) << "the read was fetched again whole";
    EXPECT_EQ(0u, Totals().DiskCacheReadFailures);
    EXPECT_TRUE(BlorgDiskCacheLive());
}

TEST_F(DiskCacheTest, APartlyHeldReadEndingAtEndOfFileFetchesOnlyToIt)
{
    StartCache();

    const ULONG size = 3 * kBlock + kBlock / 2;
    UNICODE_STRING name = Path(L"\\media\\short.bin");
    PFCB shortFile = nullptr;

    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateFCB(&shortFile, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, size));
    InitializeListHead(&shortFile->Links);
    shortFile->LastModifiedTime = kModifiedTime;

    Body.resize(size);
    ScriptedEtag = "\"1.0-38000\"";

    Warm(0, kBlock, shortFile);

    unsigned char* buffer = Read(0, 4 * kBlock, kBlock, size - kBlock, shortFile);

    EXPECT_EQ(STATUS_SUCCESS, LastStatus);
    EXPECT_EQ(size, LastInformation);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), size));
    EXPECT_EQ(1u, Totals().DiskCachePartialHits);
    EXPECT_EQ((ULONG64)kBlock, Totals().DiskCacheHitBytes);

    SIZE_T length = 0;
    const unsigned char* request = SandboxLastRequest(&length);
    const std::string text((const char*)request, length);

    EXPECT_NE(std::string::npos, text.find("Range: bytes=65536-229375")) << text;

    Settle();
    BlorgFreeFileContext(shortFile, Volume);
}

TEST_F(DiskCacheTest, APartlyHeldReadAheadPastTheBudgetIsHeld)
{
    StartCache();

    Warm(0, kBlock);

    global.ReadFairBudget = kBlock;

    Answer(2 * kBlock, kBlock, TRUE);

    unsigned char* ahead = nullptr;
    ReadRequest* inFlight = Start(2 * kBlock, kBlock, &ahead, TRUE);
    SandboxDrainCompletions();

    const ULONG64 issued = Totals().FetchesIssued;
    const ULONG cacheReads = DiskCacheModelIrps(IRP_MJ_READ);

    unsigned char* buffer = nullptr;
    ReadRequest* held = Start(0, 2 * kBlock, &buffer, TRUE);

    EXPECT_EQ(1u, Totals().ReadsHeld);
    EXPECT_EQ(issued, Totals().FetchesIssued);
    EXPECT_EQ(cacheReads, DiskCacheModelIrps(IRP_MJ_READ));

    Answer(kBlock, kBlock);
    SandboxResumeStalled();
    Settle();

    EXPECT_EQ(1, inFlight->Irp.CompletionCount);
    EXPECT_EQ(1, held->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, held->Irp.IoStatus.Status);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock));
    EXPECT_EQ(1u, Totals().DiskCachePartialHits);
    EXPECT_EQ((ULONG64)kBlock, Totals().DiskCacheHitBytes);

    SIZE_T length = 0;
    const unsigned char* request = SandboxLastRequest(&length);
    const std::string text((const char*)request, length);

    EXPECT_NE(std::string::npos, text.find("Range: bytes=65536-131071")) << text;
}

TEST_F(DiskCacheTest, FairQueueReleaseResamplesSizeAndTimeBeforeUsingWarmBlocks)
{
    StartCache();
    Warm(0, kBlock);
    global.ReadFairBudget = kBlock;
    Answer(2 * kBlock, kBlock, TRUE);
    unsigned char* ahead = nullptr;
    ReadRequest* inFlight = Start(2 * kBlock, kBlock, &ahead, TRUE);
    SandboxDrainCompletions();
    unsigned char* buffer = nullptr;
    ReadRequest* held = Start(0, 3 * kBlock, &buffer, TRUE);
    ASSERT_EQ(1u, Totals().ReadsHeld);
    ExAcquireResourceExclusiveLite(Fcb->Header.PagingIoResource, TRUE);
    Fcb->Header.FileSize.QuadPart = 2 * kBlock;
    Fcb->LastModifiedTime = kModifiedTime + 10000000;
    ExReleaseResourceLite(Fcb->Header.PagingIoResource);
    Body.assign(2 * kBlock, 0xA6);
    ScriptedEtag = "\"2.0-20000\"";
    Answer(0, 2 * kBlock);
    SandboxResumeStalled();
    Settle();
    EXPECT_EQ(1, inFlight->Irp.CompletionCount);
    EXPECT_EQ(1, held->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, held->Irp.IoStatus.Status);
    EXPECT_EQ(2 * kBlock, held->Irp.IoStatus.Information);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock));
    EXPECT_EQ(0u, Totals().DiskCacheHits + Totals().DiskCachePartialHits);
}

TEST_F(DiskCacheTest, APartlyHeldReadWithOneFetchSlotLeftFetchesOneRun)
{
    StartCache();

    Warm(0, kBlock);
    Warm(2 * kBlock, kBlock);

    OccupyFetches(READ_FAIR_FETCHES - 1);

    const ULONG64 issued = Totals().FetchesIssued;

    Answer(kBlock, 3 * kBlock);

    unsigned char* buffer = nullptr;
    ReadRequest* req = Start(0, 4 * kBlock, &buffer);

    EXPECT_EQ(issued + 1, Totals().FetchesIssued) << "a partly held read went past the fetch limit";

    SIZE_T length = 0;
    const unsigned char* request = SandboxLastRequest(&length);
    const std::string text((const char*)request, length);

    EXPECT_NE(std::string::npos, text.find("Range: bytes=65536-262143")) << text;

    Settle();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 4 * kBlock));
    EXPECT_EQ(1u, Totals().DiskCachePartialHits);
    EXPECT_EQ((ULONG64)kBlock, Totals().DiskCacheHitBytes);

    SandboxResumeStalled();
    Settle();

    const ULONG64 settled = Totals().FetchesIssued;

    OccupyFetches(READ_FAIR_FETCHES);

    EXPECT_EQ(settled + READ_FAIR_FETCHES, Totals().FetchesIssued)
        << "a fetch slot the partly held read took was never given back";

    SandboxResumeStalled();
    Settle();
}

TEST_F(DiskCacheTest, AWholeHitTheCacheFailsWaitsForTheFetchLimit)
{
    StartCache();

    Warm(0, kBlock);

    OccupyFetches(READ_FAIR_FETCHES - 1);

    unsigned char* busy = nullptr;
    Start(3 * kBlock, kBlock, &busy);

    const ULONG64 issued = Totals().FetchesIssued;

    DiskCacheModelFailNext(IRP_MJ_READ, STATUS_DEVICE_REMOVED);

    unsigned char* buffer = nullptr;
    ReadRequest* req = Start(0, kBlock, &buffer);
    Settle();

    EXPECT_EQ(1u, Totals().DiskCacheReadFailures);
    EXPECT_EQ(0, req->Irp.CompletionCount);
    EXPECT_EQ(issued, Totals().FetchesIssued) << "the fetch of a failed hit went past the fetch limit";

    Answer(0, kBlock);
    SandboxResumeStalled();
    Settle();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), kBlock));
}

TEST_F(DiskCacheTest, FetchedBlocksPastTheFillBacklogAreDropped)
{
    StartCache(64);

    const ULONG chunk = DISK_CACHE_MAX_READ_BLOCKS * kBlock;
    const ULONG chunks = 9;
    const ULONG64 backlogBlocks = (32ull * 1024 * 1024) / kBlock;
    UNICODE_STRING name = Path(L"\\media\\large.bin");
    PFCB large = nullptr;

    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateFCB(&large, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, (ULONG64)chunk * chunks));
    InitializeListHead(&large->Links);
    large->LastModifiedTime = kModifiedTime;

    Body.resize((SIZE_T)chunk * chunks, 0x3C);
    ScriptedEtag = "\"1.0-2400000\"";

    for (ULONG i = 0; i < chunks; ++i)
    {
        Read((ULONG64)i * chunk, chunk, MAXULONG64, 0, large);
    }

    const ULONG64 firstMisses = Totals().DiskCacheFirstMisses;

    DiskCacheModelHold(TRUE);

    for (ULONG i = 0; i < chunks; ++i)
    {
        Answer((ULONG64)i * chunk, chunk);

        unsigned char* buffer = nullptr;
        ReadRequest* req = Start((ULONG64)i * chunk, chunk, &buffer, FALSE, large);
        Settle();

        EXPECT_EQ(1, req->Irp.CompletionCount);
    }

    DiskCacheModelHold(FALSE);
    DiskCacheModelCompleteHeld();
    Settle();

    EXPECT_EQ(backlogBlocks, Totals().DiskCacheFills);
    EXPECT_GT(Totals().DiskCacheDropped, 0u);
    EXPECT_EQ(chunks * DISK_CACHE_MAX_READ_BLOCKS,
        Totals().DiskCacheFills + Totals().DiskCacheDropped + (Totals().DiskCacheFirstMisses - firstMisses))
        << "every fetched block is filled, dropped or seen for the first time";
    EXPECT_EQ(0u, Totals().DiskCacheFillFailures);

    BlorgFreeFileContext(large, Volume);
}

TEST_F(DiskCacheTest, FillAllocationFailuresCountTheRemainingBlocksAndRollBack)
{
    for (ULONG length : {3 * kBlock, 3 * kBlock - 1})
    {
        for (LONG stage : {0, 1, 2})
        {
            StartCache(8);
            const ULONG64 size = (length & (kBlock - 1)) ? length : kFileSize;
            FILE_BUFFER body = {};
            body.BodyBuffer = C_CAST(PCHAR, Body.data());
            body.BodyBufferSize = Body.size();
            body.HasVersion = TRUE;
            body.VersionSize = size;
            body.VersionTime = kModifiedTime;
            BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &body, 0, length);

            const ULONG64 dropped = Totals().DiskCacheDropped;
            const ULONG64 filled = Totals().DiskCacheFills;
            if (2 == stage)
            {
                ShimFailNextMdlAllocation();
            }
            else
            {
                ShimPoolFailAt(stage);
            }
            BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &body, 0, length);
            ShimPoolFailAt(-1);
            EXPECT_EQ(dropped + 3, Totals().DiskCacheDropped);
            BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &body, 0, length);
            Settle();
            EXPECT_EQ(filled + 2, Totals().DiskCacheFills);
            BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &body, 0, length);
            Settle();
            EXPECT_EQ(filled + 3, Totals().DiskCacheFills);
            BlorgDiskCacheCleanup();
        }
    }
}

TEST_F(DiskCacheTest, ValidBytesCannotExtendBeyondTheImmutableKey)
{
    StartCache(8);
    Fcb->Header.FileSize.QuadPart = kBlock - 1;
    Body.resize(kBlock - 1);
    ScriptedEtag = "\"1.0-ffff\"";
    Warm(0, kBlock);
    ASSERT_EQ(STATUS_SUCCESS, LastStatus);
    ASSERT_EQ(kBlock - 1, LastInformation);
    const DISK_CACHE_KEY key = KeyOf(kBlock - 1, kModifiedTime);
    IRP irp = {};
    irp.MdlAddress = IoAllocateMdl(PageAlignedBuffer(kBlock), kBlock, FALSE, FALSE, nullptr);
    ULONG fetches = 0;
    const ULONG reads = DiskCacheModelIrps(IRP_MJ_READ);
    EXPECT_FALSE(BlorgDiskCacheRead(&irp, &key, Fcb->NonPaged->FileRequest, 0, kBlock, kBlock,
        &fetches, DirectComplete));
    EXPECT_EQ(reads, DiskCacheModelIrps(IRP_MJ_READ));
    EXPECT_EQ(0u, fetches);
    ShimPoolFailAt(0);
    EXPECT_FALSE(BlorgDiskCacheRead(&irp, &key, Fcb->NonPaged->FileRequest, key.Size + 1, kBlock, 1,
        &fetches, DirectComplete));
    PVOID probe = ExAllocatePoolZero(NonPagedPoolNx, 1, 'tseT');
    EXPECT_EQ(nullptr, probe) << "an offset past immutable EOF must reject before allocation";
    if (probe)
    {
        ExFreePool(probe);
    }
    ShimPoolFailAt(-1);
    EXPECT_EQ(0u, fetches);
    EXPECT_EQ(reads, DiskCacheModelIrps(IRP_MJ_READ));
    DirectStatus = STATUS_PENDING;
    ASSERT_TRUE(BlorgDiskCacheRead(&irp, &key, Fcb->NonPaged->FileRequest, 0, kBlock, kBlock - 1,
        &fetches, DirectComplete));
    Settle();
    EXPECT_EQ(STATUS_SUCCESS, DirectStatus);
    EXPECT_EQ(reads + 1, DiskCacheModelIrps(IRP_MJ_READ));
    IoFreeMdl(irp.MdlAddress);
}

TEST_F(DiskCacheTest, PagingResourceKeepsTrimAndCacheKeyInOneVersion)
{
    StartCache(8);
    Hold(kBlock, 3 * kBlock, kFileSize, kModifiedTime);
    Hold(kBlock, kBlock, 2 * kBlock, kModifiedTime + 10000000);
    SnapshotProof proof = {};
    proof.Fixture = this;
    KmSchedSetAtomicYields(0);
    const KM_SCHED_RESULT result = KmExploreInterleavings(SnapshotSetup, SnapshotTeardown,
        &proof, 50000);
    EXPECT_LT(result.Schedules, 50000);
    EXPECT_EQ(0, result.Truncated);
    EXPECT_EQ(0, result.Deadlocks);
    EXPECT_EQ(0u, proof.Bad);
    EXPECT_LT(0u, proof.SawOld);
    EXPECT_LT(0u, proof.SawNew);
}

TEST_F(DiskCacheTest, AReadBeyondTheBlockLimitIsFetchedRatherThanServed)
{
    StartCache(8);

    UNICODE_STRING name = Path(L"\\media\\big.bin");
    PFCB big = nullptr;
    const ULONG length = (DISK_CACHE_MAX_READ_BLOCKS + 1) * kBlock;

    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateFCB(&big, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, length));
    InitializeListHead(&big->Links);
    big->LastModifiedTime = kModifiedTime;

    Body.resize(length, 0x5A);

    Warm(0, length, big);
    Read(0, length, MAXULONG64, 0, big);

    EXPECT_EQ(0u, Totals().DiskCacheHits);
    EXPECT_EQ(0u, Totals().DiskCachePartialHits);
    EXPECT_EQ(0u, DiskCacheModelIrps(IRP_MJ_READ));

    Settle();
    BlorgFreeFileContext(big, Volume);
}

TEST_F(DiskCacheTest, APartThatCannotStartAfterAnotherIsFetchedWhole)
{
    StartCache();

    Warm(0, kBlock);

    const ULONG cacheReads = DiskCacheModelIrps(IRP_MJ_READ);

    ShimFailNextMdlMapping();

    unsigned char* buffer = Read(0, 2 * kBlock);

    EXPECT_EQ(STATUS_SUCCESS, LastStatus) << "a part that could not start failed the read";
    EXPECT_EQ(2 * kBlock, LastInformation);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), 2 * kBlock));
    EXPECT_EQ(cacheReads + 1, DiskCacheModelIrps(IRP_MJ_READ))
        << "the held block was to be read from the cache file before the fetch failed to start";
    EXPECT_EQ(0u, Totals().DiskCachePartialHits);
    EXPECT_EQ(0u, Totals().DiskCacheReadFailures) << "the cache file did nothing wrong";
    EXPECT_TRUE(BlorgDiskCacheLive());

    SIZE_T length = 0;
    const unsigned char* request = SandboxLastRequest(&length);
    const std::string text((const char*)request, length);

    EXPECT_NE(std::string::npos, text.find("Range: bytes=0-131071")) << text;
}

TEST_F(DiskCacheTest, AReadWithMoreHolesThanFetchesMergesTheShortestGap)
{
    StartCache(8);

    const ULONG blocks = 18;
    UNICODE_STRING name = Path(L"\\media\\holes.bin");
    PFCB holes = nullptr;

    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateFCB(&holes, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, (ULONG64)blocks * kBlock));
    InitializeListHead(&holes->Links);
    holes->LastModifiedTime = kModifiedTime;

    Body.assign((SIZE_T)blocks * kBlock, 0x6D);
    ScriptedEtag = "\"1.0-120000\"";

    Warm(1ull * kBlock, kBlock, holes);
    Warm(3ull * kBlock, 2 * kBlock, holes);
    Warm(8ull * kBlock, 2 * kBlock, holes);
    Warm(13ull * kBlock, 2 * kBlock, holes);

    const ULONG64 issued = Totals().FetchesIssued;

    Answer(0, 3 * kBlock);

    unsigned char* buffer = nullptr;
    ReadRequest* req = Start(0, blocks * kBlock, &buffer, FALSE, holes);
    Settle();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(blocks * kBlock, req->Irp.IoStatus.Information);
    EXPECT_EQ(0, memcmp(buffer, Body.data(), (SIZE_T)blocks * kBlock));
    EXPECT_EQ(issued + DISK_CACHE_MAX_READ_FETCHES, Totals().FetchesIssued)
        << "five holes must be fetched in at most four requests";
    EXPECT_EQ(1u, Totals().DiskCachePartialHits);
    EXPECT_EQ(6ull * kBlock, Totals().DiskCacheHitBytes)
        << "only the held block in the shortest gap is given up";

    BlorgFreeFileContext(holes, Volume);
}

TEST_F(DiskCacheTest, CleanupWaitsForFillsInFlight)
{
    StartCache();

    FILE_BUFFER first = {};
    first.BodyBuffer = C_CAST(PCHAR, Body.data());
    first.BodyBufferSize = kBlock;
    first.HasVersion = TRUE;
    first.VersionSize = kFileSize;
    first.VersionTime = kModifiedTime;

    FILE_BUFFER second = first;
    second.BodyBuffer = C_CAST(PCHAR, Body.data() + kBlock);

    DiskCacheModelHold(TRUE);

    BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &first, 0, kBlock);
    BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &first, 0, kBlock);
    ShimDrainWorkItems();

    ASSERT_EQ(1u, DiskCacheModelIrps(IRP_MJ_WRITE)) << "the first fill's write should be held by the cache file";

    BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &second, kBlock, kBlock);
    BlorgDiskCacheAdmit(Fcb->NonPaged->DiskCacheFile, &second, kBlock, kBlock);

    HANDLE cleaner = CreateThread(NULL, 0, [](LPVOID) -> DWORD { BlorgDiskCacheCleanup(); return 0; }, NULL, 0, NULL);
    ASSERT_NE((HANDLE)NULL, cleaner);

    EXPECT_EQ((DWORD)WAIT_TIMEOUT, WaitForSingleObject(cleaner, 200))
        << "cleanup closed the cache file with fills still counted";

    ShimDrainWorkItems();

    EXPECT_EQ((DWORD)WAIT_TIMEOUT, WaitForSingleObject(cleaner, 200))
        << "cleanup closed the cache file under a write still in flight";
    EXPECT_EQ(1u, DiskCacheModelIrps(IRP_MJ_WRITE)) << "a fill queued before cleanup was written after it";

    DiskCacheModelHold(FALSE);
    DiskCacheModelCompleteHeld();

    EXPECT_EQ((DWORD)WAIT_OBJECT_0, WaitForSingleObject(cleaner, 30000));
    CloseHandle(cleaner);

    EXPECT_FALSE(BlorgDiskCacheLive());
    EXPECT_EQ(1u, Totals().DiskCacheFills);
    EXPECT_EQ(1u, Totals().DiskCacheFillFailures);
}

}
