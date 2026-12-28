#include <gtest/gtest.h>

#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <string>

extern "C" {
#include "SandboxSocket.h"

NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject);
}

#include "ListingBuilder.h"
#include "InsertUnderVcb.h"

namespace
{

class CreateDirectoryTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        SandboxInitialize();

        Volume = StructsModelCreateVolume();
        ASSERT_NE(nullptr, Volume);

        global.VolumeDeviceObject = Volume;

        memset(&DiskDevice, 0, sizeof(DiskDevice));
        memset(&DiskVpb, 0, sizeof(DiskVpb));
        DiskDevice.Vpb = &DiskVpb;
        global.DiskDeviceObject = &DiskDevice;

        ASSERT_EQ(STATUS_SUCCESS, BlorgNodeTableInit(Volume));

        UNICODE_STRING rootName = Path(L"\\");

        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateDCB(&Root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, Volume));
        ASSERT_EQ(STATUS_SUCCESS,
            BlorgCreateFCB(&Vcb, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, Volume, 0));

        BlorgGetVolumeDeviceExtension(Volume)->RootDcb = Root;
        BlorgGetVolumeDeviceExtension(Volume)->Vcb = Vcb;
    }

    void TearDown() override
    {
        ShimDrainWorkItems();

        BlorgNodeTableTeardown();

        FreeTree();

        BlorgPathCacheCleanup();

        StructsModelDestroyVolume(Volume);

        KmAssertQuiescent("CreateDirectoryTest teardown");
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

    PCOMMON_CONTEXT MakePublishedNode(const wchar_t* path, BOOLEAN IsDirectory)
    {
        DIRECTORY_ENTRY_METADATA meta = {};
        meta.Size = 4096;
        meta.IsDirectory = IsDirectory;

        UNICODE_STRING name = Path(path);
        PCOMMON_CONTEXT node = nullptr;

        EXPECT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &name, &meta, Volume, &node));

        if (node)
        {
            if (IsDirectory)
            {
                BlorgPathCacheInsertExists(&name, &meta, TicketNow());
            }
            else
            {
                BlorgPathCacheTakeTicket(&C_CAST(PFCB, node)->MetaTicket);
            }

            PublishIdle(node);
        }

        return node;
    }

    static void PublishListing(const wchar_t* dir, const wchar_t* fileName, const wchar_t* subdirName)
    {
        UNICODE_STRING dirName = Path(dir);
        PDIRECTORY_INFO listing = BuildSyntheticListingNamed(fileName, subdirName);

        ASSERT_NE(nullptr, listing);
        EXPECT_TRUE(BlorgPathCachePublishListing(&dirName, listing, TicketNow()));
        BlorgReleaseDirectoryInfo(listing);
    }

    static UNICODE_STRING Path(const wchar_t* path)
    {
        UNICODE_STRING name;
        name.Buffer = const_cast<PWSTR>(path);
        name.Length = (USHORT)(wcslen(path) * sizeof(wchar_t));
        name.MaximumLength = name.Length;
        return name;
    }

    static std::wstring Spelled(const UNICODE_STRING& name)
    {
        return std::wstring(name.Buffer, name.Length / sizeof(WCHAR));
    }

    static std::wstring Opened(const FILE_OBJECT& fileObject)
    {
        return Spelled(C_CAST(PCOMMON_CONTEXT, fileObject.FsContext)->FullPath);
    }

    struct CreateOpener
    {
        FILE_OBJECT FileObject;
        IO_SECURITY_CONTEXT SecurityContext;
        IO_STACK_LOCATION CreateStack;
        IRP CreateIrp;
        IO_STACK_LOCATION CleanupStack;
        IRP CleanupIrp;
        IO_STACK_LOCATION CloseStack;
        IRP CloseIrp;
        WCHAR Name[64];
    };

    void PrepareOpener(CreateOpener* opener, const UNICODE_STRING& path,
        ACCESS_MASK desiredAccess, USHORT shareAccess, ULONG extraOptions)
    {
        memset(opener, 0, sizeof(*opener));

        ASSERT_LE(path.Length, sizeof(opener->Name));
        memcpy(opener->Name, path.Buffer, path.Length);

        opener->FileObject.FileName = path;
        opener->FileObject.FileName.Buffer = opener->Name;
        opener->FileObject.DeviceObject = Volume;

        opener->SecurityContext.DesiredAccess = desiredAccess;

        opener->CreateStack.MajorFunction = IRP_MJ_CREATE;
        opener->CreateStack.FileObject = &opener->FileObject;
        opener->CreateStack.DeviceObject = Volume;
        opener->CreateStack.Parameters.Create.Options = ((ULONG)FILE_OPEN << 24) | extraOptions;
        opener->CreateStack.Parameters.Create.ShareAccess = shareAccess;
        opener->CreateStack.Parameters.Create.SecurityContext = &opener->SecurityContext;
        opener->CreateIrp.StackLocation = &opener->CreateStack;

        opener->CleanupStack.MajorFunction = IRP_MJ_CLEANUP;
        opener->CleanupStack.FileObject = &opener->FileObject;
        opener->CleanupStack.DeviceObject = Volume;
        opener->CleanupIrp.StackLocation = &opener->CleanupStack;

        opener->CloseStack.MajorFunction = IRP_MJ_CLOSE;
        opener->CloseStack.FileObject = &opener->FileObject;
        opener->CloseStack.DeviceObject = Volume;
        opener->CloseIrp.StackLocation = &opener->CloseStack;
    }

    void CloseOpener(CreateOpener* opener)
    {
        ShimCallDriver(BlorgCleanup, Volume, &opener->CleanupIrp);
        ShimCallDriver(BlorgClose, Volume, &opener->CloseIrp);
    }

    static const USHORT kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

    PDEVICE_OBJECT Volume = nullptr;
    PDCB Root = nullptr;
    PFCB Vcb = nullptr;
    DEVICE_OBJECT DiskDevice{};
    VPB DiskVpb{};
};

TEST_F(CreateDirectoryTest, OpenExistingDcbSucceedsWithReadOnlyAccessMask)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, node);

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media"),
        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE, kShareAll, 0);

    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(node, opener.FileObject.FsContext);
    EXPECT_NE(nullptr, opener.FileObject.FsContext2)
        << "CreateOpenNode must allocate a CCB for the directory handle";
    EXPECT_EQ((ULONG_PTR)FILE_OPENED, opener.CreateIrp.IoStatus.Information);

    CloseOpener(&opener);
}

TEST_F(CreateDirectoryTest, AColdDirectoryOpenTakesTheTimesTheServerReported)
{
    const struct
    {
        const wchar_t* Name;
        ULONGLONG Created;
    } directories[] = { { L"\\media\\movies", 40 }, { L"\\media", 10 } };

    for (const auto& directory : directories)
    {
        DIRECTORY_ENTRY_METADATA meta = {};
        meta.IsDirectory = TRUE;
        meta.CreationTime = directory.Created;
        meta.LastAccessedTime = directory.Created + 1;
        meta.LastModifiedTime = directory.Created + 2;

        UNICODE_STRING path = Path(directory.Name);
        BlorgPathCacheInsertExists(&path, &meta, TicketNow());

        CreateOpener opener;
        PrepareOpener(&opener, path, FILE_LIST_DIRECTORY, kShareAll, 0);
        ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);
        ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);

        const COMMON_CONTEXT* node = static_cast<const COMMON_CONTEXT*>(opener.FileObject.FsContext);
        EXPECT_EQ(meta.CreationTime, (ULONGLONG)node->CreationTime);
        EXPECT_EQ(meta.LastAccessedTime, (ULONGLONG)node->LastAccessedTime);
        EXPECT_EQ(meta.LastModifiedTime, (ULONGLONG)node->LastModifiedTime);

        CloseOpener(&opener);
    }
}

TEST_F(CreateDirectoryTest, DirectoryReadOnlyMaskAllowsChildMutationBitsThatFileMaskDenies)
{
    PCOMMON_CONTEXT dir = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, dir);
    PCOMMON_CONTEXT file = MakePublishedNode(L"\\clip.bin", FALSE);
    ASSERT_NE(nullptr, file);

    const ACCESS_MASK childMutationBits = FILE_ADD_SUBDIRECTORY | FILE_ADD_FILE | FILE_DELETE_CHILD;

    CreateOpener dirOpener;
    PrepareOpener(&dirOpener, Path(L"\\media"), childMutationBits, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &dirOpener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, dirOpener.CreateIrp.IoStatus.Status)
        << "FILE_ADD_SUBDIRECTORY/FILE_ADD_FILE/FILE_DELETE_CHILD are inside "
           "the directory mask";

    CloseOpener(&dirOpener);

    CreateOpener fileOpener;
    PrepareOpener(&fileOpener, Path(L"\\clip.bin"), childMutationBits, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &fileOpener.CreateIrp);

    EXPECT_EQ(STATUS_ACCESS_DENIED, fileOpener.CreateIrp.IoStatus.Status)
        << "the same bits are outside the file mask -- a "
           "file has no children to add or delete";
    EXPECT_EQ(nullptr, fileOpener.FileObject.FsContext);
}

TEST_F(CreateDirectoryTest, MaximumAllowedIsInsideTheReadOnlyMask)
{
    PCOMMON_CONTEXT dir = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, dir);
    PCOMMON_CONTEXT file = MakePublishedNode(L"\\clip.bin", FALSE);
    ASSERT_NE(nullptr, file);

    CreateOpener dirOpener;
    PrepareOpener(&dirOpener, Path(L"\\media"), MAXIMUM_ALLOWED, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &dirOpener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, dirOpener.CreateIrp.IoStatus.Status)
        << "a directory opened with MAXIMUM_ALLOWED was refused a read handle";

    CloseOpener(&dirOpener);

    CreateOpener fileOpener;
    PrepareOpener(&fileOpener, Path(L"\\clip.bin"), MAXIMUM_ALLOWED, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &fileOpener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, fileOpener.CreateIrp.IoStatus.Status)
        << "a file opened with MAXIMUM_ALLOWED was refused a read handle";

    CloseOpener(&fileOpener);
}

TEST_F(CreateDirectoryTest, ReadOnlyAccessMaskIsDecidedBitByBit)
{
    const ACCESS_MASK permittedOnAFile =
        DELETE | READ_CONTROL | WRITE_OWNER | WRITE_DAC | SYNCHRONIZE |
        ACCESS_SYSTEM_SECURITY | FILE_READ_DATA | FILE_READ_EA | FILE_WRITE_EA |
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_EXECUTE |
        FILE_LIST_DIRECTORY | FILE_TRAVERSE | MAXIMUM_ALLOWED;

    const ACCESS_MASK permittedOnADirectory =
        permittedOnAFile | FILE_ADD_SUBDIRECTORY | FILE_ADD_FILE | FILE_DELETE_CHILD;

    PCOMMON_CONTEXT dir = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, dir);
    PCOMMON_CONTEXT file = MakePublishedNode(L"\\clip.bin", FALSE);
    ASSERT_NE(nullptr, file);

    for (int bit = 0; bit < 32; ++bit)
    {
        const ACCESS_MASK mask = (ACCESS_MASK)(1u << bit);

        CreateOpener fileOpener;
        PrepareOpener(&fileOpener, Path(L"\\clip.bin"), mask, kShareAll, 0);
        ShimCallDriver(BlorgCreate, Volume, &fileOpener.CreateIrp);

        const NTSTATUS expectedOnAFile =
            (mask & permittedOnAFile) ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;

        EXPECT_EQ(expectedOnAFile, fileOpener.CreateIrp.IoStatus.Status)
            << "file open with access bit 0x" << std::hex << mask;

        if (NT_SUCCESS(fileOpener.CreateIrp.IoStatus.Status))
        {
            CloseOpener(&fileOpener);
        }

        CreateOpener dirOpener;
        PrepareOpener(&dirOpener, Path(L"\\media"), mask, kShareAll, 0);
        ShimCallDriver(BlorgCreate, Volume, &dirOpener.CreateIrp);

        const NTSTATUS expectedOnADirectory =
            (mask & permittedOnADirectory) ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;

        EXPECT_EQ(expectedOnADirectory, dirOpener.CreateIrp.IoStatus.Status)
            << "directory open with access bit 0x" << std::hex << mask;

        if (NT_SUCCESS(dirOpener.CreateIrp.IoStatus.Status))
        {
            CloseOpener(&dirOpener);
        }
    }

    CreateOpener wholeMask;
    PrepareOpener(&wholeMask, Path(L"\\clip.bin"), permittedOnAFile, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &wholeMask.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, wholeMask.CreateIrp.IoStatus.Status)
        << "the permitted set must be accepted in full, not only one bit at a time";

    CloseOpener(&wholeMask);
}

TEST_F(CreateDirectoryTest, OpenExistingDcbDeniesAccessOutsideReadOnlyMask)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, node);

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media"), GENERIC_WRITE, kShareAll, 0);

    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);

    EXPECT_EQ(STATUS_ACCESS_DENIED, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(nullptr, opener.FileObject.FsContext)
        << "a denied open must not wire up the file object";
    EXPECT_EQ(0, node->RefCount)
        << "CreateIsAccessPermitted must reject before CreateOpenNode takes a reference";
}

TEST_F(CreateDirectoryTest, AnOpenThatWouldRenameOrDeleteIsRefusedAsWriteProtected)
{
    MakePublishedNode(L"\\media", TRUE);

    for (const bool rename : { true, false })
    {
        CreateOpener opener;
        PrepareOpener(&opener, Path(L"\\media"), DELETE | SYNCHRONIZE, kShareAll, rename ? 0 : FILE_DELETE_ON_CLOSE);
        opener.CreateStack.Flags = rename ? SL_OPEN_TARGET_DIRECTORY : 0;

        EXPECT_EQ(STATUS_MEDIA_WRITE_PROTECTED, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));
        EXPECT_EQ(nullptr, opener.FileObject.FsContext);
    }
}

TEST_F(CreateDirectoryTest, OpenRootDcbSucceedsWithReadOnlyAccessMask)
{
    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\"), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, 0);

    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(Root, opener.FileObject.FsContext);
    EXPECT_NE(nullptr, opener.FileObject.FsContext2)
        << "the root's handle needs a CCB like any other directory's";

    CloseOpener(&opener);
}

TEST_F(CreateDirectoryTest, OpenRootDcbDeniesAccessOutsideReadOnlyMask)
{
    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\"), GENERIC_WRITE, kShareAll, 0);

    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);

    EXPECT_EQ(STATUS_ACCESS_DENIED, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(nullptr, opener.FileObject.FsContext);
}

TEST_F(CreateDirectoryTest, SharingViolationOnDirectoryOpenTriggersOplockBreakAndPreservesStatus)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\media\\locked", TRUE);
    ASSERT_NE(nullptr, node);

    CreateOpener first;
    PrepareOpener(&first, Path(L"\\media\\locked"), FILE_LIST_DIRECTORY, 0 /* exclusive */, 0);
    ShimCallDriver(BlorgCreate, Volume, &first.CreateIrp);
    ASSERT_EQ(STATUS_SUCCESS, first.CreateIrp.IoStatus.Status);

    CreateOpener second;
    PrepareOpener(&second, Path(L"\\media\\locked"), FILE_LIST_DIRECTORY, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &second.CreateIrp);

    EXPECT_EQ(STATUS_SHARING_VIOLATION, second.CreateIrp.IoStatus.Status);
    EXPECT_EQ(nullptr, second.FileObject.FsContext2)
        << "a failed directory open must not leak the CCB CreateOpenNode "
           "allocated before the share-access check failed";

    PDCB dcb = C_CAST(PDCB, node);
    EXPECT_EQ(1u, dcb->ShareAccess.OpenCount)
        << "the second, rejected opener must not have been counted";
    EXPECT_EQ(1, node->RefCount);

    CloseOpener(&first);
}

TEST_F(CreateDirectoryTest, SharingViolationWithCompleteIfOplockedSkipsTheOplockBreak)
{
    PCOMMON_CONTEXT node = MakePublishedNode(L"\\media\\locked", TRUE);
    ASSERT_NE(nullptr, node);

    CreateOpener first;
    PrepareOpener(&first, Path(L"\\media\\locked"), FILE_LIST_DIRECTORY, 0 /* exclusive */, 0);
    ShimCallDriver(BlorgCreate, Volume, &first.CreateIrp);
    ASSERT_EQ(STATUS_SUCCESS, first.CreateIrp.IoStatus.Status);

    CreateOpener second;
    PrepareOpener(&second, Path(L"\\media\\locked"), FILE_LIST_DIRECTORY, kShareAll,
        FILE_COMPLETE_IF_OPLOCKED);
    ShimCallDriver(BlorgCreate, Volume, &second.CreateIrp);

    EXPECT_EQ(STATUS_SHARING_VIOLATION, second.CreateIrp.IoStatus.Status);

    CloseOpener(&first);
}

TEST_F(CreateDirectoryTest, NewSubdirectoryResolvedThroughCachedParentListingIsOpenedAndPublished)
{
    PCOMMON_CONTEXT parent = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, parent);

    PublishListing(L"\\media", L"clip.bin", L"movies");

    CreateOpener dirOpener;
    PrepareOpener(&dirOpener, Path(L"\\media\\movies"), FILE_LIST_DIRECTORY, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &dirOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, dirOpener.CreateIrp.IoStatus.Status);
    ASSERT_NE(nullptr, dirOpener.FileObject.FsContext);
    EXPECT_EQ(BLORGFS_DCB_SIGNATURE, GET_NODE_TYPE(dirOpener.FileObject.FsContext))
        << "CreateFindEntryByName's subdirectory match must produce IsDirectory=TRUE";

    CloseOpener(&dirOpener);

    CreateOpener fileOpener;
    PrepareOpener(&fileOpener, Path(L"\\media\\clip.bin"), FILE_READ_DATA, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &fileOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, fileOpener.CreateIrp.IoStatus.Status);
    ASSERT_NE(nullptr, fileOpener.FileObject.FsContext);
    EXPECT_EQ(BLORGFS_FCB_SIGNATURE, GET_NODE_TYPE(fileOpener.FileObject.FsContext));

    CloseOpener(&fileOpener);
}

TEST_F(CreateDirectoryTest, LeafNotInCachedParentListingReturnsObjectNameNotFound)
{
    PCOMMON_CONTEXT parent = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, parent);

    PublishListing(L"\\media", L"clip.bin", L"movies");

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media\\ghost"), FILE_LIST_DIRECTORY, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);

    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, opener.CreateIrp.IoStatus.Status)
        << "a leaf absent from both loops of a resolved listing must fail "
           "without falling through to a network lookup";
}

TEST_F(CreateDirectoryTest, EntrySeededFromACachedListingIsAsOldAsTheListing)
{
    constexpr ULONG64 kSecond = 10ULL * 1000ULL * 1000ULL;

    PCOMMON_CONTEXT parent = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, parent);

    PublishListing(L"\\media", L"clip.bin", L"movies");
    ShimAdvanceInterruptTime(3 * kSecond);

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media\\movies"), FILE_LIST_DIRECTORY, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);
    ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    CloseOpener(&opener);

    ShimAdvanceInterruptTime(2 * kSecond);

    UNICODE_STRING movies = Path(L"\\media\\movies");
    EXPECT_EQ(PathCacheMiss, BlorgPathCacheLookup(&movies, nullptr, nullptr, nullptr))
        << "the listing was fetched five seconds ago, past the four the cache trusts";
}

TEST_F(CreateDirectoryTest, RelativeOpenBuildsJoinedPathWithinItsAllocation)
{
    PCOMMON_CONTEXT parent = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, parent);

    PCOMMON_CONTEXT leaf = MakePublishedNode(L"\\media\\clip.bin", FALSE);
    ASSERT_NE(nullptr, leaf);

    CreateOpener parentOpener;
    PrepareOpener(&parentOpener, Path(L"\\media"), FILE_LIST_DIRECTORY | FILE_TRAVERSE, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &parentOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, parentOpener.CreateIrp.IoStatus.Status);

    CreateOpener relativeOpener;
    PrepareOpener(&relativeOpener, Path(L"clip.bin"), FILE_READ_DATA, kShareAll, 0);
    relativeOpener.FileObject.RelatedFileObject = &parentOpener.FileObject;

    ShimCallDriver(BlorgCreate, Volume, &relativeOpener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, relativeOpener.CreateIrp.IoStatus.Status)
        << "\"clip.bin\" relative to a handle on \\media must resolve to \\media\\clip.bin";
    EXPECT_EQ(leaf, relativeOpener.FileObject.FsContext)
        << "the relative open resolved to a different node than the absolute path does";

    CloseOpener(&relativeOpener);
    CloseOpener(&parentOpener);
}

TEST_F(CreateDirectoryTest, AnEmptyNameRelativeToAFileOpensThatFile)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));
    PCOMMON_CONTEXT file = MakePublishedNode(L"\\media\\clip.bin", FALSE);
    ASSERT_NE(nullptr, file);

    CreateOpener first;
    PrepareOpener(&first, Path(L"\\media\\clip.bin"), FILE_READ_DATA, kShareAll, 0);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCreate, Volume, &first.CreateIrp));

    CreateOpener reopened;
    PrepareOpener(&reopened, Path(L""), FILE_READ_DATA, kShareAll, 0);
    reopened.FileObject.RelatedFileObject = &first.FileObject;
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCreate, Volume, &reopened.CreateIrp));
    EXPECT_EQ(file, reopened.FileObject.FsContext);

    CreateOpener below;
    PrepareOpener(&below, Path(L"x"), FILE_READ_DATA, kShareAll, 0);
    below.FileObject.RelatedFileObject = &first.FileObject;
    EXPECT_EQ(STATUS_INVALID_PARAMETER, ShimCallDriver(BlorgCreate, Volume, &below.CreateIrp));

    CloseOpener(&reopened);
    CloseOpener(&first);
}

TEST_F(CreateDirectoryTest, RootRelativeOpenDoesNotDoubleTheSeparator)
{
    PCOMMON_CONTEXT leaf = MakePublishedNode(L"\\clip.bin", FALSE);
    ASSERT_NE(nullptr, leaf);

    CreateOpener rootOpener;
    PrepareOpener(&rootOpener, Path(L"\\"), FILE_LIST_DIRECTORY | FILE_TRAVERSE, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &rootOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, rootOpener.CreateIrp.IoStatus.Status);

    CreateOpener relativeOpener;
    PrepareOpener(&relativeOpener, Path(L"clip.bin"), FILE_READ_DATA, kShareAll, 0);
    relativeOpener.FileObject.RelatedFileObject = &rootOpener.FileObject;

    ShimCallDriver(BlorgCreate, Volume, &relativeOpener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, relativeOpener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(leaf, relativeOpener.FileObject.FsContext)
        << "a doubled separator resolves to a path no absolute open ever produces";

    CloseOpener(&relativeOpener);
    CloseOpener(&rootOpener);
}

TEST_F(CreateDirectoryTest, ColdRelativeOpenWalksFromTheRootNotTheParent)
{
    PCOMMON_CONTEXT parent = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, parent);

    ASSERT_NE(nullptr, MakePublishedNode(L"\\media\\media", TRUE));

    PCOMMON_CONTEXT nested = MakePublishedNode(L"\\media\\media\\clip.bin", FALSE);
    ASSERT_NE(nullptr, nested);

    PublishListing(L"\\media", L"clip.bin", L"media");

    CreateOpener parentOpener;
    PrepareOpener(&parentOpener, Path(L"\\media"), FILE_LIST_DIRECTORY | FILE_TRAVERSE, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &parentOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, parentOpener.CreateIrp.IoStatus.Status);

    CreateOpener relativeOpener;
    PrepareOpener(&relativeOpener, Path(L"clip.bin"), FILE_READ_DATA, kShareAll, 0);
    relativeOpener.FileObject.RelatedFileObject = &parentOpener.FileObject;

    ShimCallDriver(BlorgCreate, Volume, &relativeOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, relativeOpener.CreateIrp.IoStatus.Status);

    PFCB opened = C_CAST(PFCB, relativeOpener.FileObject.FsContext);
    ASSERT_NE(nullptr, opened);
    EXPECT_NE(nested, C_CAST(PCOMMON_CONTEXT, opened))
        << "the open of \\media\\clip.bin was answered with \\media\\media\\clip.bin";

    UNICODE_STRING expected = Path(L"\\media\\clip.bin");
    EXPECT_TRUE(RtlEqualUnicodeString(&expected, &opened->FullPath, TRUE));
    EXPECT_EQ(parent, C_CAST(PCOMMON_CONTEXT, opened->ParentDcb));
    EXPECT_EQ(2048, opened->Header.FileSize.QuadPart)
        << "the size must come from \\media's listing entry";

    CloseOpener(&relativeOpener);
    CloseOpener(&parentOpener);
}

TEST_F(CreateDirectoryTest, RelativeOpenAgainstARelativelyOpenedDirectoryUsesItsFullPath)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media\\movies", TRUE));

    PCOMMON_CONTEXT leaf = MakePublishedNode(L"\\media\\movies\\clip.bin", FALSE);
    ASSERT_NE(nullptr, leaf);

    CreateOpener mediaOpener;
    PrepareOpener(&mediaOpener, Path(L"\\media"), FILE_LIST_DIRECTORY | FILE_TRAVERSE, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &mediaOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, mediaOpener.CreateIrp.IoStatus.Status);

    CreateOpener moviesOpener;
    PrepareOpener(&moviesOpener, Path(L"movies"), FILE_LIST_DIRECTORY | FILE_TRAVERSE, kShareAll, 0);
    moviesOpener.FileObject.RelatedFileObject = &mediaOpener.FileObject;
    ShimCallDriver(BlorgCreate, Volume, &moviesOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, moviesOpener.CreateIrp.IoStatus.Status);

    CreateOpener leafOpener;
    PrepareOpener(&leafOpener, Path(L"clip.bin"), FILE_READ_DATA, kShareAll, 0);
    leafOpener.FileObject.RelatedFileObject = &moviesOpener.FileObject;
    ShimCallDriver(BlorgCreate, Volume, &leafOpener.CreateIrp);

    EXPECT_EQ(STATUS_SUCCESS, leafOpener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(leaf, leafOpener.FileObject.FsContext);

    if (NT_SUCCESS(leafOpener.CreateIrp.IoStatus.Status))
    {
        CloseOpener(&leafOpener);
    }

    CloseOpener(&moviesOpener);
    CloseOpener(&mediaOpener);
}

TEST_F(CreateDirectoryTest, ANameIsCheckedBeforeItIsLookedUp)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media\\clip.bin", FALSE));
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media\\what? a: b.bin", FALSE));

    const struct
    {
        const wchar_t* Name;
        NTSTATUS       Expected;
    } opens[] =
    {
        { L"\\media\\clip.bin", STATUS_SUCCESS },
        { L"\\media\\clip.bin::$data", STATUS_SUCCESS },
        { L"\\media\\what? a: b.bin", STATUS_SUCCESS },
        { L"\\media\\", STATUS_SUCCESS },
        { L"\\media\\clip.bin\\", STATUS_NOT_A_DIRECTORY },
        { L"\\media::$DATA", STATUS_FILE_IS_A_DIRECTORY },
        { L"\\::$DATA", STATUS_FILE_IS_A_DIRECTORY },
        { L"::$DATA", STATUS_OBJECT_NAME_INVALID },
        { L"media", STATUS_OBJECT_NAME_INVALID },
        { L"\\\\media", STATUS_OBJECT_NAME_INVALID },
        { L"\\media\\\\clip.bin", STATUS_OBJECT_NAME_INVALID },
        { L"\\media\\\\", STATUS_OBJECT_NAME_INVALID },
        { L"\\media\\.\\clip.bin", STATUS_OBJECT_NAME_INVALID },
        { L"\\media\\..\\media\\clip.bin", STATUS_OBJECT_NAME_INVALID },
        { L"\\media\\..", STATUS_OBJECT_NAME_INVALID },
        { L"\\media/clip.bin", STATUS_OBJECT_NAME_INVALID }
    };

    for (const auto& open : opens)
    {
        SCOPED_TRACE(::testing::Message() << open.Name);

        CreateOpener opener;
        PrepareOpener(&opener, Path(open.Name), FILE_READ_DATA, kShareAll, 0);

        EXPECT_EQ(open.Expected, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));

        if (STATUS_SUCCESS == open.Expected)
        {
            CloseOpener(&opener);
        }
    }
}

TEST_F(CreateDirectoryTest, ARelativeNameIsCheckedWithItsJoinedPathFreed)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));

    CreateOpener parent;
    PrepareOpener(&parent, Path(L"\\media"), FILE_LIST_DIRECTORY, kShareAll, 0);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCreate, Volume, &parent.CreateIrp));

    const size_t before = ShimPoolOutstanding();

    CreateOpener child;
    PrepareOpener(&child, Path(L"..\\media"), FILE_READ_DATA, kShareAll, 0);
    child.FileObject.RelatedFileObject = &parent.FileObject;

    EXPECT_EQ(STATUS_OBJECT_NAME_INVALID, ShimCallDriver(BlorgCreate, Volume, &child.CreateIrp));
    EXPECT_EQ(before, ShimPoolOutstanding());

    CloseOpener(&parent);
}

TEST_F(CreateDirectoryTest, AnOpenByFileIdIsRefusedNotReadAsAName)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media"), FILE_READ_DATA, kShareAll, FILE_OPEN_BY_FILE_ID);

    EXPECT_EQ(STATUS_NOT_IMPLEMENTED, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));
}

TEST_F(CreateDirectoryTest, RelativeOpenThatAsksTheServerFreesItsJoinedPath)
{
    PCOMMON_CONTEXT parent = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, parent);

    CreateOpener parentOpener;
    PrepareOpener(&parentOpener, Path(L"\\media"), FILE_LIST_DIRECTORY | FILE_TRAVERSE, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &parentOpener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, parentOpener.CreateIrp.IoStatus.Status);

    const size_t before = ShimPoolOutstanding();

    CreateOpener missOpener;
    PrepareOpener(&missOpener, Path(L"nowhere.bin"), FILE_READ_DATA, kShareAll, 0);
    missOpener.FileObject.RelatedFileObject = &parentOpener.FileObject;

    ShimFailNextWorkItem();
    ShimCallDriver(BlorgCreate, Volume, &missOpener.CreateIrp);

    ASSERT_EQ(STATUS_INSUFFICIENT_RESOURCES, missOpener.CreateIrp.IoStatus.Status)
        << "this test needs the create to reach the lookup and be refused there";

    EXPECT_EQ(before, ShimPoolOutstanding())
        << "the joined path was not freed";

    CloseOpener(&parentOpener);
}

TEST_F(CreateDirectoryTest, AFolderFoundWhereAFileWasTakesItsPlace)
{
    PCOMMON_CONTEXT dir = MakePublishedNode(L"\\media", TRUE);
    ASSERT_NE(nullptr, dir);

    PCOMMON_CONTEXT file = MakePublishedNode(L"\\media\\clip.bin", FALSE);
    ASSERT_NE(nullptr, file);

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 128;
    meta.IsDirectory = FALSE;

    UNICODE_STRING throughTheFile = Path(L"\\media\\clip.bin\\inner.bin");
    PCOMMON_CONTEXT inserted = reinterpret_cast<PCOMMON_CONTEXT>(~0ull);

    NTSTATUS status = InsertUnderVcb(Root, &throughTheFile, &meta, Volume, &inserted);

    EXPECT_EQ(STATUS_SUCCESS, status);
    EXPECT_EQ(inserted, BlorgSearchByPath(Root, &throughTheFile));

    UNICODE_STRING filePath = Path(L"\\media\\clip.bin");
    EXPECT_EQ(C_CAST(PCOMMON_CONTEXT, inserted->ParentDcb), BlorgSearchByPath(Root, &filePath));
    EXPECT_EQ(nullptr, BlorgNodeTableLookup(&filePath)) << "the file is still opened by its path";

    UNICODE_STRING mediaPath = Path(L"\\media");
    EXPECT_EQ(dir, BlorgSearchByPath(Root, &mediaPath));
}

TEST_F(CreateDirectoryTest, InsertByPathTreatsAnExistingFileLeafAsAlreadyPresent)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));

    PCOMMON_CONTEXT file = MakePublishedNode(L"\\media\\clip.bin", FALSE);
    ASSERT_NE(nullptr, file);

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 128;
    meta.IsDirectory = FALSE;

    UNICODE_STRING samePath = Path(L"\\media\\clip.bin");
    PCOMMON_CONTEXT inserted = reinterpret_cast<PCOMMON_CONTEXT>(~0ull);

    EXPECT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &samePath, &meta, Volume, &inserted));
    EXPECT_EQ(nullptr, inserted) << "nothing new is created for a path that already resolves";
}

TEST_F(CreateDirectoryTest, FailedColdOpenDefersItsInsertedNodeForReap)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 1024;

    UNICODE_STRING clipPath = Path(L"\\clip.bin");

    PCOMMON_CONTEXT node = nullptr;
    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(Root, &clipPath, &meta, Volume, &node));
    ASSERT_NE(nullptr, node);

    PublishListing(L"\\", L"clip.bin", L"movies");

    CreateOpener opener;
    PrepareOpener(&opener, clipPath,
        FILE_READ_DATA | FILE_WRITE_DATA, kShareAll, 0);

    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);

    ASSERT_EQ(STATUS_ACCESS_DENIED, opener.CreateIrp.IoStatus.Status)
        << "the open must fail after resolving the node for this path to be exercised";

    SIZE_T postOpen = ShimPoolOutstanding();

    ShimDrainWorkItems();

    UNICODE_STRING clipSeed = Path(L"\\clip.bin");
    BlorgPathCacheInvalidate(&clipSeed);

    ExAcquireResourceExclusiveLite(Vcb->Header.Resource, TRUE);
    PCOMMON_CONTEXT stranded = BlorgSearchByPath(Root, &clipPath);
    ExReleaseResourceLite(Vcb->Header.Resource);

    EXPECT_EQ(nullptr, stranded)
        << "the resolved node was never reaped after its open failed";
}

struct OpenerRead
{
    IO_STACK_LOCATION Stack;
    IRP Irp;
    unsigned char Buffer[4096];
};

class FcbReopenTest : public CreateDirectoryTest
{
protected:
    void SetUp() override
    {
        CreateDirectoryTest::SetUp();

        ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));
        File = C_CAST(PFCB, MakePublishedNode(L"\\media\\clip.bin", FALSE));
        ASSERT_NE(nullptr, File);

        Stats = BlorgStatisticsForCurrentProcessor();
        ASSERT_NE(nullptr, Stats);
    }

    NTSTATUS Open(CreateOpener* opener)
    {
        PrepareOpener(opener, Path(L"\\media\\clip.bin"), FILE_READ_DATA, kShareAll, 0);
        ShimCallDriver(BlorgCreate, Volume, &opener->CreateIrp);
        return opener->CreateIrp.IoStatus.Status;
    }

    void PrepareOpenerRead(OpenerRead* read, CreateOpener* opener)
    {
        memset(read, 0, sizeof(*read));
        opener->FileObject.DeviceObject = Volume;
        read->Stack.MajorFunction = IRP_MJ_READ;
        read->Stack.FileObject = &opener->FileObject;
        read->Stack.DeviceObject = Volume;
        read->Stack.Parameters.Read.Length = sizeof(read->Buffer);
        read->Irp.StackLocation = &read->Stack;
        read->Irp.UserBuffer = read->Buffer;
        read->Irp.RequestorMode = UserMode;
    }

    static void ReleaseOpenerRead(OpenerRead* read)
    {
        if (read->Irp.MdlAddress)
        {
            MmUnlockPages(read->Irp.MdlAddress);
            IoFreeMdl(read->Irp.MdlAddress);
        }
    }

    static void ServerChanged(ULONG64 size, ULONG64 lastModified)
    {
        UNICODE_STRING path = Path(L"\\media\\clip.bin");
        BlorgPathCacheInvalidate(&path);

        DIRECTORY_ENTRY_METADATA meta = {};
        meta.Size = size;
        meta.LastModifiedTime = lastModified;
        BlorgPathCacheInsertExists(&path, &meta, TicketNow());
    }

    NTSTATUS Redrive(CreateOpener* opener, const wchar_t* path, const PATH_CACHE_TICKET& ticket, BOOLEAN noStore)
    {
        CREATE_NET_RESULT answer = {};
        answer.Ticket = ticket;
        answer.Meta.Size = 4096;
        answer.Meta.NoStore = noStore;

        PrepareOpener(opener, Path(path), FILE_READ_DATA, kShareAll, 0);
        answer.Path = &opener->FileObject.FileName;
        opener->CreateIrp.Tail.Overlay.DriverContext[0] =
            C_CAST(PVOID, C_CAST(ULONG_PTR, IRP_CONTEXT_FLAG_WAIT | IRP_CONTEXT_FLAG_IN_FSP | IRP_CONTEXT_FLAG_NET_DONE));
        opener->CreateIrp.Tail.Overlay.DriverContext[1] = &answer;

        return BlorgVolumeCreate(&opener->CreateIrp, &opener->CreateStack, Volume);
    }

    PFCB File = nullptr;
    PBLORGFS_STATISTICS Stats = nullptr;
};

TEST_F(FcbReopenTest, ReopenAfterTheServerChangedTheFileTakesTheNewSize)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));
    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    ServerChanged(5096, 7);

    const LONG purgesBefore = ShimCachePurges();
    const ULONG64 refreshesBefore = Stats->FcbRefreshes;

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));

    EXPECT_EQ(File, second.FileObject.FsContext)
        << "the resident FCB is refreshed in place, not replaced by a second one for the same file";
    EXPECT_EQ(5096, File->Header.FileSize.QuadPart);
    EXPECT_EQ(5096, File->Header.AllocationSize.QuadPart);
    EXPECT_EQ(7u, File->LastModifiedTime);
    EXPECT_EQ(purgesBefore + 1, ShimCachePurges()) << "the old pages must go before the new size is taken";
    EXPECT_EQ(refreshesBefore + 1, Stats->FcbRefreshes);

    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, RefreshFromTheCacheIsStampedWithTheEntrysAge)
{
    constexpr ULONG64 kSecond = 10ULL * 1000ULL * 1000ULL;

    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));
    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    ServerChanged(5096, 7);
    ShimAdvanceInterruptTime(3 * kSecond);

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));
    ASSERT_EQ(5096, File->Header.FileSize.QuadPart);
    EXPECT_TRUE(BlorgPathCacheTicketCurrent(&File->MetaTicket));

    ShimAdvanceInterruptTime(2 * kSecond);

    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&File->MetaTicket))
        << "the size came from a read five seconds old, past the four the cache trusts";

    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, FileResolvedFromTheNetworkIsStampedWithItsRead)
{
    constexpr ULONG64 kSecond = 10ULL * 1000ULL * 1000ULL;

    PATH_CACHE_TICKET read;
    BlorgPathCacheTakeTicket(&read);
    ShimAdvanceInterruptTime(kSecond);

    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Redrive(&opener, L"\\media\\fresh.bin", read, FALSE));

    PFCB fresh = C_CAST(PFCB, opener.FileObject.FsContext);
    ASSERT_NE(nullptr, fresh);
    EXPECT_EQ(read.IssueTime, fresh->MetaTicket.IssueTime);
    EXPECT_TRUE(BlorgPathCacheTicketCurrent(&fresh->MetaTicket));

    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, FileResolvedFromACachedListingIsStampedWithTheListingsAge)
{
    constexpr ULONG64 kSecond = 10ULL * 1000ULL * 1000ULL;

    PDIRECTORY_INFO listing = BuildSyntheticListingNamed(L"fresh.bin", L"sub");
    ASSERT_NE(nullptr, listing);
    UNICODE_STRING media = Path(L"\\media");
    EXPECT_TRUE(BlorgPathCachePublishListing(&media, listing, TicketNow()));
    BlorgReleaseDirectoryInfo(listing);

    ShimAdvanceInterruptTime(3 * kSecond);

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media\\fresh.bin"), FILE_READ_DATA, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);
    ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);

    PFCB fresh = C_CAST(PFCB, opener.FileObject.FsContext);
    ASSERT_NE(nullptr, fresh);
    EXPECT_TRUE(BlorgPathCacheTicketCurrent(&fresh->MetaTicket));

    ShimAdvanceInterruptTime(2 * kSecond);

    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&fresh->MetaTicket))
        << "the size came from a listing fetched five seconds ago";

    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, FileResolvedFromANoStoreAnswerIsNotStamped)
{
    PATH_CACHE_TICKET read;
    BlorgPathCacheTakeTicket(&read);

    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Redrive(&opener, L"\\media\\aliased.bin", read, TRUE));

    PFCB fresh = C_CAST(PFCB, opener.FileObject.FsContext);
    ASSERT_NE(nullptr, fresh);
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&fresh->MetaTicket));

    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, AnAnswerReadBeforeTheOneTheFileHoldsIsNotApplied)
{
    UNICODE_STRING path = Path(L"\\media\\clip.bin");

    for (const BOOLEAN noStore : { FALSE, TRUE })
    {
        BlorgPathCacheInvalidate(&path);

        PATH_CACHE_TICKET before;
        BlorgPathCacheTakeTicket(&before);
        ShimAdvanceInterruptTime(1);

        PATH_CACHE_TICKET after;
        BlorgPathCacheTakeTicket(&after);

        CreateOpener later;
        ASSERT_EQ(STATUS_SUCCESS, Redrive(&later, L"\\media\\clip.bin", after, noStore));
        ASSERT_EQ(4096, File->Header.FileSize.QuadPart);
        CloseOpener(&later);

        File->Header.FileSize.QuadPart = 5096;
        BlorgPathCacheInvalidate(&path);

        CreateOpener earlier;
        ASSERT_EQ(STATUS_SUCCESS, Redrive(&earlier, L"\\media\\clip.bin", before, noStore));
        EXPECT_EQ(5096, File->Header.FileSize.QuadPart);
        EXPECT_EQ(after.IssueTime, File->MetaTicket.IssueTime);
        CloseOpener(&earlier);
    }
}

TEST_F(FcbReopenTest, AFileReplacedByADirectoryIsOpenedAsTheDirectory)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));
    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    UNICODE_STRING path = Path(L"\\media\\clip.bin");
    BlorgPathCacheInvalidate(&path);

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.IsDirectory = TRUE;
    meta.LastModifiedTime = 7;
    BlorgPathCacheInsertExists(&path, &meta, TicketNow());

    const LONG purgesBefore = ShimCachePurges();

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));

    EXPECT_NE(C_CAST(PVOID, File), second.FileObject.FsContext);
    EXPECT_EQ(BLORGFS_DCB_SIGNATURE, GET_NODE_TYPE(second.FileObject.FsContext));
    EXPECT_EQ(4096, File->Header.FileSize.QuadPart);
    EXPECT_EQ(purgesBefore, ShimCachePurges());

    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, ADirectoryReplacedByAFileIsOpenedAsTheFileWithAllThatWasInItLetGo)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media\\sub", TRUE));
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media\\sub\\deep", TRUE));

    const wchar_t* const inside[] = { L"\\media\\sub\\deep\\in.bin", L"\\media\\sub\\z.bin", L"\\media\\clip.bin" };
    CreateOpener held[3];

    for (int i = 0; i < 3; ++i)
    {
        if (2 != i)
        {
            ASSERT_NE(nullptr, MakePublishedNode(inside[i], FALSE));
        }

        PrepareOpener(&held[i], Path(inside[i]), FILE_READ_DATA, kShareAll, 0);
        ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCreate, Volume, &held[i].CreateIrp));
    }

    UNICODE_STRING folder = Path(L"\\media");
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 9;
    meta.LastModifiedTime = 7;
    BlorgPathCacheInvalidatePrefix(&folder);
    BlorgPathCacheInsertExists(&folder, &meta, TicketNow());

    CreateOpener file;
    PrepareOpener(&file, folder, FILE_READ_DATA, kShareAll, FILE_NON_DIRECTORY_FILE);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCreate, Volume, &file.CreateIrp));
    EXPECT_EQ(BLORGFS_FCB_SIGNATURE, GET_NODE_TYPE(file.FileObject.FsContext));

    for (int i = 0; i < 3; ++i)
    {
        const UNICODE_STRING path = Path(inside[i]);

        EXPECT_EQ(nullptr, BlorgNodeTableLookup(&path)) << i;
        CloseOpener(&held[i]);
    }

    ShimDrainWorkItems();
    EXPECT_EQ(Root->ChildrenList.Flink, Root->ChildrenList.Blink) << "the old folder outlived the last handle inside it";

    CloseOpener(&file);
}

TEST_F(FcbReopenTest, ADirectoryRemovedOnTheServerIsNotFoundWhileAFileInItIsHeld)
{
    CreateOpener file;
    ASSERT_EQ(STATUS_SUCCESS, Open(&file));

    UNICODE_STRING folder = Path(L"\\media");
    BlorgPathCacheInvalidatePrefix(&folder);
    BlorgPathCacheInsertNotFound(&folder, TicketNow());

    CreateOpener opener;
    PrepareOpener(&opener, folder, FILE_LIST_DIRECTORY, kShareAll, 0);
    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));

    CloseOpener(&file);
}

TEST_F(FcbReopenTest, AClosedHandlesReadKeepsTheOldCopyUntilItEnds)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));
    OpenerRead read;
    PrepareOpenerRead(&read, &first);

    ShimForceNextCcCopyReadMiss();
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &read.Irp));
    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    ServerChanged(100, 7);
    const LONG purgesBefore = ShimCachePurges();

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));
    EXPECT_EQ(4096, File->Header.FileSize.QuadPart) << "the read would find zeros past the new end";
    EXPECT_EQ(purgesBefore, ShimCachePurges());
    EXPECT_NE(nullptr, first.FileObject.PrivateCacheMap);
    CloseOpener(&second);

    ShimDrainWorkItems();
    EXPECT_EQ(STATUS_SUCCESS, read.Irp.IoStatus.Status);
    EXPECT_EQ(nullptr, first.FileObject.PrivateCacheMap);

    ServerChanged(100, 7);

    CreateOpener third;
    ASSERT_EQ(STATUS_SUCCESS, Open(&third));
    EXPECT_EQ(100, File->Header.FileSize.QuadPart);
    CloseOpener(&third);

    ReleaseOpenerRead(&read);
    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, ASectionInUseNeverSeesAnotherVersion)
{
    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Open(&opener));
    ShimCallDriver(BlorgCleanup, Volume, &opener.CleanupIrp);

    ServerChanged(100, 7);
    ShimSetSectionInUse(TRUE);

    int pagedIn = 0;
    ShimSetCachePageInRoutine([](PVOID context) { ++*static_cast<int*>(context); }, &pagedIn);

    CreateOpener second;
    EXPECT_EQ(STATUS_SUCCESS, Open(&second));
    ShimSetCachePageInRoutine(nullptr, nullptr);
    ShimSetSectionInUse(FALSE);

    EXPECT_EQ(0, pagedIn);
    EXPECT_EQ(4096, File->Header.FileSize.QuadPart);

    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &opener.CloseIrp);
}

TEST_F(FcbReopenTest, AReadWhoseBufferCannotBeLockedIsNotPostedByAnOplock)
{
    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Open(&opener));
    OpenerRead read;
    PrepareOpenerRead(&read, &opener);

    ShimForceNextOplockCheck(STATUS_PENDING);
    ShimRaiseNextIn("MmProbeAndLockPages");
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgRead, Volume, &read.Irp));
    ASSERT_EQ(nullptr, read.Irp.MdlAddress);

    ShimAcknowledgeOplockBreak();
    EXPECT_EQ(0, ShimDrainWorkItems()) << "a worker would copy to the caller's address in another process";
    EXPECT_EQ(STATUS_INVALID_USER_BUFFER, read.Irp.IoStatus.Status);

    ReleaseOpenerRead(&read);
    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, AFileTheCacheManagerRefusesFailsTheRead)
{
    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Open(&opener));
    OpenerRead read;
    PrepareOpenerRead(&read, &opener);

    ShimRaiseNextIn("CcInitializeCacheMap");
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, ShimCallDriver(BlorgRead, Volume, &read.Irp));

    ReleaseOpenerRead(&read);
    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, WhatCcPagesInDuringARefreshIsOfTheNewVersion)
{
    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Open(&opener));
    ShimCallDriver(BlorgCleanup, Volume, &opener.CleanupIrp);

    int sharedMap = 0;
    File->NonPaged->SectionObjectPointers.SharedCacheMap = &sharedMap;
    ServerChanged(5096, 7);

    struct SEEN
    {
        PFCB File;
        int New;
        int Old;
    } seen = { File, 0, 0 };

    ShimSetCachePageInRoutine([](PVOID context)
    {
        SEEN* s = static_cast<SEEN*>(context);
        const bool isNew = 5096 == s->File->Header.FileSize.QuadPart && 7 == s->File->LastModifiedTime;
        ++(isNew ? s->New : s->Old);
    }, &seen);

    CreateOpener second;
    EXPECT_EQ(STATUS_SUCCESS, Open(&second));
    ShimSetCachePageInRoutine(nullptr, nullptr);

    EXPECT_EQ(2, seen.New);
    EXPECT_EQ(0, seen.Old);

    File->NonPaged->SectionObjectPointers.SharedCacheMap = nullptr;
    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &opener.CloseIrp);
}

TEST_F(FcbReopenTest, AFileTooLargeForWindowsToCacheIsRefused)
{
    ServerChanged((1ull << 48) + 1, 7);

    CreateOpener opener;
    EXPECT_EQ(STATUS_FILE_TOO_LARGE, Open(&opener));
}

TEST_F(FcbReopenTest, ASectionThatCannotGrowKeepsTheOldCopy)
{
    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Open(&opener));
    ShimCallDriver(BlorgCleanup, Volume, &opener.CleanupIrp);

    const LONGLONG before = File->Header.FileSize.QuadPart;
    const ULONG64 deferred = Stats->FcbRefreshesDeferred;
    int sharedMap = 0;
    File->NonPaged->SectionObjectPointers.SharedCacheMap = &sharedMap;
    ServerChanged(5096, 7);
    ShimRaiseNextIn("CcSetFileSizes");

    CreateOpener second;
    EXPECT_EQ(STATUS_SUCCESS, Open(&second));
    EXPECT_EQ(before, File->Header.FileSize.QuadPart);
    EXPECT_EQ(deferred + 1, Stats->FcbRefreshesDeferred);

    File->NonPaged->SectionObjectPointers.SharedCacheMap = nullptr;
    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &opener.CloseIrp);
}

TEST_F(FcbReopenTest, ReopenWhileAHandleIsOpenSharesTheCopyThatHandleHas)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));

    ServerChanged(5096, 7);

    const LONG purgesBefore = ShimCachePurges();

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));

    EXPECT_EQ(File, second.FileObject.FsContext);
    EXPECT_EQ(4096, File->Header.FileSize.QuadPart)
        << "changing the size under an open handle would tear the view it is reading";
    EXPECT_EQ(purgesBefore, ShimCachePurges());

    CloseOpener(&second);
    CloseOpener(&first);
}

TEST_F(FcbReopenTest, ReopenOfAFileRemovedOnTheServerIsNotFound)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));
    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    UNICODE_STRING path = Path(L"\\media\\clip.bin");
    BlorgPathCacheInvalidate(&path);
    BlorgPathCacheInsertNotFound(&path, TicketNow());

    CreateOpener second;
    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, Open(&second))
        << "a resident FCB must not answer for a file the server no longer has";

    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, ReopenOfAnUnchangedFileIsAnsweredWarm)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));
    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    ServerChanged(4096, 0);

    const LONG purgesBefore = ShimCachePurges();
    const ULONG64 refreshesBefore = Stats->FcbRefreshes;
    const ULONG64 lookupsBefore = Stats->MetaDataReads;

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));

    EXPECT_EQ(File, second.FileObject.FsContext);
    EXPECT_EQ(purgesBefore, ShimCachePurges()) << "nothing changed, so nothing cached may be dropped";
    EXPECT_EQ(refreshesBefore, Stats->FcbRefreshes);
    EXPECT_EQ(lookupsBefore, Stats->MetaDataReads) << "a warm reopen resolves nothing, so it counts no lookup";

    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, PurgeRefusedKeepsTheOldCopyUntilTheNextOpen)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));
    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    ServerChanged(5096, 7);

    const ULONG64 deferredBefore = Stats->FcbRefreshesDeferred;

    ShimRefuseNextCachePurge();

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));
    EXPECT_EQ(4096, File->Header.FileSize.QuadPart);
    EXPECT_EQ(0u, File->LastModifiedTime);
    EXPECT_EQ(deferredBefore + 1, Stats->FcbRefreshesDeferred);
    CloseOpener(&second);

    const LONG purgesBefore = ShimCachePurges();

    CreateOpener third;
    ASSERT_EQ(STATUS_SUCCESS, Open(&third));
    EXPECT_EQ(4096, File->Header.FileSize.QuadPart);
    EXPECT_EQ(purgesBefore, ShimCachePurges()) << "every open retrying a purge the view still blocks";
    CloseOpener(&third);

    ServerChanged(5096, 7);

    CreateOpener fourth;
    ASSERT_EQ(STATUS_SUCCESS, Open(&fourth));
    EXPECT_EQ(5096, File->Header.FileSize.QuadPart);
    CloseOpener(&fourth);

    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, EachFileHandleHasACcbOfItsOwn)
{
    CreateOpener first;
    PrepareOpener(&first, Path(L"\\media\\clip.bin"), FILE_READ_DATA, FILE_SHARE_READ, 0);
    ShimCallDriver(BlorgCreate, Volume, &first.CreateIrp);
    ASSERT_EQ(STATUS_SUCCESS, first.CreateIrp.IoStatus.Status);

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));

    PCCB firstCcb = C_CAST(PCCB, first.FileObject.FsContext2);
    PCCB secondCcb = C_CAST(PCCB, second.FileObject.FsContext2);

    ASSERT_NE(nullptr, firstCcb);
    ASSERT_NE(nullptr, secondCcb);
    EXPECT_NE(firstCcb, secondCcb) << "two handles sharing one CCB share one read-ahead granule";
    EXPECT_EQ(BLORGFS_CCB_SIGNATURE, GET_NODE_TYPE(firstCcb));
    EXPECT_EQ(BLORGFS_CCB_SIGNATURE, GET_NODE_TYPE(secondCcb));

    CreateOpener refused;
    PrepareOpener(&refused, Path(L"\\media\\clip.bin"), FILE_READ_DATA, 0, 0);
    ShimCallDriver(BlorgCreate, Volume, &refused.CreateIrp);

    EXPECT_EQ(STATUS_SHARING_VIOLATION, refused.CreateIrp.IoStatus.Status);
    EXPECT_EQ(nullptr, refused.FileObject.FsContext2);
    EXPECT_EQ(2u, File->ShareAccess.OpenCount);

    CloseOpener(&second);
    CloseOpener(&first);
}

TEST_F(FcbReopenTest, AnExclusiveOplockCountsHandlesNotYetCleanedUp)
{
    CreateOpener first;
    ASSERT_EQ(STATUS_SUCCESS, Open(&first));

    CreateOpener second;
    ASSERT_EQ(STATUS_SUCCESS, Open(&second));

    IO_STACK_LOCATION stack = {};
    stack.MajorFunction = IRP_MJ_FILE_SYSTEM_CONTROL;
    stack.MinorFunction = IRP_MN_USER_FS_REQUEST;
    stack.DeviceObject = Volume;
    stack.FileObject = &second.FileObject;
    stack.Parameters.FileSystemControl.FsControlCode = FSCTL_REQUEST_BATCH_OPLOCK;

    IRP request = {};
    request.StackLocation = &stack;

    ShimForceNextOplockRequestExclusive();
    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgFileSystemControl, Volume, &request));
    EXPECT_EQ(2u, ShimLastOplockOpenCount()) << "two handles are open";

    ShimCallDriver(BlorgCleanup, Volume, &first.CleanupIrp);

    IRP retry = {};
    retry.StackLocation = &stack;

    ShimForceNextOplockRequestExclusive();
    EXPECT_EQ(STATUS_PENDING, ShimCallDriver(BlorgFileSystemControl, Volume, &retry));
    EXPECT_EQ(1u, ShimLastOplockOpenCount())
        << "a file object cleaned up but not yet closed was counted as an open handle";

    CloseOpener(&second);
    ShimCallDriver(BlorgClose, Volume, &first.CloseIrp);
}

TEST_F(FcbReopenTest, AnOpenWaitsForAnOplockBreakAndThenRuns)
{
    ServerChanged(4096, 0);

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media\\clip.bin"), FILE_READ_DATA, kShareAll, 0);

    ShimForceNextOplockCheck(STATUS_PENDING);
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));
    EXPECT_EQ(nullptr, opener.FileObject.FsContext);

    ShimAcknowledgeOplockBreak();
    EXPECT_EQ(0u, opener.CreateIrp.CompletionCount) << "the open ran on the thread that acknowledged the break";
    ShimDrainWorkItems();

    EXPECT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    ASSERT_NE(nullptr, opener.FileObject.FsContext);

    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, AnOpenRefusedByACachedHandleWaitsForItToClose)
{
    ServerChanged(4096, 0);

    CreateOpener holder;
    PrepareOpener(&holder, Path(L"\\media\\clip.bin"), FILE_READ_DATA, 0, 0);
    ASSERT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCreate, Volume, &holder.CreateIrp));

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media\\clip.bin"), FILE_READ_DATA, kShareAll, 0);

    ShimForceNextOplockHandleBreak(STATUS_PENDING);
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));

    CloseOpener(&holder);
    ShimAcknowledgeOplockBreak();
    ShimDrainWorkItems();

    EXPECT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);

    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, AnOpenThatWillNotWaitForABreakIsStillOpened)
{
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;
    UNICODE_STRING unopened = Path(L"\\media\\unopened.bin");
    BlorgPathCacheInsertExists(&unopened, &meta, TicketNow());

    for (const wchar_t* path : { L"\\media\\clip.bin", L"\\media\\unopened.bin" })
    {
        CreateOpener opener;
        PrepareOpener(&opener, Path(path), FILE_READ_DATA, kShareAll, FILE_COMPLETE_IF_OPLOCKED);

        ShimForceNextOplockCheck(STATUS_OPLOCK_BREAK_IN_PROGRESS);
        EXPECT_EQ(STATUS_OPLOCK_BREAK_IN_PROGRESS, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));

        ASSERT_NE(nullptr, opener.FileObject.FsContext);
        EXPECT_NE(nullptr, opener.FileObject.FsContext2);

        CloseOpener(&opener);
    }
}

TEST_F(FcbReopenTest, ARefusedOplockRequestIsNotLeftPending)
{
    CreateOpener opener;
    ASSERT_EQ(STATUS_SUCCESS, Open(&opener));

    IO_STACK_LOCATION stack = {};
    stack.MajorFunction = IRP_MJ_FILE_SYSTEM_CONTROL;
    stack.MinorFunction = IRP_MN_USER_FS_REQUEST;
    stack.DeviceObject = Volume;
    stack.FileObject = &opener.FileObject;
    stack.Parameters.FileSystemControl.FsControlCode = FSCTL_REQUEST_BATCH_OPLOCK;

    IRP request = {};
    request.StackLocation = &stack;

    ShimRefuseNextOplockRequest();
    EXPECT_EQ(STATUS_OPLOCK_NOT_GRANTED, ShimCallDriver(BlorgFileSystemControl, Volume, &request));
    EXPECT_EQ(1u, request.CompletionCount);

    CloseOpener(&opener);
}

TEST_F(FcbReopenTest, ACreateAnsweredByItsParentsListingIsCountedOnce)
{
    const ULONG64 successesBefore = Stats->SuccessfulCreates;
    const ULONG64 failuresBefore = Stats->FailedCreates;
    const ULONG64 lookupsBefore = Stats->MetaDataReads;
    const ULONG64 missesBefore = Stats->PathCacheMisses;
    const ULONG64 hitsBefore = Stats->PathCacheHits;

    PublishListing(L"\\media", L"movie.bin", L"movies");

    CreateOpener found;
    PrepareOpener(&found, Path(L"\\media\\movie.bin"), FILE_READ_DATA, kShareAll, 0);
    EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgCreate, Volume, &found.CreateIrp));

    CreateOpener ghost;
    PrepareOpener(&ghost, Path(L"\\media\\ghost.bin"), FILE_READ_DATA, kShareAll, 0);
    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, ShimCallDriver(BlorgCreate, Volume, &ghost.CreateIrp));

    EXPECT_EQ(successesBefore + 1, Stats->SuccessfulCreates);
    EXPECT_EQ(failuresBefore + 1, Stats->FailedCreates);
    EXPECT_EQ(lookupsBefore + 2, Stats->MetaDataReads);
    EXPECT_EQ(missesBefore + 2, Stats->PathCacheMisses);
    EXPECT_EQ(hitsBefore, Stats->PathCacheHits);

    CreateOpener again;
    PrepareOpener(&again, Path(L"\\media\\ghost.bin"), FILE_READ_DATA, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &again.CreateIrp);

    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, again.CreateIrp.IoStatus.Status);
    EXPECT_EQ(failuresBefore + 2, Stats->FailedCreates);
    EXPECT_EQ(lookupsBefore + 3, Stats->MetaDataReads);
    EXPECT_EQ(hitsBefore + 1, Stats->PathCacheHits) << "a path-cache answer was not counted as a hit";
    EXPECT_EQ(missesBefore + 2, Stats->PathCacheMisses);

    CloseOpener(&found);
}

TEST_F(CreateDirectoryTest, AnOpenThroughAListingTakesTheFirstEntryOfItsNameFilesFirst)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));

    PDIRECTORY_INFO listing = BuildListing({ L"Clip.bin", L"clip.BIN" }, { L"CLIP.BIN" });
    ASSERT_NE(nullptr, listing);
    UNICODE_STRING media = Path(L"\\media");
    EXPECT_TRUE(BlorgPathCachePublishListing(&media, listing, TicketNow()));
    BlorgReleaseDirectoryInfo(listing);

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"\\media\\clip.bin"), FILE_READ_DATA, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    ASSERT_NE(nullptr, opener.FileObject.FsContext);
    ASSERT_EQ(BLORGFS_FCB_SIGNATURE, GET_NODE_TYPE(opener.FileObject.FsContext));
    EXPECT_EQ(1000, C_CAST(PFCB, opener.FileObject.FsContext)->Header.FileSize.QuadPart)
        << "the open took Clip.bin's later namesake";

    CloseOpener(&opener);
}

TEST_F(CreateDirectoryTest, AnOpenInALargeListingFindsItsOwnEntry)
{
    ASSERT_NE(nullptr, MakePublishedNode(L"\\media", TRUE));

    PDIRECTORY_INFO listing = BuildSyntheticListing(5000, 100);
    ASSERT_NE(nullptr, listing);
    UNICODE_STRING media = Path(L"\\Media");
    EXPECT_TRUE(BlorgPathCachePublishListing(&media, listing, TicketNow()));
    BlorgReleaseDirectoryInfo(listing);

    CreateOpener file;
    PrepareOpener(&file, Path(L"\\media\\FILE4321.BIN"), FILE_READ_DATA, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &file.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, file.CreateIrp.IoStatus.Status);
    ASSERT_NE(nullptr, file.FileObject.FsContext);
    ASSERT_EQ(BLORGFS_FCB_SIGNATURE, GET_NODE_TYPE(file.FileObject.FsContext));
    EXPECT_EQ(5321, C_CAST(PFCB, file.FileObject.FsContext)->Header.FileSize.QuadPart);
    EXPECT_EQ(L"\\Media\\file4321.bin", Opened(file.FileObject)) << "the server knows it by no other name";
    CloseOpener(&file);

    CreateOpener dir;
    PrepareOpener(&dir, Path(L"\\media\\dir0"), FILE_LIST_DIRECTORY, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &dir.CreateIrp);

    ASSERT_EQ(STATUS_SUCCESS, dir.CreateIrp.IoStatus.Status);
    ASSERT_NE(nullptr, dir.FileObject.FsContext);
    EXPECT_EQ(BLORGFS_DCB_SIGNATURE, GET_NODE_TYPE(dir.FileObject.FsContext));
    CloseOpener(&dir);

    CreateOpener missing;
    PrepareOpener(&missing, Path(L"\\media\\file5000.bin"), FILE_READ_DATA, kShareAll, 0);
    ShimCallDriver(BlorgCreate, Volume, &missing.CreateIrp);

    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, missing.CreateIrp.IoStatus.Status);
}

static const char kCreateFileInfo[] =
    "\x14\x00\x00\x00\x00\x00\x00\x00\x0c\x00\x24\x00\x1c\x00\x14\x00"
    "\x0c\x00\x04\x00\x0c\x00\x00\x00\x03\x00\x00\x00\x00\x00\x00\x00"
    "\x02\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x10\x00\x00\x00\x00\x00\x00";

// Media/Net.bin
static const char kCreateSpelledFileInfo[] =
    "\x18\x00\x00\x00\x00\x00\x00\x00\x10\x00\x2c\x00\x08\x00\x10\x00"
    "\x18\x00\x20\x00\x00\x00\x04\x00\x10\x00\x00\x00\x28\x00\x00\x00"
    "\x00\x10\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"
    "\x02\x00\x00\x00\x00\x00\x00\x00\x03\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x00\x00\x00\x0d\x00\x00\x00\x4d\x65\x64\x69\x61\x2f\x4e\x65"
    "\x74\x2e\x62\x69\x6e\x00\x00\x00";

class CreateNetworkTest : public FcbReopenTest
{
protected:
    void SetUp() override
    {
        SandboxInitialize();
        FcbReopenTest::SetUp();
    }

    void TearDown() override
    {
        Drain();

        BlorgCleanupWskClient();

        FcbReopenTest::TearDown();
    }

    void Respond(const char* statusAndHeaders, const char* body, SIZE_T length, BOOLEAN stall = FALSE)
    {
        Response = std::string(statusAndHeaders) + "Content-Length: " + std::to_string(length) +
            "\r\n\r\n" + std::string(body, length);

        SIZE_T count = 0;

        if (stall)
        {
            Script[count++] = { SandboxStepStall, nullptr, 0, STATUS_SUCCESS, FALSE };
        }

        Script[count++] = { SandboxStepDeliver, C_CAST(const unsigned char*, Response.data()), Response.size(), STATUS_SUCCESS, FALSE };
        SandboxSetPeerScript(Script, count);
    }

    void Drain()
    {
        do
        {
            SandboxDrainCompletions();
        } while (ShimDrainWorkItems() > 0);
    }

    NTSTATUS SendToTheNetwork(CreateOpener* opener, const wchar_t* path)
    {
        PrepareOpener(opener, Path(path), FILE_READ_DATA, kShareAll, 0);

        return ShimCallDriver(BlorgCreate, Volume, &opener->CreateIrp);
    }

    static PATH_CACHE_RESULT Cached(const wchar_t* path, DIRECTORY_ENTRY_METADATA* meta)
    {
        UNICODE_STRING name = Path(path);
        return BlorgPathCacheLookup(&name, meta, nullptr, nullptr);
    }

    std::string Response;
    SANDBOX_STEP Script[2] = {};
};

TEST_F(CreateNetworkTest, ACreateTheNetworkLookupFailsIsCountedOnce)
{
    Respond("HTTP/1.1 404 Not Found\r\n", "", 0);

    const ULONG64 failuresBefore = Stats->FailedCreates;
    const ULONG64 lookupsBefore = Stats->MetaDataReads;
    const ULONG64 missesBefore = Stats->PathCacheMisses;

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\media\\gone.bin"));

    Drain();

    ASSERT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(failuresBefore + 1, Stats->FailedCreates) << "a create the network lookup failed was not counted";
    EXPECT_EQ(lookupsBefore + 1, Stats->MetaDataReads) << "the pass that went to the network did not count its miss";
    EXPECT_EQ(missesBefore + 1, Stats->PathCacheMisses);
}

TEST_F(CreateNetworkTest, FoundOnTheServerOpensFromTheAnswer)
{
    Respond("HTTP/1.1 200 OK\r\n", kCreateFileInfo, sizeof(kCreateFileInfo) - 1);

    const ULONG64 lookupsBefore = Stats->FileInfoRequests;
    const ULONG64 postsBefore = Stats->FspPosts;
    const ULONG64 successesBefore = Stats->SuccessfulCreates;
    const ULONG64 missesBefore = Stats->PathCacheMisses;

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\media\\net.bin"));

    Drain();

    DIRECTORY_ENTRY_METADATA cached = {};
    EXPECT_EQ(PathCacheExists, Cached(L"\\media\\net.bin", &cached));
    EXPECT_EQ(4096u, cached.Size);

    ASSERT_EQ(1u, opener.CreateIrp.CompletionCount);
    ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(successesBefore + 1, Stats->SuccessfulCreates);
    EXPECT_EQ(missesBefore + 1, Stats->PathCacheMisses) << "the second pass counted the lookup again";
    EXPECT_EQ(postsBefore, Stats->FspPosts) << "a cold open cost a hop to another thread";

    PFCB fcb = C_CAST(PFCB, opener.FileObject.FsContext);
    ASSERT_NE(nullptr, fcb);
    EXPECT_EQ(4096, fcb->Header.FileSize.QuadPart);
    EXPECT_TRUE(BlorgPathCacheTicketCurrent(&fcb->MetaTicket));
    EXPECT_EQ(lookupsBefore + 1, Stats->FileInfoRequests)
        << "the second pass must open from the answer, not look the file up again";

    CloseOpener(&opener);
}

TEST_F(CreateNetworkTest, AnOpenInAnotherCaseTakesTheServersSpelling)
{
    Respond("HTTP/1.1 200 OK\r\n", kCreateSpelledFileInfo, sizeof(kCreateSpelledFileInfo) - 1);

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\MEDIA\\net.BIN"));

    Drain();

    ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(L"\\Media\\Net.bin", Opened(opener.FileObject));
    EXPECT_EQ(L"\\Media\\Net.bin", Spelled(opener.FileObject.FileName));

    CloseOpener(&opener);
    ShimDrainWorkItems();

    UNICODE_STRING path = Path(L"\\MEDIA\\net.BIN");
    ASSERT_EQ(nullptr, BlorgNodeTableLookup(&path)) << "the next open must not be answered by the node";

    const ULONG64 lookupsBefore = Stats->FileInfoRequests;

    CreateOpener again;
    ASSERT_EQ(STATUS_SUCCESS, SendToTheNetwork(&again, L"\\media\\NET.bin"));
    EXPECT_EQ(lookupsBefore, Stats->FileInfoRequests);
    EXPECT_EQ(L"\\Media\\Net.bin", Opened(again.FileObject));

    CloseOpener(&again);
}

TEST_F(CreateNetworkTest, ARelativeOpenInAnotherCaseTakesTheServersSpelling)
{
    UNICODE_STRING directory = Path(L"\\media");
    FILE_OBJECT related = {};
    related.FsContext = BlorgNodeTableLookup(&directory);
    ASSERT_NE(nullptr, related.FsContext);

    Respond("HTTP/1.1 200 OK\r\n", kCreateSpelledFileInfo, sizeof(kCreateSpelledFileInfo) - 1);

    CreateOpener opener;
    PrepareOpener(&opener, Path(L"NET.BIN"), FILE_READ_DATA, kShareAll, 0);
    opener.FileObject.RelatedFileObject = &related;
    ASSERT_EQ(STATUS_PENDING, ShimCallDriver(BlorgCreate, Volume, &opener.CreateIrp));

    Drain();

    ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(L"\\Media\\Net.bin", Opened(opener.FileObject));

    CloseOpener(&opener);
}

TEST_F(CreateNetworkTest, AnAnswerForAnotherNameIsNotFound)
{
    Respond("HTTP/1.1 200 OK\r\n", kCreateSpelledFileInfo, sizeof(kCreateSpelledFileInfo) - 1);

    for (const wchar_t* path : { L"\\media\\ne.bin", L"\\media\\nets.bin", L"\\media\\not.bin" })
    {
        CreateOpener opener;
        ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, path));

        Drain();

        EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, opener.CreateIrp.IoStatus.Status);
        EXPECT_EQ(std::wstring(path), Spelled(opener.FileObject.FileName));

        DIRECTORY_ENTRY_METADATA cached = {};
        EXPECT_EQ(PathCacheNotFound, Cached(path, &cached));
    }
}

TEST_F(CreateNetworkTest, NotFoundOnTheServerFailsTheOpenAndIsRemembered)
{
    Respond("HTTP/1.1 404 Not Found\r\n", "", 0);

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\media\\gone.bin"));

    Drain();

    ASSERT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, opener.CreateIrp.IoStatus.Status);
    EXPECT_EQ(nullptr, opener.FileObject.FsContext);

    DIRECTORY_ENTRY_METADATA cached = {};
    EXPECT_EQ(PathCacheNotFound, Cached(L"\\media\\gone.bin", &cached));

    const ULONG64 lookupsBefore = Stats->FileInfoRequests;

    CreateOpener again;
    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, SendToTheNetwork(&again, L"\\media\\gone.bin"));
    EXPECT_EQ(lookupsBefore, Stats->FileInfoRequests)
        << "a remembered not-found must answer the next open without a lookup";
}

TEST_F(CreateNetworkTest, AMissingFolderIsToldFromAMissingFileAndRemembered)
{
    Respond("HTTP/1.1 404 Not Found\r\nx-not-found: folder\r\n", "", 0);

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\nowhere\\gone.bin"));

    Drain();

    EXPECT_EQ(STATUS_OBJECT_PATH_NOT_FOUND, opener.CreateIrp.IoStatus.Status);

    CreateOpener again;
    EXPECT_EQ(STATUS_OBJECT_PATH_NOT_FOUND, SendToTheNetwork(&again, L"\\NOWHERE\\gone.bin"));
    EXPECT_EQ(1u, again.CreateIrp.CompletionCount);
}

TEST_F(CreateNetworkTest, NotFoundOvertakenByAnInvalidationIsNotRemembered)
{
    Respond("HTTP/1.1 404 Not Found\r\n", "", 0, TRUE);

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\media\\late.bin"));

    Drain();

    ASSERT_EQ(1u, SandboxSocketsParked());
    ASSERT_EQ(0u, opener.CreateIrp.CompletionCount);

    UNICODE_STRING path = Path(L"\\media\\late.bin");
    BlorgPathCacheInvalidate(&path);

    SandboxResumeStalled();
    Drain();

    ASSERT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, opener.CreateIrp.IoStatus.Status);

    DIRECTORY_ENTRY_METADATA cached = {};
    EXPECT_EQ(PathCacheMiss, Cached(L"\\media\\late.bin", &cached))
        << "a not-found read before the invalidation was cached after it";
}

TEST_F(CreateNetworkTest, ServerErrorFailsTheOpenAndIsNotRemembered)
{
    Respond("HTTP/1.1 503 Service Unavailable\r\n", "", 0);

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\media\\busy.bin"));

    Drain();

    ASSERT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_FALSE(NT_SUCCESS(opener.CreateIrp.IoStatus.Status));
    EXPECT_NE(STATUS_OBJECT_NAME_NOT_FOUND, opener.CreateIrp.IoStatus.Status);

    DIRECTORY_ENTRY_METADATA cached = {};
    EXPECT_EQ(PathCacheMiss, Cached(L"\\media\\busy.bin", &cached));
}

TEST_F(CreateNetworkTest, NoStoreAnswerOpensTheFileButVouchesForNothing)
{
    Respond("HTTP/1.1 200 OK\r\nCache-Control: no-store\r\n", kCreateFileInfo, sizeof(kCreateFileInfo) - 1);

    CreateOpener opener;
    ASSERT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\media\\aliased.bin"));

    Drain();

    DIRECTORY_ENTRY_METADATA cached = {};
    EXPECT_EQ(PathCacheMiss, Cached(L"\\media\\aliased.bin", &cached))
        << "an answer the server marked no-store was kept in the path cache";

    ASSERT_EQ(1u, opener.CreateIrp.CompletionCount);
    ASSERT_EQ(STATUS_SUCCESS, opener.CreateIrp.IoStatus.Status);

    PFCB fcb = C_CAST(PFCB, opener.FileObject.FsContext);
    ASSERT_NE(nullptr, fcb);
    EXPECT_EQ(4096, fcb->Header.FileSize.QuadPart);
    EXPECT_FALSE(BlorgPathCacheTicketCurrent(&fcb->MetaTicket));

    CloseOpener(&opener);
}

TEST_F(CreateNetworkTest, LookupThatFailsToIssueFailsTheCreateAndFreesItsContext)
{
    const SIZE_T poolBefore = ShimPoolOutstanding();
    const ULONG socketsBefore = SandboxSocketsCreated();

    ShimFailNextWorkItem();

    CreateOpener opener;
    EXPECT_EQ(STATUS_PENDING, SendToTheNetwork(&opener, L"\\media\\never.bin"));
    EXPECT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, opener.CreateIrp.IoStatus.Status);

    Drain();

    EXPECT_EQ(1u, opener.CreateIrp.CompletionCount);
    EXPECT_EQ(socketsBefore, SandboxSocketsCreated());
    EXPECT_EQ(poolBefore, ShimPoolOutstanding())
        << "the lookup's context leaked when the lookup was never issued";

    DIRECTORY_ENTRY_METADATA cached = {};
    EXPECT_EQ(PathCacheMiss, Cached(L"\\media\\never.bin", &cached));
}

}
