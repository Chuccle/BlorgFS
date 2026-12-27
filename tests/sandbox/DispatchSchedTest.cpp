#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "Scheduler.h"

NTSTATUS BlorgVolumeDirectoryControl(PIRP Irp, PIO_STACK_LOCATION IrpSp);
}

#include "ListingBuilder.h"

namespace
{

struct OpenerState
{
    FILE_OBJECT FileObject;
    IO_SECURITY_CONTEXT SecurityContext;

    IO_STACK_LOCATION CreateStack;
    IRP CreateIrp;

    IO_STACK_LOCATION CleanupStack;
    IRP CleanupIrp;

    IO_STACK_LOCATION CloseStack;
    IRP CloseIrp;

    volatile long Ran;
};

struct DispatchProof
{
    PDEVICE_OBJECT Volume;
    PDCB Root;
    PFCB Vcb;
    PCOMMON_CONTEXT Node;
    UNICODE_STRING Path;
    wchar_t PathBuffer[24];

    DEVICE_OBJECT DiskDevice;
    VPB DiskVpb;

    OpenerState OpenerA;
    OpenerState OpenerB;

    volatile long Violations;
};

void PrepareOpener(OpenerState* opener, DispatchProof* proof)
{
    memset(opener, 0, sizeof(*opener));

    opener->FileObject.FileName = proof->Path;
    opener->FileObject.DeviceObject = proof->Volume;

    opener->SecurityContext.DesiredAccess = FILE_READ_DATA;

    opener->CreateStack.MajorFunction = IRP_MJ_CREATE;
    opener->CreateStack.FileObject = &opener->FileObject;
    opener->CreateStack.DeviceObject = proof->Volume;
    opener->CreateStack.Parameters.Create.Options = (ULONG)FILE_OPEN << 24;
    opener->CreateStack.Parameters.Create.ShareAccess =
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    opener->CreateStack.Parameters.Create.SecurityContext = &opener->SecurityContext;
    opener->CreateIrp.StackLocation = &opener->CreateStack;

    opener->CleanupStack.MajorFunction = IRP_MJ_CLEANUP;
    opener->CleanupStack.FileObject = &opener->FileObject;
    opener->CleanupStack.DeviceObject = proof->Volume;
    opener->CleanupIrp.StackLocation = &opener->CleanupStack;

    opener->CloseStack.MajorFunction = IRP_MJ_CLOSE;
    opener->CloseStack.FileObject = &opener->FileObject;
    opener->CloseStack.DeviceObject = proof->Volume;
    opener->CloseIrp.StackLocation = &opener->CloseStack;
}

void OpenerThreadA(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    BlorgCreate(proof->Volume, &proof->OpenerA.CreateIrp);

    InterlockedIncrement(&proof->OpenerA.Ran);
}

void OpenerThreadB(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    BlorgCreate(proof->Volume, &proof->OpenerB.CreateIrp);

    InterlockedIncrement(&proof->OpenerB.Ran);
}

void DispatchProofSetup(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    ShimReset();

    proof->Volume = StructsModelCreateVolume();

    global.VolumeDeviceObject = proof->Volume;

    memset(&proof->DiskDevice, 0, sizeof(proof->DiskDevice));
    memset(&proof->DiskVpb, 0, sizeof(proof->DiskVpb));
    proof->DiskDevice.Vpb = &proof->DiskVpb;
    global.DiskDeviceObject = &proof->DiskDevice;

    BlorgNodeTableInit(proof->Volume);

    UNICODE_STRING rootName;
    rootName.Buffer = const_cast<PWSTR>(L"\\");
    rootName.Length = sizeof(WCHAR);
    rootName.MaximumLength = sizeof(WCHAR);

    BlorgCreateDCB(&proof->Root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, proof->Volume);
    BlorgCreateFCB(&proof->Vcb, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, proof->Volume, 0);

    BlorgGetVolumeDeviceExtension(proof->Volume)->RootDcb = proof->Root;
    BlorgGetVolumeDeviceExtension(proof->Volume)->Vcb = proof->Vcb;

    wcscpy_s(proof->PathBuffer, L"\\media\\contended.bin");
    proof->Path.Buffer = proof->PathBuffer;
    proof->Path.Length = (USHORT)(wcslen(proof->PathBuffer) * sizeof(wchar_t));
    proof->Path.MaximumLength = proof->Path.Length;

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    PCOMMON_CONTEXT node = nullptr;
    BlorgInsertByPath(proof->Root, &proof->Path, &meta, proof->Volume, &node);
    BlorgPathCacheTakeTicket(&((PFCB)node)->MetaTicket);
    BlorgNodeTablePublish(node);
    proof->Node = node;

    PrepareOpener(&proof->OpenerA, proof);
    PrepareOpener(&proof->OpenerB, proof);

    KmSchedSpawn(OpenerThreadA, proof);
    KmSchedSpawn(OpenerThreadB, proof);
}

void DispatchProofTeardown(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    const bool succeededA = NT_SUCCESS(proof->OpenerA.CreateIrp.IoStatus.Status);
    const bool succeededB = NT_SUCCESS(proof->OpenerB.CreateIrp.IoStatus.Status);
    const LONG expectedOpens = (succeededA ? 1 : 0) + (succeededB ? 1 : 0);

    if (proof->Node)
    {
        PFCB fcb = (PFCB)proof->Node;

        if (fcb->ShareAccess.OpenCount != (ULONG)expectedOpens)
        {
            InterlockedIncrement(&proof->Violations);
        }

        if (ReadNoFence64(&proof->Node->RefCount) != expectedOpens)
        {
            InterlockedIncrement(&proof->Violations);
        }

        if (succeededA)
        {
            BlorgCleanup(proof->Volume, &proof->OpenerA.CleanupIrp);
            BlorgClose(proof->Volume, &proof->OpenerA.CloseIrp);
        }

        if (succeededB)
        {
            BlorgCleanup(proof->Volume, &proof->OpenerB.CleanupIrp);
            BlorgClose(proof->Volume, &proof->OpenerB.CloseIrp);
        }

        ShimDrainWorkItems();
    }

    BlorgNodeTableTeardown();

    if (proof->Root)
    {
        BlorgFreeFileContext(proof->Root, proof->Volume);
        proof->Root = nullptr;
    }

    if (proof->Vcb)
    {
        BlorgFreeFileContext(proof->Vcb, proof->Volume);
        proof->Vcb = nullptr;
    }

    if (proof->Volume)
    {
        StructsModelDestroyVolume(proof->Volume);
        proof->Volume = nullptr;
    }

    proof->Node = nullptr;
}

class DispatchSchedTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("DispatchSchedTest teardown");
    }
};

TEST_F(DispatchSchedTest, NoInterleavingOfConcurrentOpensCorruptsShareState)
{
    static DispatchProof proof;

    proof = {};

    KM_SCHED_RESULT result =
        KmExploreInterleavings(DispatchProofSetup, DispatchProofTeardown, &proof, 20000);

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving left ShareAccess/RefCount inconsistent with "
           "the opens that actually succeeded";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 20000)
        << "hit the schedule cap -- sampled, not exhausted";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

struct QueryState
{
    FILE_OBJECT FileObject;
    IO_STACK_LOCATION Stack;
    IRP Irp;
    unsigned char Buffer[512];
    NTSTATUS Status;
};

struct DirCtrlProof
{
    PDEVICE_OBJECT Volume;
    PDCB Dcb;
    PCCB Ccb;

    QueryState First;
    QueryState Restart;

    volatile long Violations;
};

void PrepareQuery(QueryState* query, DirCtrlProof* proof, UCHAR slFlags)
{
    memset(query, 0, sizeof(*query));

    query->FileObject.FsContext = proof->Dcb;
    query->FileObject.FsContext2 = proof->Ccb;
    query->FileObject.DeviceObject = proof->Volume;

    query->Stack.MajorFunction = IRP_MJ_DIRECTORY_CONTROL;
    query->Stack.MinorFunction = IRP_MN_QUERY_DIRECTORY;
    query->Stack.FileObject = &query->FileObject;
    query->Stack.DeviceObject = proof->Volume;
    query->Stack.Flags = slFlags;
    query->Stack.Parameters.QueryDirectory.FileInformationClass = FileBothDirectoryInformation;
    query->Stack.Parameters.QueryDirectory.Length = sizeof(query->Buffer);

    query->Irp.StackLocation = &query->Stack;
    query->Irp.UserBuffer = query->Buffer;
    query->Irp.RequestorMode = KernelMode;
    query->Irp.Tail.Overlay.DriverContext[0] =
        (PVOID)(ULONG_PTR)(IRP_CONTEXT_FLAG_IN_FSP | IRP_CONTEXT_FLAG_WAIT);
}

void FirstQueryThread(void* Parameter)
{
    DirCtrlProof* proof = (DirCtrlProof*)Parameter;

    proof->First.Status = BlorgVolumeDirectoryControl(&proof->First.Irp, &proof->First.Stack);
}

void RestartScanThread(void* Parameter)
{
    DirCtrlProof* proof = (DirCtrlProof*)Parameter;

    proof->Restart.Status = BlorgVolumeDirectoryControl(&proof->Restart.Irp, &proof->Restart.Stack);
}

void DirCtrlProofSetup(void* Parameter)
{
    DirCtrlProof* proof = (DirCtrlProof*)Parameter;

    ShimReset();

    proof->Volume = StructsModelCreateVolume();
    global.VolumeDeviceObject = proof->Volume;

    UNICODE_STRING dirName;
    dirName.Buffer = const_cast<PWSTR>(L"\\media");
    dirName.Length = (USHORT)(wcslen(dirName.Buffer) * sizeof(WCHAR));
    dirName.MaximumLength = dirName.Length;

    BlorgCreateDCB(&proof->Dcb, (CSHORT)BLORGFS_DCB_SIGNATURE, &dirName, proof->Volume);
    InitializeListHead(&proof->Dcb->Links);
    BlorgCreateCCB(&proof->Ccb, proof->Volume);

    PDIRECTORY_INFO listing = BuildSyntheticListing(2, 1);
    BlorgPathCachePublishListing(&proof->Dcb->FullPath, listing, nullptr);
    BlorgReleaseDirectoryInfo(listing);

    PrepareQuery(&proof->First, proof, 0);
    PrepareQuery(&proof->Restart, proof, SL_RESTART_SCAN);

    KmSchedSpawn(FirstQueryThread, proof);
    KmSchedSpawn(RestartScanThread, proof);
}

void DirCtrlProofTeardown(void* Parameter)
{
    DirCtrlProof* proof = (DirCtrlProof*)Parameter;

    if ((STATUS_SUCCESS != proof->First.Status && STATUS_NO_MORE_FILES != proof->First.Status) ||
        STATUS_SUCCESS != proof->Restart.Status)
    {
        InterlockedIncrement(&proof->Violations);
    }

    BlorgPathCacheInvalidatePrefix(&proof->Dcb->FullPath);

    BlorgFreeFileContext(proof->Ccb, proof->Volume);
    BlorgFreeFileContext(proof->Dcb, proof->Volume);
    StructsModelDestroyVolume(proof->Volume);
    global.VolumeDeviceObject = nullptr;

    proof->Ccb = nullptr;
    proof->Dcb = nullptr;
    proof->Volume = nullptr;
}

TEST_F(DispatchSchedTest, RestartScanReplacesTheHandlesSnapshotOnlyWhileExclusive)
{
    static DirCtrlProof proof;

    proof = {};

    KM_SCHED_RESULT result =
        KmExploreInterleavings(DirCtrlProofSetup, DirCtrlProofTeardown, &proof, 20000);

    EXPECT_EQ(0, proof.Violations)
        << "a query on the shared handle did not enumerate the cached listing";

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 20000)
        << "hit the schedule cap -- sampled, not exhausted";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

}
