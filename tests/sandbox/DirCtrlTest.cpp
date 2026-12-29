#include <gtest/gtest.h>

#include <cwchar>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "SandboxSocket.h"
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

        for (auto& request : Requests)
        {
            ShimReleaseIrpMdl(&request->Irp);
        }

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
        EXPECT_TRUE(BlorgPathCachePublishListing(&Dcb->FullPath, listing, TicketNow()));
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
        req->Irp.Flags = IRP_SYNCHRONOUS_API;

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

    UNICODE_STRING pattern = Path(L"FILE*.bin");
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    NTSTATUS status = ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp);

    ASSERT_EQ(STATUS_SUCCESS, status);
    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
}

TEST_F(DirCtrlTest, AnEntryHasTheIndexItsFileHasWhenOpened)
{
    const CSHORT kind = Dcb->Header.NodeTypeCode;

    for (const bool root : { false, true })
    {
        const UNICODE_STRING folder = Dcb->FullPath;
        const UNICODE_STRING rootPath = Path(L"\\");

        Dcb->FullPath = root ? rootPath : folder;
        Dcb->Header.NodeTypeCode = root ? (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE : kind;
        SeedListing(1, 0);

        const std::wstring file = root ? L"\\file0.bin" : std::wstring(folder.Buffer, folder.Length / sizeof(WCHAR)) + L"\\file0.bin";
        const UNICODE_STRING path = Path(file.c_str());
        const LONGLONG expected = (LONGLONG)BlorgFileIndex(BLORGFS_FILE_INDEX_SEED, &path);

        unsigned char buffer[512] = {};
        QueryRequest* both = PrepareQuery(Dcb, Ccb, nullptr, FileIdBothDirectoryInformation, buffer, sizeof(buffer), SL_RESTART_SCAN);
        ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &both->Irp));
        EXPECT_EQ(expected, reinterpret_cast<PFILE_ID_BOTH_DIR_INFORMATION>(buffer)->FileId.QuadPart);

        QueryRequest* full = PrepareQuery(Dcb, Ccb, nullptr, FileIdFullDirectoryInformation, buffer, sizeof(buffer), SL_RESTART_SCAN);
        ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &full->Irp));
        EXPECT_EQ(expected, reinterpret_cast<PFILE_ID_FULL_DIR_INFORMATION>(buffer)->FileId.QuadPart);

        Dcb->FullPath = folder;
        Dcb->Header.NodeTypeCode = kind;
    }
}

TEST_F(DirCtrlTest, APatternWithNoWildcardsFindsTheOneEntryItNames)
{
    SeedListing(3, 1);

    UNICODE_STRING pattern = Path(L"FILE1.bin");
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file1.bin") - sizeof(WCHAR), first->FileNameLength);
    EXPECT_EQ(0, memcmp(first->FileName, L"file1.bin", first->FileNameLength))
        << "file0.bin must have been skipped, and the listing's spelling returned";
    EXPECT_EQ(0u, first->NextEntryOffset) << "only one entry can match an exact pattern";

    QueryRequest* next = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_NO_MORE_FILES, ShimCallDriver(BlorgDirectoryControl, Volume, &next->Irp))
        << "the entry must not be found again from past it";
}

TEST_F(DirCtrlTest, APatternWithNoWildcardsThatNamesNoEntryMatchesNone)
{
    SeedListing(2, 1);

    NTSTATUS expected = STATUS_NO_SUCH_FILE;

    for (const wchar_t* name : { L"file1.bi", L"*.none" })
    {
        UNICODE_STRING pattern = Path(name);
        unsigned char buffer[512] = {};

        for (const ULONG flags : { SL_RESTART_SCAN, 0 })
        {
            QueryRequest* req = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
                buffer, sizeof(buffer), flags);

            EXPECT_EQ(expected, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
            expected = STATUS_NO_MORE_FILES;
        }
    }
}

TEST_F(DirCtrlTest, AWildcardSearchAllocatesNothingForEachName)
{
    LONG allocations[2];

    for (int i = 0; i < 2; ++i)
    {
        SeedListing(i ? 100 : 1, 0);

        UNICODE_STRING pattern = Path(L"*.none");
        unsigned char buffer[512] = {};
        QueryRequest* req = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
            buffer, sizeof(buffer), SL_RESTART_SCAN);

        ShimPoolFailAt(-1);
        EXPECT_EQ(i ? STATUS_NO_MORE_FILES : STATUS_NO_SUCH_FILE, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
        allocations[i] = ShimPoolAllocations();
    }

    EXPECT_EQ(allocations[0], allocations[1]);
}

TEST_F(DirCtrlTest, AMatchThatRunsOutOfMemoryFailsTheQueryRatherThanSkippingTheName)
{
    SeedListing(2, 0);

    UNICODE_STRING pattern = Path(L"*************file*.bin");
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    ShimPoolFailAt(2);
    EXPECT_EQ(STATUS_NO_MEMORY, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
    ShimPoolFailAt(-1);
    EXPECT_EQ(0u, Ccb->CurrentIndex);

    QueryRequest* retry = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &retry->Irp));
}

TEST_F(DirCtrlTest, AUserModeQueryWritesItsBufferThroughTheUserModeAccessors)
{
    SeedListing(2, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    req->Irp.RequestorMode = UserMode;

    ShimUserAccessFaultAt(-1);

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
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

    EXPECT_EQ((NTSTATUS)STATUS_ACCESS_VIOLATION, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
    EXPECT_EQ(0u, Ccb->CurrentIndex);

    ShimUserAccessFaultAt(-1);

    unsigned char retryBuffer[512] = {};
    QueryRequest* retry = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        retryBuffer, sizeof(retryBuffer), SL_RETURN_SINGLE_ENTRY);

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &retry->Irp));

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

    EXPECT_EQ((NTSTATUS)STATUS_ACCESS_VIOLATION, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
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

    NTSTATUS status = ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp);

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

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, NoFileNameMatchesEveryEntry)
{
    SeedListing(1, 1);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    NTSTATUS status = ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp);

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

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, PartialFillAfterAtLeastOneEntrySucceedsRatherThanOverflowing)
{
    SeedListing(3, 0);

    unsigned char probeBuffer[512] = {};
    QueryRequest* probe = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        probeBuffer, sizeof(probeBuffer));
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &probe->Irp));

    auto* firstEntry = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(probeBuffer);
    ULONG oneEntrySize = firstEntry->NextEntryOffset;
    ASSERT_NE(0u, oneEntrySize) << "the probe must have written more than one entry to report a stride";

    Ccb->CurrentIndex = 0;

    std::vector<unsigned char> buffer(oneEntrySize + 4, 0);
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer.data(), (ULONG)buffer.size());

    NTSTATUS status = ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp);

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

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));

    auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);
    EXPECT_EQ(0u, first->NextEntryOffset)
        << "SL_RETURN_SINGLE_ENTRY must stop after the first match regardless of buffer room";
    EXPECT_EQ(1u, Ccb->CurrentIndex);
}

TEST_F(DirCtrlTest, AnEmptyListingSaysSoOnce)
{
    SeedListing(0, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_NO_SUCH_FILE, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));

    QueryRequest* next = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_NO_MORE_FILES, ShimCallDriver(BlorgDirectoryControl, Volume, &next->Irp));
}

TEST_F(DirCtrlTest, RestartScanResetsCurrentIndexToZero)
{
    SeedListing(2, 0);

    unsigned char firstBuffer[512] = {};
    QueryRequest* firstReq = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        firstBuffer, sizeof(firstBuffer), SL_RETURN_SINGLE_ENTRY);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &firstReq->Irp));
    ASSERT_EQ(1u, Ccb->CurrentIndex);

    unsigned char secondBuffer[512] = {};
    QueryRequest* secondReq = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        secondBuffer, sizeof(secondBuffer), SL_RETURN_SINGLE_ENTRY | SL_RESTART_SCAN);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &secondReq->Irp));

    auto* second = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(secondBuffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), second->FileNameLength);
    EXPECT_EQ(0, memcmp(second->FileName, L"file0.bin", second->FileNameLength))
        << "SL_RESTART_SCAN must re-serve the first entry, not resume from index 1";
}

TEST_F(DirCtrlTest, ARestartTakesANewPatternAndOtherwiseKeepsTheOne)
{
    SeedListing(3, 1);

    const struct
    {
        const wchar_t* Given;
        const wchar_t* Found;
    } restarts[] =
    {
        { L"*1.bin", L"file1.bin" },
        { nullptr, L"file1.bin" },
        { L"", L"file1.bin" },
        { L"*2.bin", L"file2.bin" },
        { nullptr, L"file2.bin" },
        { L"*", L"file0.bin" },
        { nullptr, L"file0.bin" }
    };

    for (const auto& restart : restarts)
    {
        UNICODE_STRING pattern = Path(restart.Given ? restart.Given : L"");
        unsigned char buffer[512] = {};
        QueryRequest* req = PrepareQuery(Dcb, Ccb, restart.Given ? &pattern : nullptr, FileBothDirectoryInformation,
            buffer, sizeof(buffer), SL_RESTART_SCAN | SL_RETURN_SINGLE_ENTRY);

        ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));

        auto* entry = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);
        EXPECT_EQ(std::wstring(restart.Found), std::wstring(entry->FileName, entry->FileNameLength / sizeof(WCHAR)));
    }
}

TEST_F(DirCtrlTest, ARestartThatCannotTakeItsPatternLeavesTheScanAsItWas)
{
    SeedListing(3, 0);

    unsigned char buffer[512] = {};
    UNICODE_STRING pattern = Path(L"file*");
    UNICODE_STRING other = Path(L"*2.bin");

    QueryRequest* first = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &first->Irp));

    QueryRequest* restart = PrepareQuery(Dcb, Ccb, &other, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RESTART_SCAN);
    ShimPoolFailAt(0);
    EXPECT_EQ(STATUS_NO_MEMORY, ShimCallDriver(BlorgDirectoryControl, Volume, &restart->Irp));
    ShimPoolFailAt(-1);

    QueryRequest* next = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &next->Irp));

    auto* entry = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);
    EXPECT_EQ(0, memcmp(entry->FileName, L"file1.bin", entry->FileNameLength));
}

TEST_F(DirCtrlTest, FileIdBothDirectoryInformationFillsAnEntry)
{
    SeedListing(1, 0);

    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileIdBothDirectoryInformation,
        buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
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

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
    auto* entry = reinterpret_cast<PFILE_FULL_DIR_INFORMATION>(buffer);

    ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), entry->FileNameLength);
    EXPECT_EQ(0, memcmp(entry->FileName, L"file0.bin", entry->FileNameLength));
}

TEST_F(DirCtrlTest, EveryInformationClassFillsItsOwnLayout)
{
    SeedListing(1, 1);

    const auto check = [&](FILE_INFORMATION_CLASS cls, ULONG nameOffset, bool hasAttributes, ULONG idOffset = MAXULONG)
    {
        unsigned char buffer[512];
        memset(buffer, 0xCC, sizeof(buffer));
        QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, cls, buffer, sizeof(buffer), SL_RESTART_SCAN);
        ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp)) << cls;

        const wchar_t* names[] = { L"file0.bin", L"dir0" };
        const ULONG attributes[] = { FILE_ATTRIBUTE_NORMAL, FILE_ATTRIBUTE_DIRECTORY };
        ULONG offset = 0;

        for (int i = 0; i < 2; ++i)
        {
            auto* entry = reinterpret_cast<PFILE_DIRECTORY_INFORMATION>(buffer + offset);
            const ULONG length = hasAttributes
                ? entry->FileNameLength
                : reinterpret_cast<PFILE_NAMES_INFORMATION>(entry)->FileNameLength;

            ASSERT_EQ(wcslen(names[i]) * sizeof(WCHAR), length) << cls;
            EXPECT_EQ(0, memcmp(buffer + offset + nameOffset, names[i], length)) << cls;
            EXPECT_EQ((ULONG)i, entry->FileIndex) << cls;

            if (hasAttributes)
            {
                EXPECT_EQ(attributes[i], entry->FileAttributes) << cls;

                for (ULONG b = FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName); b < nameOffset; ++b)
                {
                    if (b - idOffset < sizeof(LONGLONG))
                    {
                        continue;
                    }

                    EXPECT_EQ(0, buffer[offset + b]) << cls << " left byte " << b << " unwritten";
                }
            }

            if (0 == i)
            {
                ASSERT_NE(0u, entry->NextEntryOffset) << cls;
            }
            else
            {
                EXPECT_EQ(0u, entry->NextEntryOffset) << cls;
            }

            offset += entry->NextEntryOffset;
        }
    };

    check(FileDirectoryInformation, FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName), true);
    check(FileFullDirectoryInformation, FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName), true);
    check(FileIdFullDirectoryInformation, FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName), true,
        FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileId));
    check(FileBothDirectoryInformation, FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName), true);
    check(FileIdBothDirectoryInformation, FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName), true,
        FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileId));
    check(FileNamesInformation, FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName), false);
}

TEST_F(DirCtrlTest, UnknownInformationClassReturnsInvalidInfoClass)
{
    SeedListing(1, 0);
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, (FILE_INFORMATION_CLASS)999,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_INFO_CLASS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, WrongNodeTypeReturnsInvalidParameter)
{
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(WrongTypeNode, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, MissingCcbReturnsInvalidParameter)
{
    unsigned char buffer[512] = {};
    QueryRequest* req = PrepareQuery(Dcb, nullptr, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, NotifyChangeDirectoryReturnsPending)
{
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.MinorFunction = IRP_MN_NOTIFY_CHANGE_DIRECTORY;
    req->Stack.Parameters.NotifyDirectory.CompletionFilter = FILE_NOTIFY_CHANGE_FILE_NAME;

    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, AWatchThereIsNoMemoryForIsRefused)
{
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.MinorFunction = IRP_MN_NOTIFY_CHANGE_DIRECTORY;

    ShimRaiseNextNotify();
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
    EXPECT_EQ(1u, req->Irp.CompletionCount);
}

TEST_F(DirCtrlTest, NotifyChangeDirectoryOnWrongNodeTypeReturnsInvalidParameter)
{
    QueryRequest* req = PrepareQuery(WrongTypeNode, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.MinorFunction = IRP_MN_NOTIFY_CHANGE_DIRECTORY;

    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, UnhandledMinorFunctionReturnsInvalidDeviceRequest)
{
    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.MinorFunction = 0x7F;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp));
}

TEST_F(DirCtrlTest, NonVolumeDeviceReturnsInvalidDeviceRequest)
{
    PDEVICE_OBJECT diskDevice = StructsModelCreateVolume();
    ASSERT_NE(nullptr, diskDevice);
    ScopedDeviceKind asDisk(&global.DiskDeviceObject, diskDevice);

    QueryRequest* req = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation, nullptr, 0);
    req->Stack.DeviceObject = diskDevice;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgDirectoryControl, diskDevice, &req->Irp));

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

    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgDirectoryControl, Volume, &firstReq->Irp));
    Drain();

    ASSERT_NE(nullptr, Ccb->SearchPattern.Buffer) << "the first call must have set the pattern";
    ASSERT_EQ(nullptr, Ccb->Entries) << "the failed first fetch must not have left a snapshot";

    static const SANDBOX_STEP secondScript[] = { CLOSE_STEP };
    SandboxSetPeerScript(secondScript, RTL_NUMBER_OF(secondScript));

    unsigned char secondBuffer[512] = {};
    QueryRequest* secondReq = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        secondBuffer, sizeof(secondBuffer));

    NTSTATUS status = ShimCallDriver(BlorgDirectoryControl, Volume, &secondReq->Irp);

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
    PBLORGFS_STATISTICS stats = BlorgStatisticsForCurrentProcessor();
    const ULONG64 before = stats->ListingsPrefetched;
    const ULONG64 missesBefore = stats->ListingCacheMisses;
    const ULONG64 postsBefore = stats->FspPosts;
    UNICODE_STRING pattern = Path(L"*");
    unsigned char buffer[512] = {};
    QueryRequest* query = PrepareQuery(Dcb, Ccb, &pattern, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgDirectoryControl, Volume, &query->Irp));
    Drain();
    ASSERT_EQ(1, query->Irp.CompletionCount);
    ASSERT_EQ(STATUS_SUCCESS, query->Irp.IoStatus.Status);
    EXPECT_NE(0u, query->Irp.IoStatus.Information);
    EXPECT_EQ(missesBefore + 1, stats->ListingCacheMisses);
    EXPECT_EQ(postsBefore, stats->FspPosts) << "a cold listing cost a hop to another thread";
    ASSERT_NE(nullptr, Ccb->Entries);
    EXPECT_EQ(0u, Ccb->Entries->DescendantCount);
    EXPECT_EQ(nullptr, Ccb->Entries->Descendants);
    EXPECT_EQ(before + 3, BlorgStatisticsForCurrentProcessor()->ListingsPrefetched);
    UNICODE_STRING rootFile = Path(L"\\media\\r.bin");
    DIRECTORY_ENTRY_METADATA rootMeta = {};
    ASSERT_EQ(PathCacheExists, BlorgPathCacheLookup(&rootFile, &rootMeta, nullptr, nullptr));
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
        BOOLEAN stale, owed;
        PDIRECTORY_INFO listing = BlorgPathCacheLookupListing(&path, &stale, &owed);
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
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &first->Irp));
    ASSERT_EQ(1u, Ccb->CurrentIndex);

    Publish(BuildSyntheticListingNamed(L"other.bin", L"otherdir"));

    memset(buffer, 0, sizeof(buffer));
    QueryRequest* resume = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &resume->Irp));

    ASSERT_EQ(sizeof(L"file1.bin") - sizeof(WCHAR), entry->FileNameLength);
    EXPECT_EQ(0, memcmp(entry->FileName, L"file1.bin", entry->FileNameLength))
        << "the resumed query must continue the handle's own snapshot";

    memset(buffer, 0, sizeof(buffer));
    QueryRequest* restart = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer), SL_RETURN_SINGLE_ENTRY | SL_RESTART_SCAN);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &restart->Irp));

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
    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &first->Irp))
        << "a stale listing must answer without waiting on the wire";
    EXPECT_EQ(refreshesBefore + 1, stats->ListingRefreshes);
    Drain();

    PCCB secondCcb = nullptr;
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateCCB(&secondCcb, Volume));

    QueryRequest* second = PrepareQuery(Dcb, secondCcb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &second->Irp));
    EXPECT_EQ(refreshesBefore + 1, stats->ListingRefreshes)
        << "the refresh is owed once per snapshot, not once per query";
    EXPECT_EQ(staleHitsBefore + 2, stats->ListingCacheStaleHits);

    BlorgFreeFileContext(secondCcb, Volume);
}

TEST_F(DirCtrlTest, ARefreshThatRunsOutOfPoolLeavesNothing)
{
    SeedListing(1, 0);

    for (LONG site = 0; site < 4; ++site)
    {
        ShimAdvanceInterruptTime(5ULL * 10ULL * 1000ULL * 1000ULL);

        static const SANDBOX_STEP script[] = { CLOSE_STEP };
        SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

        PCCB ccb = nullptr;
        ASSERT_EQ(STATUS_SUCCESS, BlorgCreateCCB(&ccb, Volume));

        const SIZE_T before = ShimPoolOutstanding();
        unsigned char buffer[512] = {};
        QueryRequest* query = PrepareQuery(Dcb, ccb, nullptr, FileBothDirectoryInformation, buffer, sizeof(buffer));

        ShimPoolFailAt(site);
        ShimCallDriver(BlorgDirectoryControl, Volume, &query->Irp);
        Drain();
        ShimPoolFailAt(-1);

        EXPECT_EQ(1u, query->Irp.CompletionCount) << "allocation " << site;
        EXPECT_EQ(before, ShimPoolOutstanding()) << "leaked when allocation " << site << " failed";

        BlorgFreeFileContext(ccb, Volume);
    }
}

TEST_F(DirCtrlTest, AQueryThatMayNotWaitForAHeldDirectoryIsPosted)
{
    SeedListing(2, 1);

    unsigned char buffer[1024] = {};
    QueryRequest* query = PrepareQuery(Dcb, Ccb, nullptr, FileBothDirectoryInformation,
        buffer, sizeof(buffer));
    query->Irp.Flags = 0;

    KeEnterCriticalRegion();
    ExAcquireResourceSharedLite(Dcb->Header.Resource, TRUE);

    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgDirectoryControl, Volume, &query->Irp));
    EXPECT_EQ(0u, query->Irp.CompletionCount);

    ExReleaseResourceLite(Dcb->Header.Resource);
    KeLeaveCriticalRegion();

    ShimDrainWorkItems();

    EXPECT_EQ(1u, query->Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, query->Irp.IoStatus.Status);
    EXPECT_EQ(3u, Ccb->CurrentIndex);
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
        ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgDirectoryControl, Volume, &req->Irp))
            << "flags " << flags << ": a cached listing was posted rather than answered";
        EXPECT_TRUE(BooleanFlagOn(Ccb->Flags, CCB_FLAG_MATCH_ALL));
        EXPECT_EQ(3u, Ccb->CurrentIndex) << "flags " << flags;

        auto* first = reinterpret_cast<PFILE_BOTH_DIR_INFORMATION>(buffer);

        ASSERT_EQ(sizeof(L"file0.bin") - sizeof(WCHAR), first->FileNameLength);
        EXPECT_EQ(0, memcmp(first->FileName, L"file0.bin", first->FileNameLength));
    }
}

}
