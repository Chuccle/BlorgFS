#include <gtest/gtest.h>

#include <cwchar>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "SandboxSocket.h"

NTSTATUS BlorgVolumeDirectoryControl(PIRP Irp, PIO_STACK_LOCATION IrpSp);
}

#include "ListingBuilder.h"
#include "SubtreeResponse.h"

#include "DeviceKindScope.h"

namespace
{

#define CLOSE_STEP \
    { SandboxStepClose, nullptr, 0, STATUS_SUCCESS, TRUE }

class DirCtrlTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        OriginalSubtreeEntries = global.SubtreeEntries;
        SandboxInitialize();

        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);
        global.VolumeDeviceObject = Volume;

        UNICODE_STRING dirName = Path(L"\\media");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateDCB(&Dcb, (CSHORT)BLORGFS_DCB_SIGNATURE, &dirName, Volume));
        InitializeListHead(&Dcb->Links);

        ASSERT_EQ(STATUS_SUCCESS, BlorgCreateCCB(&Ccb, Volume));

        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&WrongTypeNode, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, Volume, 0));
    }

    void TearDown() override
    {
        global.SubtreeEntries = OriginalSubtreeEntries;
        global.VolumeDeviceObject = nullptr;

        SandboxDrainCompletions();
        ShimDrainWorkItems();
        BlorgCleanupWskClient();

        BlorgPathCacheInvalidatePrefix(&Dcb->FullPath);

        BlorgFreeFileContext(Dcb, Volume);
        BlorgFreeFileContext(Ccb, Volume);
        BlorgFreeFileContext(WrongTypeNode, Volume);
        StructsModelDestroyVolume(Volume);

        KmAssertQuiescent("DirCtrlTest teardown");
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

    void Publish(PDIRECTORY_INFO listing)
    {
        ASSERT_NE(nullptr, listing);
        EXPECT_TRUE(BlorgPathCachePublishListing(&Dcb->FullPath, listing, nullptr));
        BlorgReleaseDirectoryInfo(listing);
    }

    void SeedListing(int fileCount, int subDirCount)
    {
        Publish(BuildSyntheticListing(fileCount, subDirCount));
    }

    struct QueryRequest
    {
        FILE_OBJECT FileObject;
        IO_STACK_LOCATION Stack;
        IRP Irp;
    };

    QueryRequest* PrepareQuery(PVOID fsContext, PVOID ccb, PUNICODE_STRING fileName,
        FILE_INFORMATION_CLASS infoClass, PVOID buffer, ULONG length, ULONG slFlags = 0)
    {
        Requests.push_back(std::make_unique<QueryRequest>());
        QueryRequest* req = Requests.back().get();
        memset(req, 0, sizeof(*req));

        req->FileObject.FsContext = fsContext;
        req->FileObject.FsContext2 = ccb;
        req->FileObject.DeviceObject = Volume;

        req->Stack.MajorFunction = IRP_MJ_DIRECTORY_CONTROL;
        req->Stack.MinorFunction = IRP_MN_QUERY_DIRECTORY;
        req->Stack.FileObject = &req->FileObject;
        req->Stack.DeviceObject = Volume;
        req->Stack.Flags = (UCHAR)slFlags;
        req->Stack.Parameters.QueryDirectory.FileName = fileName;
        req->Stack.Parameters.QueryDirectory.FileInformationClass = infoClass;
        req->Stack.Parameters.QueryDirectory.Length = length;

        req->Irp.StackLocation = &req->Stack;
        req->Irp.UserBuffer = buffer;
        req->Irp.RequestorMode = KernelMode;
        req->Irp.Tail.Overlay.DriverContext[0] =
            (PVOID)(ULONG_PTR)(IRP_CONTEXT_FLAG_IN_FSP | IRP_CONTEXT_FLAG_WAIT);

        return req;
    }

    ULONG OriginalSubtreeEntries = 0;
    PDEVICE_OBJECT Volume = nullptr;
    PDCB Dcb = nullptr;
    PCCB Ccb = nullptr;
    PFCB WrongTypeNode = nullptr;
    std::vector<std::unique_ptr<QueryRequest>> Requests;
};

TEST_F(DirCtrlTest, WildcardPatternMatchesOnlyEntriesSatisfyingIt)
{
    SeedListing(2, 1);

    UNICODE_STRING pattern = Path(L"file*.bin");
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    NTSTATUS status = BlorgVolumeDirectoryControl(&req->Irp, &req->Stack);

    ASSERT_EQ(STATUS_SUCCESS, status);
    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
}

TEST_F(DirCtrlTest, ExactPatternWithNoWildcardsRequiresAnExactMatch)
{
    SeedListing(2, 0);

    UNICODE_STRING pattern = Path(L"file1.bin");
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file1.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file1.bin", first->FileNameLength))
        << "file0.bin must have been skipped -- no wildcard means exact comparison";
    EXPECT_EQ(0u, first->NextEntryOffset) << "only one entry can match an exact pattern";
}

TEST_F(DirCtrlTest, AUserModeQueryWritesItsBufferThroughTheUserModeAccessors)
{
    SeedListing(2, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    req->Irp.RequestorMode = UserMode;

    ShimUserAccessFaultAt(-1);

    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
    EXPECT_EQ(3, ShimUserAccesses());

    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
}

TEST_F(DirCtrlTest, AFaultingUserBufferFailsTheQueryWithoutAdvancingTheHandle)
{
    SeedListing(2, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    req->Irp.RequestorMode = UserMode;

    ShimUserAccessFaultAt(1);

    EXPECT_EQ((NTSTATUS)STATUS_ACCESS_VIOLATION, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
    EXPECT_EQ(0u, Ccb->CurrentIndex);

    ShimUserAccessFaultAt(-1);

    unsigned char retryBuffer[512] = {};
    QueryRequest* retry = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        retryBuffer, sizeof(retryBuffer), SL_RETURN_SINGLE_ENTRY);

    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&retry->Irp, &retry->Stack));

    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(retryBuffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
}

TEST_F(DirCtrlTest, AFaultOnTheFinalNextEntryOffsetFailsTheQuery)
{
    SeedListing(1, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    req->Irp.RequestorMode = UserMode;

    ShimUserAccessFaultAt(1);

    EXPECT_EQ((NTSTATUS)STATUS_ACCESS_VIOLATION, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
    EXPECT_EQ(0u, Ccb->CurrentIndex);
}

TEST_F(DirCtrlTest, AUserModeQueryWithAnMdlWritesTheSystemAddress)
{
    SeedListing(1, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    req->Irp.RequestorMode = UserMode;
    req->Irp.MdlAddress = ShimCreateMdl(buffer, sizeof(buffer));
    ASSERT_NE(nullptr, req->Irp.MdlAddress);

    ShimUserAccessFaultAt(0);

    NTSTATUS status = BlorgVolumeDirectoryControl(&req->Irp, &req->Stack);

    ShimFreeMdl(req->Irp.MdlAddress);
    req->Irp.MdlAddress = nullptr;

    ASSERT_EQ(STATUS_SUCCESS, status);
    EXPECT_EQ(0, ShimUserAccesses());

    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
}

TEST_F(DirCtrlTest, ANameLongerThanAListingAdmitsOverflowsRatherThanOverrunning)
{
    Publish(BuildListing({ std::wstring(MAX_NAME_LEN + 40, L'x') }, {}));

    std::vector<unsigned char> buffer(4096, 0);
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileIdBothDirectoryInformation,
        buffer.data(), (ULONG)buffer.size());

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, NoFileNameMatchesEveryEntry)
{
    SeedListing(1, 1);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    NTSTATUS status = BlorgVolumeDirectoryControl(&req->Irp, &req->Stack);

    ASSERT_EQ(STATUS_SUCCESS, status);
    EXPECT_TRUE(BooleanFlagOn(Ccb->Flags, CCB_FLAG_MATCH_ALL));

    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
    ASSERT_NE(0u, first->NextEntryOffset) << "the subdirectory entry must follow";

    auto* second = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer + first->NextEntryOffset);

    ASSERT_EQ(sizeof(L"dir0") - sizeof(WCHAR), second->FileNameLength);
    EXPECT_EQ(0, memcmp(second->FileName, L"dir0", second->FileNameLength))
        << "files are indexed before subdirectories";
}

TEST_F(DirCtrlTest, BufferTooSmallForTheFirstEntryOverflows)
{
    SeedListing(1, 0);

    unsigned char buffer[4] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, PartialFillAfterAtLeastOneEntrySucceedsRatherThanOverflowing)
{
    SeedListing(3, 0);

    unsigned char probeBuffer[512] = {};
    QueryRequest* probe = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        probeBuffer, sizeof(probeBuffer));
    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&probe->Irp, &probe->Stack));

    auto* firstEntry = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(probeBuffer);
    ULONG oneEntrySize = firstEntry->NextEntryOffset;
    ASSERT_NE(0u, oneEntrySize) << "the probe must have written more than one entry to report a stride";

    Ccb->CurrentIndex = 0;

    std::vector<unsigned char> buffer(oneEntrySize + 4, 0);
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer.data(), (ULONG)buffer.size());

    NTSTATUS status = BlorgVolumeDirectoryControl(&req->Irp, &req->Stack);

    EXPECT_EQ(STATUS_SUCCESS, status)
        << "a fill failure after at least one entry already fit must not surface as overflow "
           "-- that is what produces the Explorer ERROR_MORE_DATA popup on a normal listing";
    EXPECT_EQ(1u, Ccb->CurrentIndex) << "resume must point at the entry that didn't fit";
    EXPECT_EQ(0u, reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer.data())->NextEntryOffset)
        << "the entry the query stopped on must end the chain";
}

TEST_F(DirCtrlTest, ReturnSingleEntryStopsAfterOneMatchEvenWithRoomForMore)
{
    SeedListing(3, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY);

    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));

    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);
    EXPECT_EQ(0u, first->NextEntryOffset)
        << "SL_RETURN_SINGLE_ENTRY must stop after the first match regardless of buffer room";
    EXPECT_EQ(1u, Ccb->CurrentIndex);
}

TEST_F(DirCtrlTest, EmptyListingReturnsNoMoreFiles)
{
    SeedListing(0, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_NO_MORE_FILES, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, RestartScanResetsCurrentIndexToZero)
{
    SeedListing(2, 0);

    unsigned char firstBuffer[512] = {};
    QueryRequest* firstReq = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        firstBuffer, sizeof(firstBuffer), SL_RETURN_SINGLE_ENTRY);
    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&firstReq->Irp, &firstReq->Stack));
    ASSERT_EQ(1u, Ccb->CurrentIndex);

    unsigned char secondBuffer[512] = {};
    QueryRequest* secondReq = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        secondBuffer, sizeof(secondBuffer), SL_RETURN_SINGLE_ENTRY | SL_RESTART_SCAN);
    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&secondReq->Irp, &secondReq->Stack));

    auto* second = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(secondBuffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), second->FileNameLength);
    EXPECT_EQ(0, memcmp(second->FileName, L"file0.bin", second->FileNameLength))
        << "SL_RESTART_SCAN must re-serve the first entry, not resume from index 1";
}

TEST_F(DirCtrlTest, FileIdBothDirectoryInformationFillsAnEntry)
{
    SeedListing(1, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileIdBothDirectoryInformation,
        buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
    auto* entry = reinterpret_cast<PFILE_ID_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), entry->FileNameLength);
    EXPECT_EQ(0, memcmp(entry->FileName, L"file0.bin", entry->FileNameLength));
}

TEST_F(DirCtrlTest, FileFullDirectoryInformationFillsAnEntry)
{
    SeedListing(1, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileFullDirectoryInformation,
        buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
    auto* entry = reinterpret_cast<PFILE_FULL_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), entry->FileNameLength);
    EXPECT_EQ(0, memcmp(entry->FileName, L"file0.bin", entry->FileNameLength));
}

TEST_F(DirCtrlTest, UnimplementedInformationClassesReportNotImplemented)
{
    SeedListing(1, 0);
    unsigned char buffer[512] = {};

    for (FILE_INFORMATION_CLASS cls : { FileDirectoryInformation, FileIdFullDirectoryInformation, FileNamesInformation })
    {
        QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, cls, buffer, sizeof(buffer));
        EXPECT_EQ(STATUS_NOT_IMPLEMENTED, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));

        Ccb->CurrentIndex = 0;
        RtlZeroMemory(&Ccb->Flags, sizeof(Ccb->Flags));
        if (Ccb->SearchPattern.Buffer)
        {
            RtlFreeUnicodeString(&Ccb->SearchPattern);
            RtlZeroMemory(&Ccb->SearchPattern, sizeof(Ccb->SearchPattern));
        }
    }
}

TEST_F(DirCtrlTest, UnknownInformationClassReturnsInvalidInfoClass)
{
    SeedListing(1, 0);
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, (FILE_INFORMATION_CLASS)999,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_INFO_CLASS, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, WrongNodeTypeReturnsInvalidParameter)
{
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(WrongTypeNode, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_PARAMETER, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, MissingCcbReturnsInvalidParameter)
{
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, nullptr, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_PARAMETER, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, NotifyChangeDirectoryReturnsPending)
{
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.MinorFunction = IRP_MN_NOTIFY_CHANGE_DIRECTORY;
    req->Stack.Parameters.NotifyDirectory.CompletionFilter = FILE_NOTIFY_CHANGE_FILE_NAME;

    EXPECT_EQ(STATUS_PENDING, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, NotifyChangeDirectoryOnWrongNodeTypeReturnsInvalidParameter)
{
    QueryRequest* req = PrepareQuery(WrongTypeNode, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.MinorFunction = IRP_MN_NOTIFY_CHANGE_DIRECTORY;

    EXPECT_EQ(STATUS_INVALID_PARAMETER, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, UnhandledMinorFunctionReturnsInvalidDeviceRequest)
{
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.MinorFunction = 0x7F;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack));
}

TEST_F(DirCtrlTest, NonVolumeDeviceReturnsInvalidDeviceRequest)
{
    PDEVICE_OBJECT diskDevice = StructsModelCreateVolume();
    ASSERT_NE(nullptr, diskDevice);
    ScopedDeviceKind asDisk(&global.DiskDeviceObject, diskDevice);

    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.DeviceObject = diskDevice;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, BlorgDirectoryControl(diskDevice, &req->Irp));

    StructsModelDestroyVolume(diskDevice);
}

TEST_F(DirCtrlTest, SecondQueryWhileFirstFetchIsOutstandingDoesNotReportNoMoreFiles)
{
    static const SANDBOX_STEP script[] = { CLOSE_STEP };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    UNICODE_STRING pattern = Path(L"file*.bin");
    unsigned char firstBuffer[512] = {};
    QueryRequest* firstReq = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        firstBuffer, sizeof(firstBuffer));

    ASSERT_EQ(STATUS_PENDING, BlorgVolumeDirectoryControl(&firstReq->Irp, &firstReq->Stack));
    Drain();

    ASSERT_NE(nullptr, Ccb->SearchPattern.Buffer) << "the first call must have set the pattern";
    ASSERT_EQ(nullptr, Ccb->Entries) << "the failed first fetch must not have left a snapshot";

    static const SANDBOX_STEP secondScript[] = { CLOSE_STEP };
    SandboxSetPeerScript(secondScript, RTL_NUMBER_OF(secondScript));

    unsigned char secondBuffer[512] = {};
    QueryRequest* secondReq = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        secondBuffer, sizeof(secondBuffer));

    NTSTATUS status = BlorgVolumeDirectoryControl(&secondReq->Irp, &secondReq->Stack);

    EXPECT_NE(STATUS_NO_MORE_FILES, status)
        << "a second query racing the first query's outstanding cache-miss fetch must not "
           "report an empty directory";
    EXPECT_EQ(STATUS_PENDING, status)
        << "it should retry the fetch, same as the first call";

    Drain();
}

TEST_F(DirCtrlTest, NetworkSubtreePublishesDescendantListings)
{
    global.SubtreeEntries = 64;
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: " +
        std::to_string(sizeof(kSubtreeOutOfOrder) - 1) + "\r\n\r\n" +
        std::string(kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1);
    const SANDBOX_STEP script[] = {
        { SandboxStepDeliver, C_CAST(const unsigned char*, response.data()), response.size(), STATUS_SUCCESS, FALSE }
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    const ULONG64 before = BlorgStatisticsForCurrentProcessor()->ListingsPrefetched;
    UNICODE_STRING pattern = Path(L"*");
    unsigned char buffer[512] = {};
    QueryRequest* query = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    ASSERT_EQ(STATUS_PENDING, BlorgVolumeDirectoryControl(&query->Irp, &query->Stack));
    Drain();
    ASSERT_EQ(1, query->Irp.CompletionCount);
    ASSERT_EQ(STATUS_DEVICE_REMOVED, query->Irp.IoStatus.Status);
    ASSERT_NE(nullptr, Ccb->Entries);
    EXPECT_EQ(0u, Ccb->Entries->DescendantCount);
    EXPECT_EQ(nullptr, Ccb->Entries->Descendants);
    EXPECT_EQ(before + 3, BlorgStatisticsForCurrentProcessor()->ListingsPrefetched);
    UNICODE_STRING rootFile = Path(L"\\media\\r.bin");
    DIRECTORY_ENTRY_METADATA rootMeta = {};
    ASSERT_EQ(PathCacheExists, BlorgPathCacheLookup(&rootFile, &rootMeta));
    EXPECT_EQ(4096u, rootMeta.Size);

    struct ExpectedListing
    {
        const wchar_t* Path;
        const wchar_t* File;
    };
    const ExpectedListing expected[] = {
        { L"\\media\\a", L"a.bin" },
        { L"\\media\\b", L"b.bin" },
        { L"\\media\\a\\c", L"c.bin" }
    };
    for (const ExpectedListing& item : expected)
    {
        UNICODE_STRING path = Path(item.Path);
        PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&path, FALSE, nullptr, nullptr, nullptr);
        ASSERT_NE(nullptr, listing) << item.Path;
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(listing, 0);
        EXPECT_NE(nullptr, file);
        if (file)
        {
            EXPECT_EQ(item.File, std::wstring(file->Name, file->NameLength));
        }
        BlorgReleaseDirectoryInfo(listing);
    }
}

TEST_F(DirCtrlTest, NewerListingDoesNotMoveAnEnumerationInProgress)
{
    SeedListing(3, 0);

    unsigned char buffer[512] = {};
    auto* entry = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    QueryRequest* first = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY);
    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&first->Irp, &first->Stack));
    ASSERT_EQ(1u, Ccb->CurrentIndex);

    Publish(BuildSyntheticListingNamed(L"other.bin", L"otherdir"));

    memset(buffer, 0, sizeof(buffer));
    QueryRequest* resume = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY);
    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&resume->Irp, &resume->Stack));

    ASSERT_EQ(sizeof(L"file1.bin") - sizeof(WCHAR), entry->FileNameLength);
    EXPECT_EQ(0, memcmp(entry->FileName, L"file1.bin", entry->FileNameLength))
        << "the resumed query must continue the handle's own snapshot";

    memset(buffer, 0, sizeof(buffer));
    QueryRequest* restart = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY | SL_RESTART_SCAN);
    ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&restart->Irp, &restart->Stack));

    ASSERT_EQ(sizeof(L"other.bin") - sizeof(WCHAR), entry->FileNameLength);
    EXPECT_EQ(0, memcmp(entry->FileName, L"other.bin", entry->FileNameLength))
        << "a restart scan must take the newer listing";
}

TEST_F(DirCtrlTest, StaleListingAnswersAtOnceAndOwesOneBackgroundRefresh)
{
    SeedListing(1, 0);
    ShimAdvanceInterruptTime(5ULL * 10ULL * 1000ULL * 1000ULL);

    static const SANDBOX_STEP script[] = { CLOSE_STEP };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    PBLORGFS_STATISTICS stats = BlorgStatisticsForCurrentProcessor();
    ASSERT_NE(nullptr, stats);
    const ULONG64 refreshesBefore = stats->ListingRefreshes;
    const ULONG64 staleHitsBefore = stats->ListingCacheStaleHits;

    unsigned char buffer[512] = {};
    QueryRequest* first = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    EXPECT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&first->Irp, &first->Stack))
        << "a stale listing must answer without waiting on the wire";
    EXPECT_EQ(refreshesBefore + 1, stats->ListingRefreshes);
    Drain();

    PCCB secondCcb = nullptr;
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateCCB(&secondCcb, Volume));

    QueryRequest* second = PrepareQuery(Dcb, secondCcb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    EXPECT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&second->Irp, &second->Stack));
    EXPECT_EQ(refreshesBefore + 1, stats->ListingRefreshes)
        << "the refresh is owed once per snapshot, not once per query";
    EXPECT_EQ(staleHitsBefore + 2, stats->ListingCacheStaleHits);

    BlorgFreeFileContext(secondCcb, Volume);
}

TEST_F(DirCtrlTest, AMissPostedToTheFspIsCountedOnce)
{
    static const SANDBOX_STEP script[] = { CLOSE_STEP };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    PBLORGFS_STATISTICS stats = BlorgStatisticsForCurrentProcessor();
    ASSERT_NE(nullptr, stats);
    const ULONG64 missesBefore = stats->ListingCacheMisses;

    unsigned char buffer[512] = {};
    QueryRequest* posted = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    posted->Irp.Tail.Overlay.DriverContext[0] = (PVOID)(ULONG_PTR)IRP_CONTEXT_FLAG_WAIT;

    EXPECT_EQ(STATUS_DEVICE_REMOVED, BlorgVolumeDirectoryControl(&posted->Irp, &posted->Stack));
    EXPECT_EQ(missesBefore, stats->ListingCacheMisses)
        << "a miss was counted before the FSP looked it up again";

    QueryRequest* inFsp = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_PENDING, BlorgVolumeDirectoryControl(&inFsp->Irp, &inFsp->Stack));
    EXPECT_EQ(missesBefore + 1, stats->ListingCacheMisses);

    Drain();
}

TEST_F(DirCtrlTest, AQueryOfACachedListingIsAnsweredWithoutAPost)
{
    SeedListing(2, 1);

    const ULONG slFlags[] = { 0, SL_RESTART_SCAN };

    for (ULONG flags : slFlags)
    {
        unsigned char buffer[1024] = {};
        QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
            buffer, sizeof(buffer), flags);
        req->Irp.Tail.Overlay.DriverContext[0] = (PVOID)(ULONG_PTR)IRP_CONTEXT_FLAG_WAIT;

        ASSERT_EQ(STATUS_SUCCESS, BlorgVolumeDirectoryControl(&req->Irp, &req->Stack))
            << "flags " << flags << ": a cached listing was posted rather than answered";
        EXPECT_TRUE(BooleanFlagOn(Ccb->Flags, CCB_FLAG_MATCH_ALL));
        EXPECT_EQ(3u, Ccb->CurrentIndex) << "flags " << flags;

        auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

        ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
        EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
    }
}

}
