#include <gtest/gtest.h>

#include <algorithm>
#include <cwchar>
#include <memory>
#include <vector>

extern "C" {
#include "SandboxSocket.h"

VOID ShimForceNextCcCopyReadMiss(VOID);

NTSTATUS BlorgVolumeRead(PIRP Irp, PIO_STACK_LOCATION IrpSp);

}

#include "DeviceKindScope.h"

namespace
{

const ULONGLONG kFileSize = 64ull * 1024 * 1024;

#define DELIVER(bytes) \
    { SandboxStepDeliver, (const unsigned char*)(bytes), sizeof(bytes) - 1, STATUS_SUCCESS, TRUE }

#define DELIVER_LATER(bytes) \
    { SandboxStepDeliver, (const unsigned char*)(bytes), sizeof(bytes) - 1, STATUS_SUCCESS, FALSE }

#define CLOSE_STEP \
    { SandboxStepClose, nullptr, 0, STATUS_SUCCESS, TRUE }

class ReadTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        SandboxInitialize();
        global.ReadFairFetches = READ_FAIR_FETCHES;

        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);
        global.VolumeDeviceObject = Volume;

        UNICODE_STRING name = Path(L"\\media\\clip.bin");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&Fcb, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, kFileSize));

        InitializeListHead(&Fcb->Links);

        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&VcbNode, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, Volume, 0));
    }

    void TearDown() override
    {
        global.VolumeDeviceObject = nullptr;

        SandboxDrainCompletions();
        ShimDrainWorkItems();
        BlorgCleanupWskClient();

        for (PIRP irp : Irps)
        {
            if (irp->MdlAddress)
            {
                IoFreeMdl(irp->MdlAddress);
            }
        }

        Irps.clear();

        BlorgFreeFileContext(Fcb, Volume);
        BlorgFreeFileContext(VcbNode, Volume);
        StructsModelDestroyVolume(Volume);

        KmAssertQuiescent("ReadTest teardown");
    }

    void Drain()
    {
        SandboxDrainCompletions();
        ShimDrainWorkItems();
    }

    static UNICODE_STRING Path(const wchar_t* path)
    {
        UNICODE_STRING name;
        name.Buffer = const_cast<PWSTR>(path);
        name.Length = (USHORT)(wcslen(path) * sizeof(wchar_t));
        name.MaximumLength = name.Length;
        return name;
    }

    struct ReadRequest
    {
        FILE_OBJECT FileObject;
        IO_STACK_LOCATION Stack;
        IRP Irp;
        CCB Ccb;
    };

    ReadRequest* PrepareRead(PFCB fcb, ULONG64 offset, ULONG length, ULONG irpFlags,
        UCHAR minorFunction = 0, unsigned char* buffer = nullptr)
    {
        Requests.push_back(std::make_unique<ReadRequest>());
        ReadRequest* req = Requests.back().get();
        memset(req, 0, sizeof(*req));

        req->Ccb.NodeTypeCode = BLORGFS_CCB_SIGNATURE;
        req->Ccb.NodeByteSize = sizeof(CCB);
        ExInitializePushLock(&req->Ccb.CacheMapLock);

        req->FileObject.FsContext = fcb;
        req->FileObject.FsContext2 = &req->Ccb;
        req->FileObject.DeviceObject = Volume;
        req->FileObject.SectionObjectPointer = &fcb->NonPaged->SectionObjectPointers;

        req->Stack.MajorFunction = IRP_MJ_READ;
        req->Stack.MinorFunction = minorFunction;
        req->Stack.FileObject = &req->FileObject;
        req->Stack.DeviceObject = Volume;
        req->Stack.Parameters.Read.Length = length;
        req->Stack.Parameters.Read.ByteOffset.QuadPart = (LONGLONG)offset;

        req->Irp.StackLocation = &req->Stack;
        req->Irp.Flags = irpFlags;

        if (buffer)
        {
            req->Irp.MdlAddress = IoAllocateMdl(buffer, length, FALSE, FALSE, nullptr);
        }

        Irps.push_back(&req->Irp);

        return req;
    }

    unsigned char* NewBuffer(SIZE_T length)
    {
        Buffers.emplace_back(length, 0);
        return Buffers.back().data();
    }

    PDEVICE_OBJECT Volume = nullptr;
    PFCB Fcb = nullptr;
    PFCB VcbNode = nullptr;
    std::vector<std::unique_ptr<ReadRequest>> Requests;
    std::vector<PIRP> Irps;
    std::vector<std::vector<unsigned char>> Buffers;
};

TEST_F(ReadTest, ZeroLengthReadSucceedsImmediatelyWithNoFetch)
{
    ReadRequest* req = PrepareRead(Fcb, 0, 0, IRP_PAGING_IO, 0, NewBuffer(1));

    NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

    EXPECT_EQ(STATUS_SUCCESS, status);
    EXPECT_EQ(0u, req->Irp.IoStatus.Information);
    EXPECT_EQ(0u, SandboxSocketsCreated());
}

TEST_F(ReadTest, WrongNodeTypeReturnsInvalidParameter)
{
    ReadRequest* req = PrepareRead(VcbNode, 0, 4096, IRP_PAGING_IO | IRP_NOCACHE,
        0, NewBuffer(4096));

    NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

    EXPECT_EQ(STATUS_INVALID_PARAMETER, status);
}

TEST_F(ReadTest, ReadingAFolderIsNoValidRequestAsOnNtfs)
{
    PDCB folder = nullptr;
    UNICODE_STRING name = Path(L"\\media");
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateDCB(&folder, (CSHORT)BLORGFS_DCB_SIGNATURE, &name, Volume));
    InitializeListHead(&folder->Links);

    ReadRequest* req = PrepareRead(C_CAST(PFCB, folder), 0, 4096, 0, 0, NewBuffer(4096));

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgRead, Volume, &req->Irp));

    BlorgFreeFileContext(folder, Volume);
}

TEST_F(ReadTest, NonVolumeDeviceObjectReturnsInvalidDeviceRequest)
{
    DEVICE_OBJECT diskDevice;
    memset(&diskDevice, 0, sizeof(diskDevice));

    ScopedDeviceKind asDisk(&global.DiskDeviceObject, &diskDevice);

    ReadRequest* req = PrepareRead(Fcb, 0, 4096, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4096));
    req->Stack.DeviceObject = &diskDevice;
    req->FileObject.DeviceObject = &diskDevice;

    NTSTATUS status = ShimCallDriver(BlorgRead, &diskDevice, &req->Irp);

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, status);
}

TEST_F(ReadTest, NegativeByteOffsetIsRejectedBeforeAnyFetch)
{
    const LONGLONG offsets[] = { -1, -4096, MINLONGLONG };

    for (LONGLONG offset : offsets)
    {
        ReadRequest* req = PrepareRead(Fcb, (ULONG64)offset, 4096,
            IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4096));

        NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

        EXPECT_EQ(STATUS_INVALID_PARAMETER, status) << "offset " << offset;
        EXPECT_EQ(0u, req->Irp.IoStatus.Information) << "offset " << offset;
        EXPECT_EQ(0u, SandboxSocketsCreated()) << "offset " << offset;
    }
}

TEST_F(ReadTest, PagingReadStartingAtEndOfFileReturnsEndOfFile)
{
    ReadRequest* req = PrepareRead(Fcb, kFileSize, 4096, IRP_PAGING_IO | IRP_NOCACHE,
        0, NewBuffer(4096));

    NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

    EXPECT_EQ(STATUS_END_OF_FILE, status);
    EXPECT_EQ(0u, req->Irp.IoStatus.Information);
    EXPECT_EQ(0u, SandboxSocketsCreated())
        << "a read entirely past EOF must never reach the fetch issuer";
}

TEST_F(ReadTest, PagingReadStraddlingEndOfFileIsTrimmedBeforeTheFetch)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 100\r\n\r\n"
                "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    const ULONG length = 8192;
    const ULONG64 offset = kFileSize - 100;

    unsigned char* buffer = NewBuffer(length);
    ReadRequest* req = PrepareRead(Fcb, offset, length, IRP_PAGING_IO | IRP_NOCACHE, 0, buffer);

    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));
    Drain();

    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(100u, req->Irp.IoStatus.Information)
        << "only the 100 bytes before EOF should have been fetched, not the full 8192 requested";
}

TEST_F(ReadTest, UnrepresentableReadEndIsRefusedRatherThanWrapped)
{
    PFCB huge = nullptr;
    UNICODE_STRING name = Path(L"\\media\\huge.bin");

    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateFCB(&huge, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, MAXLONGLONG));
    InitializeListHead(&huge->Links);

    const ULONG length = 4096;
    const ULONG64 offset = MAXLONGLONG - 1024;

    ReadRequest* req = PrepareRead(huge, offset, length, IRP_PAGING_IO | IRP_NOCACHE,
        0, NewBuffer(length));

    NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

    EXPECT_EQ(STATUS_END_OF_FILE, status);
    EXPECT_EQ(0u, req->Irp.IoStatus.Information);
    EXPECT_EQ(0u, SandboxSocketsCreated())
        << "a wrapped end must never reach the fetch issuer as an untrimmed range";

    BlorgFreeFileContext(huge, Volume);
}

TEST_F(ReadTest, UnknownDeviceObjectStillCompletesTheIrp)
{
    DEVICE_OBJECT foreignDevice;
    memset(&foreignDevice, 0, sizeof(foreignDevice));

    PDEVICE_OBJECT savedVolume = global.VolumeDeviceObject;
    PDEVICE_OBJECT savedDisk = global.DiskDeviceObject;
    PDEVICE_OBJECT savedFileSystem = global.FileSystemDeviceObject;
    global.VolumeDeviceObject = nullptr;
    global.DiskDeviceObject = nullptr;
    global.FileSystemDeviceObject = nullptr;

    ReadRequest* req = PrepareRead(Fcb, 0, 4096, IRP_PAGING_IO | IRP_NOCACHE,
        0, NewBuffer(4096));

    NTSTATUS status = ShimCallDriver(BlorgRead, &foreignDevice, &req->Irp);

    global.VolumeDeviceObject = savedVolume;
    global.DiskDeviceObject = savedDisk;
    global.FileSystemDeviceObject = savedFileSystem;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, status);
    EXPECT_EQ(1, req->Irp.CompletionCount)
        << "an unmatched device kind must complete the IRP, not strand it";
}

TEST_F(ReadTest, PagingReadIssuesADirectFetchInline)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    const ULONG length = 4;
    unsigned char* buffer = NewBuffer(length);
    ReadRequest* req = PrepareRead(Fcb, 0, length, IRP_PAGING_IO | IRP_NOCACHE, 0, buffer);

    NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

    ASSERT_EQ(STATUS_PENDING, status);

    Drain();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(length, req->Irp.IoStatus.Information);
    EXPECT_EQ(0, memcmp(buffer, "WXYZ", length))
        << "the fetched body must land in the caller's MDL";
}

TEST_F(ReadTest, FailedDirectFetchCompletesTheIrpWithAFailureStatus)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 16\r\n\r\nAB"),
        CLOSE_STEP
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    const ULONG length = 16;
    ReadRequest* req = PrepareRead(Fcb, 0, length, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(length));

    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));
    Drain();

    EXPECT_FALSE(NT_SUCCESS(req->Irp.IoStatus.Status))
        << "a body truncated before Content-Length must not report success";
    EXPECT_EQ(0u, req->Irp.IoStatus.Information)
        << "a failed fetch must not report a byte count";
}

TEST_F(ReadTest, NonPagingDirectFetchAdvancesFileOffsetAndLeavesTheFlagsAlone)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    const ULONG length = 4;
    ReadRequest* req = PrepareRead(Fcb, 0, length, IRP_NOCACHE, 0, NewBuffer(length));
    req->FileObject.Flags = FO_SYNCHRONOUS_IO;
    req->Irp.Tail.Overlay.DriverContext[0] = (PVOID)(ULONG_PTR)IRP_CONTEXT_FLAG_IN_FSP;

    ASSERT_EQ(STATUS_PENDING, BlorgVolumeRead(&req->Irp, &req->Stack));
    Drain();

    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ((LONGLONG)length, req->FileObject.CurrentByteOffset.QuadPart);
    EXPECT_EQ((ULONG)FO_SYNCHRONOUS_IO, req->FileObject.Flags);
}

TEST_F(ReadTest, CachedReadSucceedsThroughCcCopyReadEx)
{
    const ULONG length = 4096;
    ReadRequest* req = PrepareRead(Fcb, 0, length, 0, 0, NewBuffer(length));

    NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

    EXPECT_EQ(STATUS_SUCCESS, status);
    EXPECT_EQ(0u, SandboxSocketsCreated())
        << "the cached path must never touch the network";
}

TEST_F(ReadTest, CachedReadPastEndOfFileReturnsEndOfFile)
{
    ReadRequest* req = PrepareRead(Fcb, kFileSize, 4096, 0, 0, NewBuffer(4096));

    NTSTATUS status = ShimCallDriver(BlorgRead, Volume, &req->Irp);

    EXPECT_EQ(STATUS_END_OF_FILE, status);
    EXPECT_EQ(0u, req->Irp.IoStatus.Information);
}

TEST_F(ReadTest, OnlyAReadThatFillsABufferIsServed)
{
    for (int minor = 0; minor <= 0xFF; minor++)
    {
        const bool served = 0 == (minor & ~IRP_MN_DPC);
        ReadRequest* cached = PrepareRead(Fcb, 0, 4096, 0, static_cast<UCHAR>(minor), NewBuffer(4096));

        EXPECT_EQ(served ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgRead, Volume, &cached->Irp)) << minor;

        if (!served)
        {
            ReadRequest* uncached = PrepareRead(Fcb, 0, 4096, IRP_NOCACHE, static_cast<UCHAR>(minor), NewBuffer(4096));

            EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgRead, Volume, &uncached->Irp)) << minor;
        }
    }

    EXPECT_EQ(0u, SandboxSocketsCreated());
}

TEST_F(ReadTest, ACachedReadThatMissesIsFinishedByTheCacheManager)
{
    PBLORGFS_STATISTICS stats = BlorgStatisticsForCurrentProcessor();
    const ULONG length = 4096;
    const ULONG64 consumed = Fcb->ReadAheadConsumedBytes;
    const ULONG64 samples = stats->UserReadSamples;
    const ULONG64 posts = stats->FspPosts;
    const ULONG64 async = stats->ReadsCachedAsync;
    const ULONG64 cached = stats->ReadsCached;

    ShimForceNextCcCopyReadMiss();

    ReadRequest* req = PrepareRead(Fcb, 0, length, 0, 0, NewBuffer(length));

    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));
    EXPECT_EQ(0u, req->Irp.CompletionCount);
    EXPECT_EQ(posts, stats->FspPosts);
    EXPECT_EQ(0u, SandboxSocketsCreated());

    ShimDrainWorkItems();

    ASSERT_EQ(1u, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(length, req->Irp.IoStatus.Information);
    EXPECT_EQ(consumed + length, Fcb->ReadAheadConsumedBytes);
    EXPECT_EQ(samples + 1, stats->UserReadSamples);
    EXPECT_EQ(async + 1, stats->ReadsCachedAsync);
    EXPECT_EQ(cached + 1, stats->ReadsCached);
    EXPECT_NE(0, Fcb->ReadIdleLastEndQpc);
}

TEST_F(ReadTest, APendedCachedReadThatFailsReportsTheFailure)
{
    ShimForceNextCcCopyReadMiss();
    ShimForceNextCcAsyncCopyRead(ShimCcAsyncPends, STATUS_IO_TIMEOUT);

    const ULONG64 consumed = Fcb->ReadAheadConsumedBytes;
    ReadRequest* req = PrepareRead(Fcb, 0, 4096, 0, 0, NewBuffer(4096));

    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));
    ShimDrainWorkItems();

    EXPECT_EQ(1u, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_IO_TIMEOUT, req->Irp.IoStatus.Status);
    EXPECT_EQ(consumed, Fcb->ReadAheadConsumedBytes);
}

TEST_F(ReadTest, ACachedReadTheCacheManagerRefusesIsFetchedRatherThanWaitedFor)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    PBLORGFS_STATISTICS stats = BlorgStatisticsForCurrentProcessor();
    const ULONG64 reads = stats->UserFileReads;
    const ULONG64 cached = stats->ReadsCached;
    unsigned char* buffer = NewBuffer(4);

    ShimForceNextCcCopyReadMiss();
    ShimForceNextCcAsyncCopyRead(ShimCcAsyncRefuses, STATUS_SUCCESS);
    ReadRequest* refused = PrepareRead(Fcb, 0, 4, 0, 0, buffer);
    ASSERT_EQ(STATUS_PENDING, BlorgFsdPostRequest(&refused->Irp));
    ShimDrainWorkItems();
    EXPECT_EQ(0u, refused->Irp.CompletionCount) << "the worker finished the read itself, by waiting for it";

    Drain();

    EXPECT_EQ(1u, refused->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, refused->Irp.IoStatus.Status);
    EXPECT_EQ(4u, refused->Irp.IoStatus.Information);
    EXPECT_EQ(0, memcmp(buffer, "WXYZ", 4));
    EXPECT_EQ(reads + 1, stats->UserFileReads);
    EXPECT_EQ(cached, stats->ReadsCached);
}

TEST_F(ReadTest, ACachedReadTheCacheManagerRaisesOnIsCompletedInline)
{
    ShimForceNextCcCopyReadMiss();
    ShimForceNextCcAsyncCopyRead(ShimCcAsyncRaises, STATUS_ACCESS_VIOLATION);
    ReadRequest* raised = PrepareRead(Fcb, 0, 4096, 0, 0, NewBuffer(4096));
    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &raised->Irp));
    EXPECT_EQ(1u, raised->Irp.CompletionCount);
    EXPECT_EQ(C_CAST(NTSTATUS, STATUS_ACCESS_VIOLATION), raised->Irp.IoStatus.Status);

    EXPECT_EQ(0u, ShimDrainWorkItems());
}

TEST_F(ReadTest, ASynchronousCachedReadWaitsOnlyOnItsCallersThread)
{
    PBLORGFS_STATISTICS stats = BlorgStatisticsForCurrentProcessor();
    const ULONG64 async = stats->ReadsCachedAsync;

    ShimForceNextCcCopyReadMiss();

    ReadRequest* own = PrepareRead(Fcb, 0, 4096, 0, 0, NewBuffer(4096));
    own->Irp.Flags |= IRP_SYNCHRONOUS_API;
    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgRead, Volume, &own->Irp));
    EXPECT_EQ(async, stats->ReadsCachedAsync);

    ReadRequest* posted = PrepareRead(Fcb, 0, 4096, 0, 0, NewBuffer(4096));
    posted->Irp.Flags |= IRP_SYNCHRONOUS_API;
    posted->Irp.Tail.Overlay.DriverContext[0] = C_CAST(PVOID, C_CAST(ULONG_PTR, IRP_CONTEXT_FLAG_WAIT));
    ASSERT_EQ(STATUS_PENDING, BlorgFsdPostRequest(&posted->Irp));
    ShimDrainWorkItems();

    EXPECT_EQ(1u, posted->Irp.CompletionCount);
    EXPECT_EQ(async + 1, stats->ReadsCachedAsync) << "the miss was still armed, and the worker waited it out";
}

TEST_F(ReadTest, DirectFetchThatFailsToIssueSettlesItsOwnAccounting)
{
    BlorgStatisticsReset();

    ReadRequest* req = PrepareRead(Fcb, 0, 4096, IRP_PAGING_IO | IRP_NOCACHE, 0, nullptr);

    ASSERT_EQ(nullptr, req->Irp.MdlAddress)
        << "this test needs the issue to fail synchronously, which a null MDL guarantees";

    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));
    ASSERT_EQ(1u, req->Irp.CompletionCount);
    ASSERT_FALSE(NT_SUCCESS(req->Irp.IoStatus.Status))
        << "a null target MDL must be refused by the client, not issued";

    Drain();

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(0, response.FetchesActive)
        << "in-flight was left raised for a fetch that never went out and never will";

    EXPECT_EQ(response.Totals.FetchesIssued, response.Totals.FetchesCompleted + response.Totals.FetchesFailed)
        << "every issued fetch must terminate as completed or failed";
}

class ReadFairTest : public ReadTest
{
protected:
    void SetUp() override
    {
        ReadTest::SetUp();

        UNICODE_STRING name = Path(L"\\media\\copy.bin");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&CopyFcb, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, kFileSize));
        InitializeListHead(&CopyFcb->Links);

        global.ReadFairBudget = 4;
        BlorgStatisticsReset();
    }

    void TearDown() override
    {
        IoSetTopLevelIrp(nullptr);
        Settle();
        global.ReadFairBudget = 0;
        BlorgFreeFileContext(CopyFcb, Volume);
        ReadTest::TearDown();
    }

    ReadRequest* ReadAhead(PFCB fcb, unsigned char* buffer)
    {
        ReadRequest* req = PrepareRead(fcb, 0, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, buffer);

        IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP));
        EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));
        IoSetTopLevelIrp(nullptr);

        return req;
    }

    void Settle()
    {
        do
        {
            SandboxDrainCompletions();
        } while (ShimDrainWorkItems() > 0);
    }

    ULONG64 Held()
    {
        BLORGFS_STATISTICS_RESPONSE response;
        BlorgStatisticsQuery(&response);
        return response.Totals.ReadsHeld;
    }

    ULONG OnTheLink()
    {
        BLORGFS_STATISTICS_RESPONSE response;
        BlorgStatisticsQuery(&response);
        return C_CAST(ULONG, response.FetchesActive);
    }

    VOID Fault(ULONG Count)
    {
        static const SANDBOX_STEP script[] =
        {
            DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
        };
        SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

        for (ULONG i = 0; i < Count; i++)
        {
            ReadRequest* fault = PrepareRead(Fcb, i * 4ull, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
            EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));
        }
    }

    PFCB CopyFcb = nullptr;
};

TEST_F(ReadFairTest, ReadAheadPastTheBudgetWaitsThenIssues)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char* secondBuffer = NewBuffer(4);

    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* second = ReadAhead(CopyFcb, secondBuffer);

    EXPECT_EQ(1u, SandboxSocketsCreated())
        << "read-ahead past the budget went to the network";
    EXPECT_EQ(1ull, Held());
    EXPECT_EQ(0, second->Irp.CompletionCount);

    Settle();

    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(1, second->Irp.CompletionCount)
        << "the first fetch's completion never released the held read";
    EXPECT_EQ(STATUS_SUCCESS, second->Irp.IoStatus.Status);
    EXPECT_EQ(4u, second->Irp.IoStatus.Information);
    EXPECT_EQ(0, memcmp(secondBuffer, "WXYZ", 4))
        << "the released read must fetch the range it was held with";

    global.ReadFairBudget = 8;

    ReadRequest* afterFirst = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* afterSecond = ReadAhead(CopyFcb, NewBuffer(4));

    EXPECT_EQ(1ull, Held())
        << "bytes were left counted in flight with nothing on the link";

    Settle();

    EXPECT_EQ(1, afterFirst->Irp.CompletionCount);
    EXPECT_EQ(1, afterSecond->Irp.CompletionCount);
}

TEST_F(ReadFairTest, AResetCountsWhatIsOnTheLinkInTheWindowItStarts)
{
    Fault(2);
    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    ASSERT_EQ(3u, OnTheLink());

    BlorgStatisticsReset();

    EXPECT_EQ(3u, OnTheLink());

    Settle();

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(0, response.FetchesActive);
    EXPECT_EQ(3u, response.Totals.FetchesIssued);
    EXPECT_EQ(3u, response.Totals.FetchesCompleted + response.Totals.FetchesFailed);
}

TEST_F(ReadFairTest, AHeldReadIsSentByTheCompletionThatReleasesIt)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ"),
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* held = PrepareRead(CopyFcb, kFileSize - 4, 8, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(8));

    IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &held->Irp));
    IoSetTopLevelIrp(nullptr);
    ASSERT_EQ(1ull, Held());

    SandboxDrainCompletions();
    SandboxDrainCompletions();

    EXPECT_EQ(0u, ShimPendingWorkItems());
    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(1, held->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, held->Irp.IoStatus.Status);
    EXPECT_EQ(4u, held->Irp.IoStatus.Information);
    EXPECT_EQ(1u, SandboxSocketsCreated()) << "the finished fetch's connection was not reused";
}

TEST_F(ReadFairTest, AHeldReadReleasedWithNoConnectionPooledStillGoesOut)
{
    static const SANDBOX_STEP failing[] =
    {
        { SandboxStepFail, nullptr, 0, STATUS_CONNECTION_RESET, FALSE }
    };
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };

    SandboxSetPeerScript(failing, RTL_NUMBER_OF(failing));
    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    ReadRequest* held = ReadAhead(CopyFcb, NewBuffer(4));
    ASSERT_EQ(1ull, Held());

    SandboxDrainCompletions();

    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(STATUS_CONNECTION_RESET, first->Irp.IoStatus.Status);
    EXPECT_EQ(1u, ShimPendingWorkItems());

    Settle();

    EXPECT_EQ(1, held->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, held->Irp.IoStatus.Status);
    EXPECT_EQ(2u, SandboxSocketsCreated());
}

TEST_F(ReadFairTest, AHeldReadReleasedOnAShortStackGoesThroughAWorker)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ"),
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* held = ReadAhead(CopyFcb, NewBuffer(4));
    ASSERT_EQ(1ull, Held());

    ShimSetRemainingStack((PAGE_SIZE * 3) - 1);
    SandboxDrainCompletions();
    SandboxDrainCompletions();
    ShimSetRemainingStack(PAGE_SIZE * 6);

    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(0, held->Irp.CompletionCount);
    EXPECT_EQ(1u, ShimPendingWorkItems());

    Settle();

    EXPECT_EQ(1, held->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, held->Irp.IoStatus.Status);
}

TEST_F(ReadFairTest, ReadAheadThatFailsToIssueGivesItsBytesBack)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    global.ReadFairBudget = 8;

    ReadRequest* failed = PrepareRead(CopyFcb, 0, 4, IRP_PAGING_IO | IRP_NOCACHE);

    IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP));
    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &failed->Irp));
    IoSetTopLevelIrp(nullptr);
    ASSERT_EQ(1u, failed->Irp.CompletionCount) << "this read was to fail to issue";

    ReadRequest* first = ReadAhead(Fcb, NewBuffer(4));
    ReadRequest* second = ReadAhead(Fcb, NewBuffer(4));

    EXPECT_EQ(0ull, Held())
        << "a read that never reached the link was left counted in flight";

    Settle();

    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(1, second->Irp.CompletionCount);
}

TEST_F(ReadFairTest, HeldReadThatFailsToIssueCompletesAndGivesItsBytesBack)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* held = ReadAhead(CopyFcb, nullptr);

    ASSERT_EQ(1ull, Held());

    Settle();

    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(1, held->Irp.CompletionCount)
        << "a released read that failed to issue was never completed";
    EXPECT_FALSE(NT_SUCCESS(held->Irp.IoStatus.Status));

    global.ReadFairBudget = 8;

    ReadRequest* afterFirst = ReadAhead(Fcb, NewBuffer(4));
    ReadRequest* afterSecond = ReadAhead(Fcb, NewBuffer(4));

    EXPECT_EQ(1ull, Held())
        << "the failed read's bytes were left counted in flight";

    Settle();

    EXPECT_EQ(1, afterFirst->Irp.CompletionCount);
    EXPECT_EQ(1, afterSecond->Irp.CompletionCount);
}

TEST_F(ReadFairTest, AReaderThatHasFetchedLessGoesAheadOfAQueuedCopy)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    global.ReadFairBudget = 8;

    ReadRequest* playerFirst = ReadAhead(Fcb, NewBuffer(4));
    ReadRequest* copyFirst = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* copySecond = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* copyThird = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* player = ReadAhead(Fcb, NewBuffer(4));

    ASSERT_EQ(2u, SandboxSocketsCreated());
    ASSERT_EQ(3ull, Held());

    SandboxDrainCompletions();
    ASSERT_EQ(1, playerFirst->Irp.CompletionCount);
    ASSERT_EQ(1, copyFirst->Irp.CompletionCount);
    ShimDrainWorkItems();
    SandboxDrainCompletions();

    EXPECT_EQ(1, copySecond->Irp.CompletionCount);
    EXPECT_EQ(1, player->Irp.CompletionCount)
        << "the copy's queued read went ahead of a player that had fetched less";
    EXPECT_EQ(0, copyThird->Irp.CompletionCount);

    Settle();

    EXPECT_EQ(1, copyThird->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, copyThird->Irp.IoStatus.Status);
}

TEST_F(ReadFairTest, AFileWithNothingInFlightIsNeverHeld)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    ReadRequest* copy = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* player = ReadAhead(Fcb, NewBuffer(4));

    EXPECT_EQ(2u, SandboxSocketsCreated())
        << "the player's only read-ahead waited behind a copy past the budget";
    EXPECT_EQ(0ull, Held());

    Settle();

    EXPECT_EQ(1, copy->Irp.CompletionCount);
    EXPECT_EQ(1, player->Irp.CompletionCount);
}

TEST_F(ReadFairTest, ReadAheadUnderTheBudgetIsIssuedAtOnce)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    global.ReadFairBudget = 8;

    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* second = ReadAhead(Fcb, NewBuffer(4));

    EXPECT_EQ(2u, SandboxSocketsCreated());
    EXPECT_EQ(0ull, Held());

    Settle();

    EXPECT_EQ(1, first->Irp.CompletionCount);
    EXPECT_EQ(1, second->Irp.CompletionCount);
}

TEST_F(ReadFairTest, DemandFaultIsNeverHeld)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    ReadRequest* readAhead = ReadAhead(CopyFcb, NewBuffer(4));

    ReadRequest* fault = PrepareRead(CopyFcb, 0, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));

    EXPECT_EQ(2u, SandboxSocketsCreated())
        << "a fault with an application blocked on it was held behind read-ahead";
    EXPECT_EQ(0ull, Held());

    Settle();

    EXPECT_EQ(1, readAhead->Irp.CompletionCount);
    EXPECT_EQ(1, fault->Irp.CompletionCount);
}

TEST_F(ReadFairTest, AFileWhoseLastFetchSettlesGetsItsHeldReadPastTheBudget)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    static const SANDBOX_STEP stalled[] =
    {
        { SandboxStepStall, nullptr, 0, STATUS_SUCCESS, FALSE },
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char* heldBuffer = NewBuffer(4);

    ReadRequest* first = ReadAhead(CopyFcb, NewBuffer(4));
    ReadRequest* held = ReadAhead(CopyFcb, heldBuffer);

    ASSERT_EQ(1ull, Held());

    SandboxSetPeerScript(stalled, RTL_NUMBER_OF(stalled));

    ReadRequest* fault = PrepareRead(Fcb, 0, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    SandboxDrainCompletions();
    ASSERT_EQ(1, first->Irp.CompletionCount);
    ShimDrainWorkItems();
    SandboxDrainCompletions();

    EXPECT_EQ(1, held->Irp.CompletionCount)
        << "a file with nothing in flight was left held while another file's fault kept the link past the budget";
    EXPECT_EQ(STATUS_SUCCESS, held->Irp.IoStatus.Status);
    EXPECT_EQ(0, memcmp(heldBuffer, "WXYZ", 4));
    EXPECT_EQ(0, fault->Irp.CompletionCount);

    SandboxResumeStalled();
    Settle();

    EXPECT_EQ(1, fault->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, fault->Irp.IoStatus.Status);
}

TEST_F(ReadFairTest, DemandPastTheFetchLimitWaitsForAFetchToSettle)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    std::vector<ReadRequest*> faults;

    for (ULONG i = 0; i <= READ_FAIR_FETCHES; i++)
    {
        ReadRequest* fault = PrepareRead(Fcb, i * 4ull, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
        ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));
        faults.push_back(fault);
    }

    EXPECT_EQ(C_CAST(ULONG, READ_FAIR_FETCHES), SandboxSocketsCreated())
        << "a fault past the fetch limit went to the network";
    EXPECT_EQ(0ull, Held())
        << "a fault waiting for the fetch limit was counted as held read-ahead";

    Settle();

    for (ReadRequest* fault : faults)
    {
        EXPECT_EQ(1, fault->Irp.CompletionCount);
        EXPECT_EQ(STATUS_SUCCESS, fault->Irp.IoStatus.Status);
        EXPECT_EQ(4u, fault->Irp.IoStatus.Information);
    }
}

TEST_F(ReadFairTest, DemandPastTheFetchLimitWithoutAWorkItemFailsRatherThanGoingOut)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    std::vector<ReadRequest*> faults;

    for (ULONG i = 0; i < READ_FAIR_FETCHES; i++)
    {
        ReadRequest* fault = PrepareRead(Fcb, i * 4ull, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
        ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));
        faults.push_back(fault);
    }

    ShimFailNextWorkItem();

    ReadRequest* over = PrepareRead(Fcb, READ_FAIR_FETCHES * 4ull, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));

    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &over->Irp));
    EXPECT_EQ(1, over->Irp.CompletionCount);
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, over->Irp.IoStatus.Status);
    EXPECT_EQ(C_CAST(ULONG, READ_FAIR_FETCHES), SandboxSocketsCreated())
        << "a fault with nothing to wait on went to the network past the fetch limit";

    Settle();

    for (ReadRequest* fault : faults)
    {
        EXPECT_EQ(1, fault->Irp.CompletionCount);
        EXPECT_EQ(STATUS_SUCCESS, fault->Irp.IoStatus.Status);
    }
}

TEST_F(ReadFairTest, OneFileAtTheFetchLimitDoesNotHoldAnother)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    Fault(READ_FAIR_FETCHES + 1);
    ASSERT_EQ(C_CAST(ULONG, READ_FAIR_FETCHES), SandboxSocketsCreated());

    ReadRequest* player = ReadAhead(CopyFcb, NewBuffer(4));

    EXPECT_EQ(READ_FAIR_FETCHES + 1u, SandboxSocketsCreated())
        << "the player's only read waited behind another file's";

    Settle();

    EXPECT_EQ(1, player->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, player->Irp.IoStatus.Status);
}

TEST_F(ReadFairTest, WaitingFetchesTakeFairTurnsAtTheLimit)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    static const SANDBOX_STEP stalled[] =
    {
        { SandboxStepStall, nullptr, 0, STATUS_SUCCESS, FALSE },
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };

    global.ReadFairBudget = 1024;

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    ReadRequest* quick = ReadAhead(CopyFcb, NewBuffer(4));

    SandboxSetPeerScript(stalled, RTL_NUMBER_OF(stalled));
    ReadAhead(CopyFcb, NewBuffer(4));

    for (ULONG i = 0; i < READ_FAIR_FETCHES - 2; i++)
    {
        ReadRequest* fault = PrepareRead(Fcb, i * 4ull, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
        ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));
    }

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    ASSERT_EQ(C_CAST(ULONG, READ_FAIR_FETCHES), OnTheLink());

    ReadRequest* waiting = PrepareRead(Fcb, 0, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &waiting->Irp));

    ReadRequest* readAhead = ReadAhead(CopyFcb, NewBuffer(4));
    ASSERT_EQ(C_CAST(ULONG, READ_FAIR_FETCHES), OnTheLink());

    SandboxDrainCompletions();
    ASSERT_EQ(1, quick->Irp.CompletionCount);
    ASSERT_EQ(0, waiting->Irp.CompletionCount);
    ShimDrainWorkItems();
    SandboxDrainAcquires();
    SandboxCompleteOne();

    EXPECT_EQ(1, readAhead->Irp.CompletionCount);
    EXPECT_EQ(0, waiting->Irp.CompletionCount)
        << "the busy file's fault went ahead of a file that had fetched less";

    SandboxResumeStalled();
    Settle();

    EXPECT_EQ(1, waiting->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, waiting->Irp.IoStatus.Status);
}

TEST_F(ReadFairTest, DemandDoesNotQueueBehindAnotherFilesFaults)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    static const SANDBOX_STEP stalled[] =
    {
        { SandboxStepStall, nullptr, 0, STATUS_SUCCESS, FALSE },
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };

    std::vector<ReadRequest*> faults;

    SandboxSetPeerScript(stalled, RTL_NUMBER_OF(stalled));

    for (ULONG i = 0; i < READ_FAIR_FETCHES + 2; i++)
    {
        ReadRequest* fault = PrepareRead(Fcb, i * 4ull, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
        ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));
        faults.push_back(fault);
    }

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    ReadRequest* first = PrepareRead(CopyFcb, 0, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
    ReadRequest* second = PrepareRead(CopyFcb, 4, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &first->Irp));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &second->Irp));
    ASSERT_EQ(READ_FAIR_FETCHES + 1u, OnTheLink());

    SandboxDrainCompletions();
    ASSERT_EQ(1, first->Irp.CompletionCount);
    ShimDrainWorkItems();
    SandboxDrainCompletions();

    EXPECT_EQ(1, second->Irp.CompletionCount)
        << "a file with nothing in flight waited behind another file's faults";
    EXPECT_EQ(STATUS_SUCCESS, second->Irp.IoStatus.Status);

    SandboxResumeStalled();
    Settle();

    for (ReadRequest* fault : faults)
    {
        EXPECT_EQ(1, fault->Irp.CompletionCount);
        EXPECT_EQ(STATUS_SUCCESS, fault->Irp.IoStatus.Status);
    }
}

TEST_F(ReadFairTest, FirstFetchesStopAtTheMost)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    PFCB files[READ_FAIR_MAX_FETCHES + 1] = {};
    std::vector<ReadRequest*> reads;

    for (PFCB& file : files)
    {
        UNICODE_STRING name = Path(L"\\media\\small.bin");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&file, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, kFileSize));
        InitializeListHead(&file->Links);
        reads.push_back(ReadAhead(file, NewBuffer(4)));
    }

    EXPECT_EQ(C_CAST(ULONG, READ_FAIR_MAX_FETCHES), OnTheLink());

    Settle();

    for (ReadRequest* read : reads)
    {
        EXPECT_EQ(1, read->Irp.CompletionCount);
    }

    for (PFCB file : files)
    {
        BlorgFreeFileContext(file, Volume);
    }
}

TEST_F(ReadFairTest, TheFetchLimitIsTheOneConfigured)
{
    for (ULONG limit : { 1ul, C_CAST(ULONG, READ_FAIR_MAX_FETCHES) })
    {
        global.ReadFairFetches = limit;
        Fault(limit + 1);

        EXPECT_EQ(limit, OnTheLink());

        Settle();
    }
}

TEST_F(ReadTest, FastIoGateAllowsOnlyFileReads)
{
    FILE_OBJECT file = {};
    LARGE_INTEGER offset = {};
    IO_STATUS_BLOCK status = {};

    file.FsContext = Fcb;
    EXPECT_TRUE(BlorgFastIoCheckIfPossible(&file, &offset, 4, TRUE, 0, TRUE, &status, Volume));
    EXPECT_FALSE(BlorgFastIoCheckIfPossible(&file, &offset, 4, TRUE, 0, FALSE, &status, Volume));

    file.FsContext = VcbNode;
    EXPECT_FALSE(BlorgFastIoCheckIfPossible(&file, &offset, 4, TRUE, 0, TRUE, &status, Volume));
    EXPECT_FALSE(BlorgFastIoCheckIfPossible(&file, &offset, 4, TRUE, 0, FALSE, &status, Volume));
}

TEST_F(ReadTest, CacheManagerCallbacksBalanceResourcesAndTopLevelIrp)
{
    KeEnterCriticalRegion();

    EXPECT_TRUE(BlorgAcquireNodeForLazyWrite(Fcb, TRUE));
    EXPECT_EQ(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP), IoGetTopLevelIrp());
    BlorgReleaseNodeFromLazyWrite(Fcb);
    EXPECT_EQ(nullptr, IoGetTopLevelIrp());

    EXPECT_TRUE(BlorgAcquireNodeForReadAhead(Fcb, TRUE));
    EXPECT_EQ(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP), IoGetTopLevelIrp());
    BlorgReleaseNodeFromReadAhead(Fcb);
    EXPECT_EQ(nullptr, IoGetTopLevelIrp());

    KeLeaveCriticalRegion();
}

TEST_F(ReadTest, FastIoReadCountsOnlyHandledReads)
{
    FILE_OBJECT& file = PrepareRead(Fcb, 0, 0, 0)->FileObject;
    LARGE_INTEGER offset = {};
    IO_STATUS_BLOCK status = {};
    unsigned char buffer[64] = {};

    file.PrivateCacheMap = &file;

    const ULONG64 samples = BlorgStatisticsForCurrentProcessor()->UserReadSamples;
    const ULONG64 consumed = Fcb->ReadAheadConsumedBytes;

    ShimSetNextCcCopyReadInformation(sizeof(buffer));
    EXPECT_TRUE(BlorgFastIoRead(&file, &offset, sizeof(buffer), TRUE, 0, buffer, &status, Volume));
    EXPECT_EQ(STATUS_SUCCESS, status.Status);
    EXPECT_EQ(sizeof(buffer), status.Information);
    EXPECT_EQ(samples + 1, BlorgStatisticsForCurrentProcessor()->UserReadSamples);
    EXPECT_EQ(consumed + sizeof(buffer), Fcb->ReadAheadConsumedBytes);

    const LONG64 completed = Fcb->ReadIdleLastEndQpc;
    EXPECT_NE(0, completed);

    ShimForceNextCcCopyReadMiss();
    EXPECT_FALSE(BlorgFastIoRead(&file, &offset, sizeof(buffer), FALSE, 0, buffer, &status, Volume));
    EXPECT_EQ(samples + 1, BlorgStatisticsForCurrentProcessor()->UserReadSamples);
    EXPECT_EQ(consumed + sizeof(buffer), Fcb->ReadAheadConsumedBytes);
    EXPECT_EQ(completed, Fcb->ReadIdleLastEndQpc);
}

struct LockRequest
{
    IO_STACK_LOCATION Stack;
    IRP Irp;
    LARGE_INTEGER Length;
};

void PrepareLock(LockRequest* request, PFILE_OBJECT file, UCHAR minor, UCHAR flags, LONGLONG start, LONGLONG length)
{
    memset(request, 0, sizeof(*request));

    request->Length.QuadPart = length;
    request->Stack.MajorFunction = IRP_MJ_LOCK_CONTROL;
    request->Stack.MinorFunction = minor;
    request->Stack.Flags = flags;
    request->Stack.FileObject = file;
    request->Stack.DeviceObject = file->DeviceObject;
    request->Stack.Parameters.LockControl.ByteOffset.QuadPart = start;
    request->Stack.Parameters.LockControl.Length = &request->Length;
    request->Irp.StackLocation = &request->Stack;
}

NTSTATUS LockRange(PFILE_OBJECT file, UCHAR minor, UCHAR flags, LONGLONG start, LONGLONG length)
{
    LockRequest request;
    PrepareLock(&request, file, minor, flags, start, length);

    const NTSTATUS status = ShimCallDriver(BlorgLockControl, file->DeviceObject, &request.Irp);
    EXPECT_EQ(1u, request.Irp.CompletionCount);

    return status;
}

TEST_F(ReadTest, ALockedRangeIsClosedToOtherHandlesHoweverTheyRead)
{
    ReadRequest* theirs = PrepareRead(Fcb, 4, 16, 0);
    PFILE_OBJECT owner = &PrepareRead(Fcb, 0, 0, 0)->FileObject;
    PFILE_OBJECT other = &theirs->FileObject;
    LARGE_INTEGER offset = {};
    IO_STATUS_BLOCK status = {};
    unsigned char buffer[16] = {};

    owner->PrivateCacheMap = owner;
    other->PrivateCacheMap = other;
    Fcb->Header.IsFastIoPossible = FastIoIsPossible;

    EXPECT_EQ(STATUS_SUCCESS, LockRange(owner, IRP_MN_LOCK, SL_EXCLUSIVE_LOCK, 0, 8));
    EXPECT_EQ(FastIoIsQuestionable, Fcb->Header.IsFastIoPossible);
    EXPECT_EQ(STATUS_LOCK_NOT_GRANTED, LockRange(other, IRP_MN_LOCK, 0, 4, 8));

    EXPECT_TRUE(BlorgFastIoRead(owner, &offset, sizeof(buffer), TRUE, 0, buffer, &status, Volume));
    EXPECT_FALSE(BlorgFastIoRead(other, &offset, sizeof(buffer), TRUE, 0, buffer, &status, Volume));
    EXPECT_EQ(STATUS_FILE_LOCK_CONFLICT, ShimCallDriver(BlorgRead, Volume, &theirs->Irp));

    offset.QuadPart = 8;
    EXPECT_TRUE(BlorgFastIoRead(other, &offset, sizeof(buffer), TRUE, 0, buffer, &status, Volume));

    EXPECT_EQ(STATUS_RANGE_NOT_LOCKED, LockRange(other, IRP_MN_UNLOCK_SINGLE, 0, 0, 8));
    EXPECT_EQ(STATUS_SUCCESS, LockRange(owner, IRP_MN_UNLOCK_SINGLE, 0, 0, 8));
    EXPECT_EQ(FastIoIsPossible, Fcb->Header.IsFastIoPossible);

    offset.QuadPart = 0;
    EXPECT_TRUE(BlorgFastIoRead(other, &offset, sizeof(buffer), TRUE, 0, buffer, &status, Volume));
}

TEST_F(ReadTest, ALockWaitsForAnOplockToBreakAndIsFinishedOnce)
{
    PFILE_OBJECT file = &PrepareRead(Fcb, 0, 0, 0)->FileObject;
    LockRequest request;
    PrepareLock(&request, file, IRP_MN_LOCK, SL_EXCLUSIVE_LOCK, 0, 8);

    ShimForceNextOplockCheck(STATUS_PENDING);
    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgLockControl, Volume, &request.Irp));
    EXPECT_EQ(0u, request.Irp.CompletionCount);

    ShimAcknowledgeOplockBreak();
    ShimDrainWorkItems();

    EXPECT_EQ(1u, request.Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, request.Irp.IoStatus.Status);
    EXPECT_EQ(FastIoIsQuestionable, Fcb->Header.IsFastIoPossible);

    ShimForceNextOplockCheck(STATUS_CANCELLED);
    EXPECT_EQ(STATUS_CANCELLED, LockRange(file, IRP_MN_UNLOCK_SINGLE, 0, 0, 8));
    EXPECT_EQ(STATUS_SUCCESS, LockRange(file, IRP_MN_UNLOCK_SINGLE, 0, 0, 8));
}

TEST_F(ReadTest, OnlyAFileCanBeLocked)
{
    PFILE_OBJECT file = &PrepareRead(VcbNode, 0, 0, 0)->FileObject;
    DEVICE_OBJECT disk = {};
    ScopedDeviceKind asDisk(&global.DiskDeviceObject, &disk);

    EXPECT_EQ(STATUS_INVALID_PARAMETER, LockRange(file, IRP_MN_LOCK, 0, 0, 8));

    file->DeviceObject = &disk;
    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, LockRange(file, IRP_MN_LOCK, 0, 0, 8));
}

TEST_F(ReadTest, ANonPagingUncachedReadLocksItsBufferAndIssuesInline)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    const ULONG length = 4;
    unsigned char* buffer = NewBuffer(length);
    ReadRequest* req = PrepareRead(Fcb, 0, length, IRP_NOCACHE);
    req->Irp.UserBuffer = buffer;
    req->FileObject.Flags = FO_SYNCHRONOUS_IO;

    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &req->Irp));

    Drain();

    EXPECT_EQ(1, req->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, req->Irp.IoStatus.Status);
    EXPECT_EQ(length, req->Irp.IoStatus.Information);
    EXPECT_EQ(0, memcmp(buffer, "WXYZ", length)) << "the body must land in the caller's own buffer";
    EXPECT_EQ((LONGLONG)length, req->FileObject.CurrentByteOffset.QuadPart);
    ASSERT_NE(nullptr, req->Irp.MdlAddress) << "the user buffer was never locked";
    EXPECT_TRUE(req->Irp.MdlAddress->Locked);

    ShimReleaseIrpMdl(&req->Irp);
}

class ReadAheadHandleTest : public ReadTest
{
protected:
    void SetUp() override
    {
        ReadTest::SetUp();

        SavedGranularity = global.ReadAheadGranularity;
        SavedMaxGranularity = global.ReadAheadMaxGranularity;
        SavedAdapt = global.ReadAheadAdapt;
        SavedSlackGrowth = global.ReadAheadSlackGrowth;

        global.ReadAheadGranularity = READ_AHEAD_GRANULARITY;
        global.ReadAheadMaxGranularity = READ_AHEAD_MAX_GRANULARITY;
        global.ReadAheadAdapt = TRUE;
        global.ReadAheadSlackGrowth = TRUE;

        ShimReadAheadGranularityReset();
    }

    void TearDown() override
    {
        global.ReadAheadGranularity = SavedGranularity;
        global.ReadAheadMaxGranularity = SavedMaxGranularity;
        global.ReadAheadAdapt = SavedAdapt;
        global.ReadAheadSlackGrowth = SavedSlackGrowth;

        ShimReadAheadGranularityReset();

        ReadTest::TearDown();
    }

    ReadRequest* OpenHandle()
    {
        ReadRequest* req = PrepareRead(Fcb, 0, 4096, 0, 0, NewBuffer(4096));

        EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgRead, Volume, &req->Irp));

        return req;
    }

    void CloseWindow(PFILE_OBJECT File, ULONG Granule, ULONG64 Fetched)
    {
        const ULONG window = (2 * Granule > 256 * 1024) ? (2 * Granule) : (256 * 1024);
        LARGE_INTEGER offset = {};
        IO_STATUS_BLOCK status = {};
        unsigned char buffer[16] = {};

        Fcb->ReadAheadConsumedBytes = 0;
        Fcb->ReadAheadFetchedBytes = Fetched;
        Fcb->ReadIdleLastEndQpc = 0;

        ShimSetNextCcCopyReadInformation(window);
        EXPECT_TRUE(BlorgFastIoRead(File, &offset, window, TRUE, 0, buffer, &status, Volume));
    }

    void GrowWindow(PFILE_OBJECT File, ULONG Granule)
    {
        Fcb->ReadMaxPagingBytes = Granule;
        Fcb->Streams[Fcb->ReadLastStreamIndex].Streak = 16;
        Fcb->ReadIdleTicks = 1;
        Fcb->ReadBusyTicks = 1000;

        CloseWindow(File, Granule, 0);
    }

    void ShrinkWindow(PFILE_OBJECT File, ULONG Granule)
    {
        const ULONG64 window = (2 * Granule > 256 * 1024) ? (2 * Granule) : (256 * 1024);

        Fcb->ReadMaxPagingBytes = 0;
        Fcb->ReadIdleTicks = 0;
        Fcb->ReadBusyTicks = 0;

        CloseWindow(File, Granule, window * 8);
    }

    void GrowToCeiling(PFILE_OBJECT File)
    {
        for (ULONG granule = READ_AHEAD_GRANULARITY; granule < READ_AHEAD_MAX_GRANULARITY; granule *= 2)
        {
            GrowWindow(File, granule);
            GrowWindow(File, granule);
            ASSERT_EQ(granule * 2, ShimReadAheadGranularity(File))
                << "two agreeing grow votes double the granule";
        }
    }

    ULONG SavedGranularity = 0;
    ULONG SavedMaxGranularity = 0;
    BOOLEAN SavedAdapt = FALSE;
    BOOLEAN SavedSlackGrowth = FALSE;
};

TEST_F(ReadAheadHandleTest, ASecondHandleLeavesTheFirstHandlesGrownGranuleAlone)
{
    ReadRequest* copy = OpenHandle();
    ASSERT_EQ(READ_AHEAD_GRANULARITY, ShimReadAheadGranularity(&copy->FileObject));

    GrowToCeiling(&copy->FileObject);
    ASSERT_EQ(READ_AHEAD_MAX_GRANULARITY, ShimReadAheadGranularity(&copy->FileObject));

    ReadRequest* player = OpenHandle();
    EXPECT_EQ(READ_AHEAD_GRANULARITY, ShimReadAheadGranularity(&player->FileObject));

    GrowWindow(&copy->FileObject, READ_AHEAD_MAX_GRANULARITY);
    GrowWindow(&copy->FileObject, READ_AHEAD_MAX_GRANULARITY);

    EXPECT_EQ(READ_AHEAD_MAX_GRANULARITY, ShimReadAheadGranularity(&copy->FileObject))
        << "the copy's grow vote doubled the granule the player's first read set, not its own";
    EXPECT_EQ(READ_AHEAD_GRANULARITY, ShimReadAheadGranularity(&player->FileObject));
}

TEST_F(ReadAheadHandleTest, AShrinkVotedOnOneHandleHalvesThatHandlesOwnGranule)
{
    ReadRequest* copy = OpenHandle();
    ReadRequest* player = OpenHandle();

    GrowToCeiling(&copy->FileObject);

    ShrinkWindow(&player->FileObject, READ_AHEAD_GRANULARITY);
    ShrinkWindow(&player->FileObject, READ_AHEAD_GRANULARITY);

    EXPECT_EQ(READ_AHEAD_GRANULARITY / 2, ShimReadAheadGranularity(&player->FileObject))
        << "the player's shrink halved the copy's grown granule, raising its own";
    EXPECT_EQ(READ_AHEAD_MAX_GRANULARITY, ShimReadAheadGranularity(&copy->FileObject));
}

TEST_F(ReadAheadHandleTest, ACloseLeavesTheCacheMapToAReadStillUsingIt)
{
    ReadRequest* handle = OpenHandle();
    Fcb->UncleanCount = 1;

    ShimForceNextCcCopyReadMiss();
    ReadRequest* late = PrepareRead(Fcb, 0, 4096, 0, 0, NewBuffer(4096));
    late->Stack.FileObject = &handle->FileObject;
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &late->Irp));

    ReadRequest* cleanup = PrepareRead(Fcb, 0, 0, 0);
    cleanup->Stack.MajorFunction = IRP_MJ_CLEANUP;
    cleanup->Stack.FileObject = &handle->FileObject;
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCleanup, Volume, &cleanup->Irp));
    EXPECT_NE(nullptr, handle->FileObject.PrivateCacheMap);

    ShimDrainWorkItems();

    EXPECT_EQ(1u, late->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, late->Irp.IoStatus.Status);
    EXPECT_EQ(nullptr, handle->FileObject.PrivateCacheMap);
}

TEST_F(ReadAheadHandleTest, AReadReleasedAfterCleanupIsRefusedACacheMap)
{
    Fcb->UncleanCount = 1;

    ShimForceNextOplockCheck(STATUS_PENDING);
    ReadRequest* parked = PrepareRead(Fcb, 0, 4096, 0, 0, NewBuffer(4096));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &parked->Irp));

    ReadRequest* cleanup = PrepareRead(Fcb, 0, 0, 0);
    cleanup->Stack.MajorFunction = IRP_MJ_CLEANUP;
    cleanup->Stack.FileObject = &parked->FileObject;
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCleanup, Volume, &cleanup->Irp));

    ShimAcknowledgeOplockBreak();
    ShimDrainWorkItems();

    EXPECT_EQ(1u, parked->Irp.CompletionCount);
    EXPECT_EQ(STATUS_FILE_CLOSED, parked->Irp.IoStatus.Status);
    EXPECT_EQ(nullptr, parked->FileObject.PrivateCacheMap);
}

class ReadAdaptTest : public ReadAheadHandleTest
{
protected:
    void SetUp() override
    {
        ReadAheadHandleTest::SetUp();

        BlorgStatisticsReset();
        Stats = BlorgStatisticsForCurrentProcessor();
        ASSERT_NE(nullptr, Stats);

        ASSERT_EQ(STATUS_SUCCESS, BlorgCreateCCB(&Ccb, Volume));

        Handle.FsContext = Fcb;
        Handle.FsContext2 = Ccb;
        Handle.DeviceObject = Volume;
        Handle.SectionObjectPointer = &Fcb->NonPaged->SectionObjectPointers;
    }

    void TearDown() override
    {
        ShimSetCcCopyReadTicks(0);
        BlorgFreeFileContext(Ccb, Volume);

        ReadAheadHandleTest::TearDown();
    }

    void Open()
    {
        ReadRequest* req = PrepareRead(Fcb, 0, PAGE_SIZE, 0, 0, NewBuffer(PAGE_SIZE));
        req->Stack.FileObject = &Handle;

        ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgRead, Volume, &req->Irp));
        ASSERT_EQ(kGranule, ShimReadAheadGranularity(&Handle));
    }

    void ReadAhead(ULONG count, ULONG length, ULONG64 gap)
    {
        for (ULONG i = 0; i < count; ++i)
        {
            NextOffset += gap;

            ReadRequest* req = PrepareRead(Fcb, NextOffset, length, IRP_PAGING_IO | IRP_NOCACHE);
            req->Stack.FileObject = &Handle;

            ShimCallDriver(BlorgRead, Volume, &req->Irp);
            EXPECT_EQ(1u, req->Irp.CompletionCount);

            NextOffset += length;
        }
    }

    void Consume(ULONG bytes)
    {
        LARGE_INTEGER offset = {};
        IO_STATUS_BLOCK status = {};
        unsigned char buffer[16] = {};

        ShimSetNextCcCopyReadInformation(bytes);
        EXPECT_TRUE(BlorgFastIoRead(&Handle, &offset, bytes, TRUE, 0, buffer, &status, Volume));
    }

    void WastefulWindow()
    {
        ReadAhead(8, kGranule, kGranule);
        Consume(2 * kGranule);
    }

    void GreedySequentialWindow()
    {
        ShimSetCcCopyReadTicks(kCopyTicks);
        ReadAhead(16, PAGE_SIZE, 0);
        ReadAhead(1, kGranule, 0);
        Consume(2 * kGranule);
        ShimSetCcCopyReadTicks(0);
    }

    static constexpr ULONG kGranule = READ_AHEAD_GRANULARITY;
    static constexpr LONG64 kCopyTicks = 1000000;

    FILE_OBJECT Handle = {};
    PCCB Ccb = nullptr;
    PBLORGFS_STATISTICS Stats = nullptr;
    ULONG64 NextOffset = 0;
};

TEST_F(ReadAdaptTest, WastedReadAheadShrinksTheGranuleAfterTwoWindowsAgree)
{
    Open();

    const LONG setsBefore = ShimReadAheadGranularitySets();

    WastefulWindow();

    EXPECT_EQ(1u, Stats->ReadAdaptWindows);
    EXPECT_EQ(1u, Stats->ReadAdaptVotesShrink);
    EXPECT_EQ(setsBefore, ShimReadAheadGranularitySets())
        << "one wasteful window moved the granule on its own";

    WastefulWindow();

    EXPECT_EQ(2u, Stats->ReadAdaptVotesShrink);
    EXPECT_EQ(setsBefore + 1, ShimReadAheadGranularitySets());
    EXPECT_EQ(kGranule / 2, ShimReadAheadGranularity(&Handle));
    EXPECT_EQ(1u, Stats->ReadAheadShrinks);
    EXPECT_EQ(0u, Stats->ReadAheadGrows);
}

TEST_F(ReadAdaptTest, GreedySequentialReaderGrowsTheGranuleOnlyWhenEverySignalAgrees)
{
    Open();

    const LONG setsBefore = ShimReadAheadGranularitySets();

    GreedySequentialWindow();
    EXPECT_EQ(1u, Stats->ReadAdaptVotesGrow);

    ReadAhead(16, PAGE_SIZE, 0);
    ReadAhead(1, kGranule, 0);
    ShimAdvancePerformanceCounter(kCopyTicks);
    Consume(2 * kGranule);
    EXPECT_EQ(1u, Stats->ReadAdaptVotesGrow) << "a reader that pauses between reads has a deadline";

    GreedySequentialWindow();
    EXPECT_EQ(2u, Stats->ReadAdaptVotesGrow);

    ShimSetCcCopyReadTicks(kCopyTicks);
    ReadAhead(16, PAGE_SIZE, kGranule);
    ReadAhead(1, kGranule, kGranule);
    Consume(2 * kGranule);
    ShimSetCcCopyReadTicks(0);
    EXPECT_EQ(2u, Stats->ReadAdaptVotesGrow) << "a reader seeking about is not sequential";

    GreedySequentialWindow();
    EXPECT_EQ(3u, Stats->ReadAdaptVotesGrow);

    ShimSetCcCopyReadTicks(kCopyTicks);
    ReadAhead(17, PAGE_SIZE, 0);
    Consume(2 * kGranule);
    ShimSetCcCopyReadTicks(0);
    EXPECT_EQ(3u, Stats->ReadAdaptVotesGrow) << "Cc never read a whole granule, so a larger one changes nothing";

    EXPECT_EQ(6u, Stats->ReadAdaptWindows);
    EXPECT_EQ(0u, Stats->ReadAdaptVotesShrink);
    EXPECT_EQ(setsBefore, ShimReadAheadGranularitySets())
        << "the granule moved without two agreeing windows in a row";

    GreedySequentialWindow();
    GreedySequentialWindow();

    EXPECT_EQ(5u, Stats->ReadAdaptVotesGrow);
    EXPECT_EQ(setsBefore + 1, ShimReadAheadGranularitySets());
    EXPECT_EQ(2 * kGranule, ShimReadAheadGranularity(&Handle));
    EXPECT_EQ(1u, Stats->ReadAheadGrows);
    EXPECT_EQ(0u, Stats->ReadAheadShrinks);
}

TEST_F(ReadAdaptTest, NothingGrowsWhileTheLinkIsBusy)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER_LATER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ")
    };

    Open();
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    PFCB other = nullptr;
    UNICODE_STRING name = Path(L"\\media\\other.bin");
    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateFCB(&other, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, kFileSize));
    InitializeListHead(&other->Links);

    for (ULONG i = 0; i < 6; ++i)
    {
        ReadRequest* fault = PrepareRead(other, i * 4ull, 4, IRP_PAGING_IO | IRP_NOCACHE, 0, NewBuffer(4));
        ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &fault->Irp));
    }

    GreedySequentialWindow();
    EXPECT_EQ(0u, Stats->ReadAdaptVotesGrow);

    Drain();

    GreedySequentialWindow();
    EXPECT_EQ(1u, Stats->ReadAdaptVotesGrow) << "the link is quiet again";

    BlorgFreeFileContext(other, Volume);
}

TEST_F(ReadAdaptTest, AdaptOffPinsTheGranule)
{
    global.ReadAheadAdapt = FALSE;

    Open();

    const LONG setsBefore = ShimReadAheadGranularitySets();

    WastefulWindow();
    WastefulWindow();
    WastefulWindow();

    EXPECT_EQ(setsBefore, ShimReadAheadGranularitySets());
    EXPECT_EQ(kGranule, ShimReadAheadGranularity(&Handle));
    EXPECT_EQ(0u, Stats->ReadAdaptWindows);
}

}
