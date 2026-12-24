//
// Coverage for the real FileInfo.c and VolumeInfo.c: every FILE_XXX_INFORMATION
// and FILE_FS_XXX_INFORMATION class the driver fills from the in-memory
// FCB/DCB or reports statically, plus the dispatch-entry device-type
// routing and buffer-size validation shared across them, and Security.c's
// answer to a security query. Both files were
// previously 0% -- unlike Create.c/Read.c, neither touches the network,
// or the cache manager, so these tests build a bare FCB/DCB
// and drive the real dispatch entry points directly.
//

#include <gtest/gtest.h>

#include <cwchar>
#include <memory>
#include <vector>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "DeviceKindScope.h"

namespace
{

const ULONGLONG kFileSize = 12345;

class FileInfoTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();

        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);
        global.VolumeDeviceObject = Volume;

        memset(&DiskDevice, 0, sizeof(DiskDevice));
        DiskDevice.DeviceType = FILE_DEVICE_DISK;

        //
        // Arbitrary and deliberately not any real FILE_* characteristic:
        // VolumeInfoQuery copies this field through
        // verbatim, so the assertion is a round trip, and a recognisable
        // sentinel makes that intent obvious where a mirrored real
        // constant would look like a second definition free to drift.
        //
        DiskDevice.Characteristics = 0x5AA5;
        global.DiskDeviceObject = &DiskDevice;

        UNICODE_STRING fileName = Path(L"\\media\\clip.bin");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&Fcb, (CSHORT)BLORGFS_FCB_SIGNATURE, &fileName, Volume, kFileSize));
        InitializeListHead(&Fcb->Links);
        Fcb->CreationTime = 100;
        Fcb->LastAccessedTime = 200;
        Fcb->LastModifiedTime = 300;

        UNICODE_STRING dirName = Path(L"\\media");
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateDCB(&Dcb, (CSHORT)BLORGFS_DCB_SIGNATURE, &dirName, Volume));
        InitializeListHead(&Dcb->Links);
        Dcb->CreationTime = 400;
        Dcb->LastAccessedTime = 500;
        Dcb->LastModifiedTime = 600;
    }

    void TearDown() override
    {
        global.VolumeDeviceObject = nullptr;

        BlorgFreeFileContext(Fcb, Volume);
        BlorgFreeFileContext(Dcb, Volume);
        StructsModelDestroyVolume(Volume);

        KmAssertQuiescent("FileInfoTest teardown");
    }

    static UNICODE_STRING Path(const wchar_t* path)
    {
        UNICODE_STRING name;
        name.Buffer = const_cast<PWSTR>(path);
        name.Length = (USHORT)(wcslen(path) * sizeof(wchar_t));
        name.MaximumLength = name.Length;
        return name;
    }

    //
    // One real QUERY_INFORMATION/QUERY_VOLUME_INFORMATION IRP. SystemBuffer
    // points straight at a caller-owned byte array (METHOD_BUFFERED-style,
    // matching how the real I/O manager hands these down) rather than
    // going through an MDL.
    //
    struct QueryRequest
    {
        FILE_OBJECT FileObject;
        IO_STACK_LOCATION Stack;
        IRP Irp;
    };

    //
    // Heap-stable and owned by the fixture (never returned by value): the
    // IRP and stack location self-reference &FileObject, and a struct
    // holding pointers into its own members goes stale the moment it is
    // copied -- NRVO eliding that copy is an optimisation the compiler is
    // free to skip, not a guarantee, and this Debug build does skip it.
    //
    QueryRequest* PrepareFileQuery(PVOID context, FILE_INFORMATION_CLASS infoClass,
        PVOID buffer, ULONG length)
    {
        Requests.push_back(std::make_unique<QueryRequest>());
        QueryRequest* req = Requests.back().get();
        memset(req, 0, sizeof(*req));

        req->FileObject.FsContext = context;
        req->FileObject.DeviceObject = Volume;
        req->Stack.MajorFunction = IRP_MJ_QUERY_INFORMATION;
        req->Stack.FileObject = &req->FileObject;
        req->Stack.DeviceObject = Volume;
        req->Stack.Parameters.QueryFile.FileInformationClass = infoClass;
        req->Stack.Parameters.QueryFile.Length = length;
        req->Irp.StackLocation = &req->Stack;
        req->Irp.AssociatedIrp.SystemBuffer = buffer;
        return req;
    }

    QueryRequest* PrepareSet(FILE_INFORMATION_CLASS infoClass, PVOID buffer, ULONG length)
    {
        QueryRequest* req = PrepareFileQuery(Fcb, infoClass, buffer, 0);

        req->Stack.MajorFunction = IRP_MJ_SET_INFORMATION;
        req->Stack.Parameters.SetFile.FileInformationClass = infoClass;
        req->Stack.Parameters.SetFile.Length = length;
        return req;
    }

    QueryRequest* PrepareVolumeQuery(FS_INFORMATION_CLASS infoClass, PVOID buffer, ULONG length)
    {
        Requests.push_back(std::make_unique<QueryRequest>());
        QueryRequest* req = Requests.back().get();
        memset(req, 0, sizeof(*req));

        req->FileObject.FsContext = Fcb;
        req->FileObject.DeviceObject = Volume;
        req->Stack.MajorFunction = IRP_MJ_QUERY_VOLUME_INFORMATION;
        req->Stack.FileObject = &req->FileObject;
        req->Stack.DeviceObject = Volume;
        req->Stack.Parameters.QueryVolume.FsInformationClass = infoClass;
        req->Stack.Parameters.QueryVolume.Length = length;
        req->Irp.StackLocation = &req->Stack;
        req->Irp.AssociatedIrp.SystemBuffer = buffer;
        return req;
    }

    //
    // IRP_MJ_QUERY_SECURITY is always neither I/O, so the descriptor goes
    // to Irp->UserBuffer.
    //
    QueryRequest* PrepareSecurityQuery(PVOID buffer, ULONG length)
    {
        Requests.push_back(std::make_unique<QueryRequest>());
        QueryRequest* req = Requests.back().get();
        memset(req, 0, sizeof(*req));

        req->FileObject.FsContext = Fcb;
        req->FileObject.DeviceObject = Volume;
        req->Stack.MajorFunction = IRP_MJ_QUERY_SECURITY;
        req->Stack.FileObject = &req->FileObject;
        req->Stack.DeviceObject = Volume;
        req->Stack.Parameters.QuerySecurity.SecurityInformation = DACL_SECURITY_INFORMATION;
        req->Stack.Parameters.QuerySecurity.Length = length;
        req->Irp.StackLocation = &req->Stack;
        req->Irp.UserBuffer = buffer;
        return req;
    }

    PDEVICE_OBJECT Volume = nullptr;
    PFCB Fcb = nullptr;
    PDCB Dcb = nullptr;
    std::vector<std::unique_ptr<QueryRequest>> Requests;
    DEVICE_OBJECT DiskDevice{};
};

///////////////////////////////////////////////////////////////////////////
// BlorgQueryInformation / FileInfoQuery
///////////////////////////////////////////////////////////////////////////

TEST_F(FileInfoTest, PositionInformationReportsCurrentByteOffset)
{
    FILE_POSITION_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Fcb, FilePositionInformation, &buffer, sizeof(buffer));
    req->FileObject.CurrentByteOffset.QuadPart = 42;

    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(42, buffer.CurrentByteOffset.QuadPart);
    EXPECT_EQ((ULONG_PTR)sizeof(buffer), req->Irp.IoStatus.Information);
}

TEST_F(FileInfoTest, PositionInformationTooSmallBufferIsRejected)
{
    FILE_POSITION_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Fcb, FilePositionInformation, &buffer, 2);

    EXPECT_EQ(STATUS_BUFFER_TOO_SMALL, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
}

//
// Setting the position of a handle opened for overlapped I/O reaches the
// driver; a synchronous handle's stops at the I/O manager. Refusing it
// failed every .NET FileStream opened for asynchronous reads.
//
TEST_F(FileInfoTest, SettingThePositionMovesTheHandle)
{
    FILE_POSITION_INFORMATION buffer{};
    buffer.CurrentByteOffset.QuadPart = 0x140000000;
    QueryRequest* req = PrepareSet(FilePositionInformation, &buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgSetInformation, Volume, &req->Irp));
    EXPECT_EQ(0x140000000, req->FileObject.CurrentByteOffset.QuadPart);
    EXPECT_EQ(1u, req->Irp.CompletionCount);
}

TEST_F(FileInfoTest, APositionTheHandleCannotHaveIsRefused)
{
    FILE_POSITION_INFORMATION buffer{};
    buffer.CurrentByteOffset.QuadPart = -1;
    QueryRequest* negative = PrepareSet(FilePositionInformation, &buffer, sizeof(buffer));
    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgSetInformation, Volume, &negative->Irp));

    const ULONG alignment = Volume->AlignmentRequirement;
    Volume->AlignmentRequirement = 511;
    buffer.CurrentByteOffset.QuadPart = 100;
    QueryRequest* unaligned = PrepareSet(FilePositionInformation, &buffer, sizeof(buffer));
    unaligned->FileObject.Flags = FO_NO_INTERMEDIATE_BUFFERING;
    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgSetInformation, Volume, &unaligned->Irp));
    EXPECT_EQ(0, unaligned->FileObject.CurrentByteOffset.QuadPart);

    QueryRequest* buffered = PrepareSet(FilePositionInformation, &buffer, sizeof(buffer));
    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgSetInformation, Volume, &buffered->Irp));
    Volume->AlignmentRequirement = alignment;

    QueryRequest* shortened = PrepareSet(FilePositionInformation, &buffer, 4);
    EXPECT_EQ(STATUS_INFO_LENGTH_MISMATCH, ShimCallDriver(BlorgSetInformation, Volume, &shortened->Irp));
}

TEST_F(FileInfoTest, NothingElseCanBeSet)
{
    FILE_BASIC_INFORMATION buffer{};
    QueryRequest* req = PrepareSet(FileBasicInformation, &buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgSetInformation, Volume, &req->Irp));
    EXPECT_EQ(1u, req->Irp.CompletionCount);
}

TEST_F(FileInfoTest, NameInformationCopiesTheFullPath)
{
    unsigned char storage[128] = {};
    auto* buffer = reinterpret_cast<PFILE_NAME_INFORMATION>(storage);
    QueryRequest* req = PrepareFileQuery(Fcb, FileNameInformation, buffer, sizeof(storage));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(Fcb->FullPath.Length, buffer->FileNameLength);
    EXPECT_EQ(0, memcmp(buffer->FileName, Fcb->FullPath.Buffer, Fcb->FullPath.Length));
}

TEST_F(FileInfoTest, NameInformationTooSmallForTheNameOverflows)
{
    unsigned char storage[sizeof(FILE_NAME_INFORMATION)] = {};
    auto* buffer = reinterpret_cast<PFILE_NAME_INFORMATION>(storage);
    QueryRequest* req = PrepareFileQuery(Fcb, FileNameInformation, buffer, sizeof(storage));
    ULONG nameRoom = sizeof(storage) - UFIELD_OFFSET(FILE_NAME_INFORMATION, FileName);
    ASSERT_LT(nameRoom, Fcb->FullPath.Length);

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(Fcb->FullPath.Length, buffer->FileNameLength)
        << "the caller sizes its retry from the full name length";
    EXPECT_EQ(0, memcmp(buffer->FileName, Fcb->FullPath.Buffer, nameRoom));
    EXPECT_EQ(UFIELD_OFFSET(FILE_NAME_INFORMATION, FileName) + nameRoom, req->Irp.IoStatus.Information);
}

TEST_F(FileInfoTest, BasicInformationReportsFileAttributesForAFile)
{
    FILE_BASIC_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Fcb, FileBasicInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(100, buffer.CreationTime.QuadPart);
    EXPECT_EQ(200, buffer.LastAccessTime.QuadPart);
    EXPECT_EQ(300, buffer.LastWriteTime.QuadPart);
    EXPECT_EQ((ULONG)FILE_ATTRIBUTE_NORMAL, buffer.FileAttributes);
}

TEST_F(FileInfoTest, BasicInformationReportsDirectoryAttributeForADcb)
{
    FILE_BASIC_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Dcb, FileBasicInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ((ULONG)FILE_ATTRIBUTE_DIRECTORY, buffer.FileAttributes);
}

TEST_F(FileInfoTest, StandardInformationReportsSizeAndDirectoryFlag)
{
    FILE_STANDARD_INFORMATION fileBuffer{};
    QueryRequest* fileReq = PrepareFileQuery(Fcb, FileStandardInformation, &fileBuffer, sizeof(fileBuffer));
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &fileReq->Irp));
    EXPECT_EQ((LONGLONG)kFileSize, fileBuffer.EndOfFile.QuadPart);
    EXPECT_FALSE(fileBuffer.Directory);

    FILE_STANDARD_INFORMATION dirBuffer{};
    QueryRequest* dirReq = PrepareFileQuery(Dcb, FileStandardInformation, &dirBuffer, sizeof(dirBuffer));
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &dirReq->Irp));
    EXPECT_TRUE(dirBuffer.Directory);
}

//
// The root is a directory of its own kind, and every other class tests for
// "not a file" to say so. FileAllInformation already reports the root as a
// directory, so a standard query answering otherwise contradicts it.
//
TEST_F(FileInfoTest, StandardInformationReportsTheRootAsADirectory)
{
    PDCB root = nullptr;
    UNICODE_STRING rootName = Path(L"\\");
    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateDCB(&root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, Volume));
    InitializeListHead(&root->Links);

    FILE_STANDARD_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(root, FileStandardInformation, &buffer, sizeof(buffer));
    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_TRUE(buffer.Directory);

    BlorgFreeFileContext(root, Volume);
}

TEST_F(FileInfoTest, EaInformationReportsZeroEaSize)
{
    FILE_EA_INFORMATION buffer{ 0xFFFFFFFF };
    QueryRequest* req = PrepareFileQuery(Fcb, FileEaInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(0u, buffer.EaSize);
}

TEST_F(FileInfoTest, AttributeTagInformationMatchesBasicInformation)
{
    FILE_ATTRIBUTE_TAG_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Dcb, FileAttributeTagInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ((ULONG)FILE_ATTRIBUTE_DIRECTORY, buffer.FileAttributes);
}

TEST_F(FileInfoTest, NetworkOpenInformationReportsTimesAndSize)
{
    FILE_NETWORK_OPEN_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Fcb, FileNetworkOpenInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(100, buffer.CreationTime.QuadPart);
    EXPECT_EQ((LONGLONG)kFileSize, buffer.EndOfFile.QuadPart);
}

//
// The existing size assertions above cannot catch a class reading the wrong
// field, because BlorgCreateFCB sets FileSize and AllocationSize equal, so
// both answers look right. This one drives them apart first.
//
// FileNetworkOpenInformation filled EndOfFile from AllocationSize, so it
// and FileStandardInformation could report a different end-of-file for the
// same file the moment the two stopped agreeing -- and it is
// FileNetworkOpenInformation that the loader and Explorer take as the fast
// path, so it is the one whose answer gets acted on. Both classes are
// queried here against the same FCB, and the assertion is that they agree
// with each other and with FileSize.
//
TEST_F(FileInfoTest, EndOfFileComesFromFileSizeNotAllocationSize)
{
    const LONGLONG allocation = (LONGLONG)kFileSize * 4;

    Fcb->Header.AllocationSize.QuadPart = allocation;

    FILE_NETWORK_OPEN_INFORMATION networkOpen{};
    QueryRequest* networkReq = PrepareFileQuery(Fcb, FileNetworkOpenInformation, &networkOpen, sizeof(networkOpen));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &networkReq->Irp));

    FILE_STANDARD_INFORMATION standard{};
    QueryRequest* standardReq = PrepareFileQuery(Fcb, FileStandardInformation, &standard, sizeof(standard));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &standardReq->Irp));

    EXPECT_EQ((LONGLONG)kFileSize, networkOpen.EndOfFile.QuadPart)
        << "FileNetworkOpenInformation reported the allocation size as end-of-file";
    EXPECT_EQ(standard.EndOfFile.QuadPart, networkOpen.EndOfFile.QuadPart)
        << "two classes disagreed about the end of the same file";

    EXPECT_EQ(allocation, networkOpen.AllocationSize.QuadPart)
        << "the allocation size itself must still be reported as such";

    Fcb->Header.AllocationSize.QuadPart = (LONGLONG)kFileSize;
}

TEST_F(FileInfoTest, AllInformationSucceedsWhenTheNameFits)
{
    unsigned char storage[512] = {};
    auto* buffer = reinterpret_cast<PFILE_ALL_INFORMATION>(storage);
    QueryRequest* req = PrepareFileQuery(Fcb, FileAllInformation, buffer, sizeof(storage));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ((LONGLONG)kFileSize, buffer->StandardInformation.EndOfFile.QuadPart);
    EXPECT_EQ(Fcb->FullPath.Length, buffer->NameInformation.FileNameLength);
    EXPECT_EQ(0, memcmp(buffer->NameInformation.FileName, Fcb->FullPath.Buffer, Fcb->FullPath.Length));
}

//
// A buffer that fits FILE_ALL_INFORMATION's fixed part but not the whole
// name must still report the fixed fields and the true name length,
// truncating only the copied name bytes -- the caller's contract for
// BUFFER_OVERFLOW on a variable-length trailer.
//
TEST_F(FileInfoTest, AllInformationOverflowsWhenTheNameDoesNotFitButFillsTheFixedPart)
{
    ULONG baseLength = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName);
    ULONG length = baseLength + 2;
    std::vector<unsigned char> storage(length, 0xCD);
    auto* buffer = reinterpret_cast<PFILE_ALL_INFORMATION>(storage.data());

    QueryRequest* req = PrepareFileQuery(Fcb, FileAllInformation, buffer, length);

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ((LONGLONG)kFileSize, buffer->StandardInformation.EndOfFile.QuadPart)
        << "the fixed-size sections must still be filled on a name overflow";
    EXPECT_EQ(Fcb->FullPath.Length, buffer->NameInformation.FileNameLength)
        << "the true name length must be reported even when truncated";
    EXPECT_EQ((ULONG_PTR)(baseLength + 2), req->Irp.IoStatus.Information);
}

TEST_F(FileInfoTest, StandardLinkInformationReportsOneLink)
{
    FILE_STANDARD_LINK_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Dcb, FileStandardLinkInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(1u, buffer.TotalNumberOfLinks);
    EXPECT_TRUE(buffer.Directory);
}

TEST_F(FileInfoTest, CaseSensitiveInformationReportsNoFlags)
{
    FILE_CASE_SENSITIVE_INFORMATION buffer{ 0xFFFFFFFF };
    QueryRequest* req = PrepareFileQuery(Fcb, FileCaseSensitiveInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(0u, buffer.Flags);
}

TEST_F(FileInfoTest, RemoteProtocolInformationIsAlwaysRejected)
{
    unsigned char buffer[64] = {};
    QueryRequest* req = PrepareFileQuery(Fcb, FileRemoteProtocolInformation, buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
}

TEST_F(FileInfoTest, UnhandledInformationClassIsRejectedWithNoBytesWritten)
{
    unsigned char buffer[256] = {};
    QueryRequest* req = PrepareFileQuery(Fcb, (FILE_INFORMATION_CLASS)999, buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
    EXPECT_EQ(0u, req->Irp.IoStatus.Information);
}

TEST_F(FileInfoTest, NonVolumeDeviceReturnsInvalidDeviceRequest)
{
    PDEVICE_OBJECT diskDevice = StructsModelCreateVolume();
    ASSERT_NE(nullptr, diskDevice);
    ScopedDeviceKind asDisk(&global.DiskDeviceObject, diskDevice);

    FILE_POSITION_INFORMATION buffer{};
    QueryRequest* req = PrepareFileQuery(Fcb, FilePositionInformation, &buffer, sizeof(buffer));
    req->Stack.DeviceObject = diskDevice;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgQueryInformation, diskDevice, &req->Irp));

    StructsModelDestroyVolume(diskDevice);
}

///////////////////////////////////////////////////////////////////////////
// BlorgQueryVolumeInformation / VolumeInfoQuery
///////////////////////////////////////////////////////////////////////////

TEST_F(FileInfoTest, FsVolumeInformationReportsLabelAndSerial)
{
    unsigned char storage[64] = {};
    auto* buffer = reinterpret_cast<PFILE_FS_VOLUME_INFORMATION>(storage);
    QueryRequest* req = PrepareVolumeQuery(FileFsVolumeInformation, buffer, sizeof(storage));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
    EXPECT_EQ(0x12345678u, buffer->VolumeSerialNumber);

    //
    // The length is pinned before it is used as the memcmp bound: a driver
    // that reported 0 (or a prefix) would otherwise make the name check
    // compare nothing and pass regardless of what was written.
    //
    ASSERT_EQ(sizeof(L"BLORGDRIVE") - sizeof(WCHAR), buffer->VolumeLabelLength);
    EXPECT_EQ(0, memcmp(buffer->VolumeLabel, L"BLORGDRIVE", buffer->VolumeLabelLength));
}

TEST_F(FileInfoTest, FsVolumeInformationTooSmallForLabelOverflows)
{
    unsigned char storage[sizeof(FILE_FS_VOLUME_INFORMATION)] = {};
    auto* buffer = reinterpret_cast<PFILE_FS_VOLUME_INFORMATION>(storage);
    QueryRequest* req = PrepareVolumeQuery(FileFsVolumeInformation, buffer, sizeof(storage));

    ULONG labelRoom = sizeof(storage) - FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel);

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
    EXPECT_EQ(sizeof(L"BLORGDRIVE") - sizeof(WCHAR), buffer->VolumeLabelLength)
        << "the caller sizes its retry from the full label length";
    EXPECT_EQ(0, memcmp(buffer->VolumeLabel, L"BLORGDRIVE", labelRoom));
    EXPECT_EQ(FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + labelRoom, req->Irp.IoStatus.Information);
}

TEST_F(FileInfoTest, FsSizeInformationReportsZeroedCapacity)
{
    FILE_FS_SIZE_INFORMATION buffer;
    memset(&buffer, 0xFF, sizeof(buffer));
    QueryRequest* req = PrepareVolumeQuery(FileFsSizeInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
    EXPECT_EQ(0u, static_cast<ULONG64>(buffer.TotalAllocationUnits.QuadPart)) << "capacity is unknown, not zero-by-accident";
    EXPECT_EQ(0u, static_cast<ULONG64>(buffer.AvailableAllocationUnits.QuadPart));
    EXPECT_EQ(512u, buffer.BytesPerSector);
    EXPECT_EQ(8u, buffer.SectorsPerAllocationUnit);
}

TEST_F(FileInfoTest, FsDeviceInformationReflectsTheDiskDeviceObject)
{
    FILE_FS_DEVICE_INFORMATION buffer{};
    QueryRequest* req = PrepareVolumeQuery(FileFsDeviceInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
    EXPECT_EQ((DEVICE_TYPE)FILE_DEVICE_DISK, buffer.DeviceType);
    EXPECT_EQ(DiskDevice.Characteristics, buffer.Characteristics)
        << "characteristics must be reported from the disk device object, not synthesized";
}

TEST_F(FileInfoTest, FsAttributeInformationReportsReadOnlyAndName)
{
    unsigned char storage[64] = {};
    auto* buffer = reinterpret_cast<PFILE_FS_ATTRIBUTE_INFORMATION>(storage);
    QueryRequest* req = PrepareVolumeQuery(FileFsAttributeInformation, buffer, sizeof(storage));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
    EXPECT_TRUE(BooleanFlagOn(buffer->FileSystemAttributes, FILE_READ_ONLY_VOLUME));

    //
    // Pinned for the same reason as the volume label above: the length is
    // driver-reported, so using it as the memcmp bound lets an empty name
    // pass the comparison it exists to make.
    //
    ASSERT_EQ(sizeof(L"BLORGFS") - sizeof(WCHAR), buffer->FileSystemNameLength);
    EXPECT_EQ(0, memcmp(buffer->FileSystemName, L"BLORGFS", buffer->FileSystemNameLength));
}

//
// The volume must not claim a case sensitivity it does not have. Every name
// comparison in this driver is case-insensitive, and
// FileCaseSensitiveInformation (CaseSensitiveInformationReportsNoFlags,
// above) already says so -- the attribute flag was the one place that said
// otherwise, which left the two query classes contradicting each other. An
// application that believes the flag and stops normalizing case gets silent
// aliasing: two names it treats as distinct open the same file.
//
TEST_F(FileInfoTest, FsAttributeInformationDoesNotClaimCaseSensitiveSearch)
{
    unsigned char storage[64] = {};
    auto* buffer = reinterpret_cast<PFILE_FS_ATTRIBUTE_INFORMATION>(storage);
    QueryRequest* req = PrepareVolumeQuery(FileFsAttributeInformation, buffer, sizeof(storage));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));

    EXPECT_FALSE(BooleanFlagOn(buffer->FileSystemAttributes, FILE_CASE_SENSITIVE_SEARCH))
        << "the volume advertised case-sensitive search while comparing case-insensitively";
    EXPECT_TRUE(BooleanFlagOn(buffer->FileSystemAttributes, FILE_CASE_PRESERVED_NAMES))
        << "names are still returned with their original case";
}

TEST_F(FileInfoTest, FsAttributeInformationTooSmallForNameOverflows)
{
    unsigned char storage[sizeof(FILE_FS_ATTRIBUTE_INFORMATION)] = {};
    auto* buffer = reinterpret_cast<PFILE_FS_ATTRIBUTE_INFORMATION>(storage);
    QueryRequest* req = PrepareVolumeQuery(FileFsAttributeInformation, buffer, sizeof(storage));
    ULONG nameRoom = sizeof(storage) - FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
    EXPECT_EQ(sizeof(L"BLORGFS") - sizeof(WCHAR), buffer->FileSystemNameLength)
        << "the caller sizes its retry from the full name length";
    EXPECT_EQ(0, memcmp(buffer->FileSystemName, L"BLORGFS", nameRoom));
    EXPECT_EQ(FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + nameRoom, req->Irp.IoStatus.Information);
}

TEST_F(FileInfoTest, FsFullSizeInformationReportsZeroedCapacity)
{
    //
    // Every field is poisoned before the call so a handler that leaves the
    // buffer untouched -- or fills only part of it -- cannot pass under the
    // zero-initialized default. The volume fronts a backend with no size
    // concept, so "unknown" must be explicit zeros, not residue.
    //
    FILE_FS_FULL_SIZE_INFORMATION buffer;
    memset(&buffer, 0xFF, sizeof(buffer));
    QueryRequest* req = PrepareVolumeQuery(FileFsFullSizeInformation, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));

    EXPECT_EQ(0u, static_cast<ULONG64>(buffer.TotalAllocationUnits.QuadPart)) << "capacity is unknown, not zero-by-accident";
    EXPECT_EQ(0u, static_cast<ULONG64>(buffer.ActualAvailableAllocationUnits.QuadPart));
    EXPECT_EQ(0u, static_cast<ULONG64>(buffer.CallerAvailableAllocationUnits.QuadPart));
    EXPECT_EQ(8u, buffer.SectorsPerAllocationUnit);
    EXPECT_EQ(512u, buffer.BytesPerSector);
}

TEST_F(FileInfoTest, FsFullSizeInformationExReportsZeroedCapacity)
{
    FILE_FS_FULL_SIZE_INFORMATION_EX buffer;
    memset(&buffer, 0xFF, sizeof(buffer));
    QueryRequest* req = PrepareVolumeQuery(FileFsFullSizeInformationEx, &buffer, sizeof(buffer));

    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));

    EXPECT_EQ(0, buffer.ActualTotalAllocationUnits) << "capacity is unknown, not zero-by-accident";
    EXPECT_EQ(0, buffer.ActualAvailableAllocationUnits);
    EXPECT_EQ(0, buffer.ActualPoolUnavailableAllocationUnits);
    EXPECT_EQ(0, buffer.CallerTotalAllocationUnits);
    EXPECT_EQ(0, buffer.CallerAvailableAllocationUnits);
    EXPECT_EQ(0, buffer.CallerPoolUnavailableAllocationUnits);
    EXPECT_EQ(0, buffer.UsedAllocationUnits);
    EXPECT_EQ(0, buffer.TotalReservedAllocationUnits);
    EXPECT_EQ(0, buffer.VolumeStorageReserveAllocationUnits);
    EXPECT_EQ(0, buffer.AvailableCommittedAllocationUnits);
    EXPECT_EQ(0, buffer.PoolAvailableAllocationUnits);
    EXPECT_EQ(8u, buffer.SectorsPerAllocationUnit);
    EXPECT_EQ(512u, buffer.BytesPerSector);
}

TEST_F(FileInfoTest, UnhandledFsInformationClassIsRejected)
{
    unsigned char buffer[64] = {};
    QueryRequest* req = PrepareVolumeQuery(FileFsObjectIdInformation, buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
}

TEST_F(FileInfoTest, VolumeInformationOnNonVolumeDeviceReturnsInvalidDeviceRequest)
{
    PDEVICE_OBJECT diskDevice = StructsModelCreateVolume();
    ASSERT_NE(nullptr, diskDevice);
    ScopedDeviceKind asDisk(&global.DiskDeviceObject, diskDevice);

    FILE_FS_SIZE_INFORMATION buffer{};
    QueryRequest* req = PrepareVolumeQuery(FileFsSizeInformation, &buffer, sizeof(buffer));
    req->Stack.DeviceObject = diskDevice;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgQueryVolumeInformation, diskDevice, &req->Irp));

    StructsModelDestroyVolume(diskDevice);
}

///////////////////////////////////////////////////////////////////////////
// What a reply may carry out of the pool
///////////////////////////////////////////////////////////////////////////

// The reply buffer is a pool block the I/O manager did not clear, and every
// byte below IoStatus.Information is copied to the caller. Each class is
// asked twice over blocks holding different bytes, so a byte the handler
// left alone, padding included, differs between the answers.
template <typename Query>
static void ExpectRepliesIndependentOfTheBuffer(const std::vector<int>& Classes, Query Ask)
{
    for (int infoClass : Classes)
    {
        alignas(8) UCHAR first[512];
        alignas(8) UCHAR second[512];
        memset(first, 0xAA, sizeof(first));
        memset(second, 0x55, sizeof(second));

        const ULONG_PTR firstBytes = Ask(infoClass, first);
        const ULONG_PTR secondBytes = Ask(infoClass, second);

        ASSERT_EQ(firstBytes, secondBytes) << "class " << infoClass;
        ASSERT_GT(firstBytes, 0u) << "class " << infoClass;

        for (ULONG_PTR i = 0; i < firstBytes; ++i)
        {
            ASSERT_EQ(first[i], second[i]) << "class " << infoClass << " left byte " << i << " unwritten";
        }
    }
}

TEST_F(FileInfoTest, NoFileClassReturnsAByteItDidNotWrite)
{
    ExpectRepliesIndependentOfTheBuffer(
        { FilePositionInformation, FileNameInformation, FileBasicInformation, FileStandardInformation,
          FileEaInformation, FileAttributeTagInformation, FileNetworkOpenInformation, FileAllInformation,
          FileStandardLinkInformation, FileCaseSensitiveInformation },
        [&](int Class, PUCHAR Buffer)
        {
            QueryRequest* req = PrepareFileQuery(Fcb, static_cast<FILE_INFORMATION_CLASS>(Class), Buffer, 512);
            EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryInformation, Volume, &req->Irp));
            return req->Irp.IoStatus.Information;
        });
}

TEST_F(FileInfoTest, NoVolumeClassReturnsAByteItDidNotWrite)
{
    ExpectRepliesIndependentOfTheBuffer(
        { FileFsVolumeInformation, FileFsSizeInformation, FileFsAttributeInformation,
          FileFsFullSizeInformation, FileFsFullSizeInformationEx },
        [&](int Class, PUCHAR Buffer)
        {
            QueryRequest* req = PrepareVolumeQuery(static_cast<FS_INFORMATION_CLASS>(Class), Buffer, 512);
            EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));
            return req->Irp.IoStatus.Information;
        });
}

///////////////////////////////////////////////////////////////////////////
// BlorgQuerySecurity / SecurityQueryVolume
///////////////////////////////////////////////////////////////////////////

TEST_F(FileInfoTest, SecurityQueryReturnsTheDescriptorItsBufferHolds)
{
    unsigned char buffer[64] = {};
    ShimSetSecurityDescriptorLength(48);
    QueryRequest* req = PrepareSecurityQuery(buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQuerySecurity, Volume, &req->Irp));
    EXPECT_EQ((ULONG_PTR)48, req->Irp.IoStatus.Information);

    ShimSetSecurityDescriptorLength(0);
}

//
// A buffer too small for the descriptor is a warning carrying the length
// needed, not an error: the I/O manager drops Information on an error, and
// a caller sizing its buffer from the first query would have nothing to
// retry with.
//
TEST_F(FileInfoTest, SecurityQueryTooSmallBufferReportsTheLengthNeeded)
{
    unsigned char buffer[16] = {};
    ShimSetSecurityDescriptorLength(48);
    QueryRequest* req = PrepareSecurityQuery(buffer, sizeof(buffer));

    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, ShimCallDriver(BlorgQuerySecurity, Volume, &req->Irp));
    EXPECT_EQ(STATUS_BUFFER_OVERFLOW, req->Irp.IoStatus.Status);
    EXPECT_EQ((ULONG_PTR)48, req->Irp.IoStatus.Information);

    ShimSetSecurityDescriptorLength(0);
}

//
// GetDiskFreeSpace and its callers take the cluster size as
// SectorsPerAllocationUnit * BytesPerSector and divide by it. Every size
// class reported both as zero, so a caller asking how many clusters a file
// needs divided by zero. The zeroed-capacity tests above pin each field;
// this one pins what a caller computes from each class, and that the
// sector matches the one IOCTL_DISK_GET_DRIVE_GEOMETRY reports.
//
TEST_F(FileInfoTest, EverySizeClassReportsAPageSizedClusterOfDiskSectors)
{
    FILE_FS_SIZE_INFORMATION size;
    memset(&size, 0, sizeof(size));
    QueryRequest* req = PrepareVolumeQuery(FileFsSizeInformation, &size, sizeof(size));
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));

    FILE_FS_FULL_SIZE_INFORMATION fullSize;
    memset(&fullSize, 0, sizeof(fullSize));
    req = PrepareVolumeQuery(FileFsFullSizeInformation, &fullSize, sizeof(fullSize));
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));

    FILE_FS_FULL_SIZE_INFORMATION_EX fullSizeEx;
    memset(&fullSizeEx, 0, sizeof(fullSizeEx));
    req = PrepareVolumeQuery(FileFsFullSizeInformationEx, &fullSizeEx, sizeof(fullSizeEx));
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgQueryVolumeInformation, Volume, &req->Irp));

    EXPECT_EQ(static_cast<ULONG>(BLORGFS_DISK_BYTES_PER_SECTOR), size.BytesPerSector);
    EXPECT_EQ(static_cast<ULONG>(PAGE_SIZE), size.SectorsPerAllocationUnit * size.BytesPerSector);
    EXPECT_EQ(static_cast<ULONG>(PAGE_SIZE), fullSize.SectorsPerAllocationUnit * fullSize.BytesPerSector);
    EXPECT_EQ(static_cast<ULONG>(PAGE_SIZE), fullSizeEx.SectorsPerAllocationUnit * fullSizeEx.BytesPerSector);
}

} // namespace
