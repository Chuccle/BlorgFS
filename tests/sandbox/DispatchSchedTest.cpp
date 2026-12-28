#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "Scheduler.h"

NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject);
}

#include "ListingBuilder.h"
#include "OpenNode.h"
#include "SchedProof.h"
#include "UnlockedReadState.h"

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

    WCHAR Name[24];

    volatile long Ran;
};

struct DispatchProof
{
    PDEVICE_OBJECT Volume;
    PDCB Root;
    PFCB Vcb;
    PCOMMON_CONTEXT Node; // Referenced, as by a file object Cc keeps.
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

    memcpy(opener->Name, proof->Path.Buffer, proof->Path.Length);

    opener->FileObject.FileName = proof->Path;
    opener->FileObject.FileName.Buffer = opener->Name;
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

bool Opened(const OpenerState* opener)
{
    return 0 != opener->CreateIrp.CompletionCount && NT_SUCCESS(opener->CreateIrp.IoStatus.Status);
}

void OpenerThreadA(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    ShimCallDriver(BlorgCreate, proof->Volume, &proof->OpenerA.CreateIrp);

    InterlockedIncrement(&proof->OpenerA.Ran);
}

void OpenerThreadB(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    ShimCallDriver(BlorgCreate, proof->Volume, &proof->OpenerB.CreateIrp);

    InterlockedIncrement(&proof->OpenerB.Ran);
}

void DispatchBuild(DispatchProof* proof)
{
    ShimReset();

    proof->Volume = StructsModelCreateVolume();

    global.VolumeDeviceObject = proof->Volume;

    memset(&proof->DiskDevice, 0, sizeof(proof->DiskDevice));
    memset(&proof->DiskVpb, 0, sizeof(proof->DiskVpb));
    proof->DiskDevice.Vpb = &proof->DiskVpb;
    global.DiskDeviceObject = &proof->DiskDevice;

    BlorgNodeTableInit();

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

    proof->Node = OpenNode(&proof->Path, &meta, proof->Volume);
    BlorgPathCacheTakeTicket(&((PFCB)proof->Node)->MetaTicket);

    PrepareOpener(&proof->OpenerA, proof);
    PrepareOpener(&proof->OpenerB, proof);
}

void DispatchProofSetup(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    DispatchBuild(proof);

    KmSchedSpawn(OpenerThreadA, proof);
    KmSchedSpawn(OpenerThreadB, proof);
}

void DispatchProofTeardown(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    const bool succeededA = Opened(&proof->OpenerA);
    const bool succeededB = Opened(&proof->OpenerB);
    const LONG expectedOpens = (succeededA ? 1 : 0) + (succeededB ? 1 : 0);

    if (proof->Node)
    {
        PFCB fcb = (PFCB)proof->Node;

        if (fcb->ShareAccess.OpenCount != (ULONG)expectedOpens)
        {
            InterlockedIncrement(&proof->Violations);
        }

        if (proof->Node->RefCount != expectedOpens + 1)
        {
            InterlockedIncrement(&proof->Violations);
        }

        if (succeededA)
        {
            ShimCallDriver(BlorgCleanup, proof->Volume, &proof->OpenerA.CleanupIrp);
            ShimCallDriver(BlorgClose, proof->Volume, &proof->OpenerA.CloseIrp);
        }

        if (succeededB)
        {
            ShimCallDriver(BlorgCleanup, proof->Volume, &proof->OpenerB.CleanupIrp);
            ShimCallDriver(BlorgClose, proof->Volume, &proof->OpenerB.CloseIrp);
        }

        BlorgNodeDereference(proof->Node);

        if (BlorgNodeTableLookup(&proof->Path))
        {
            InterlockedIncrement(&proof->Violations);
        }
    }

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

    ASSERT_NO_FATAL_FAILURE(Prove(DispatchProofSetup, DispatchProofTeardown, &proof));

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving left ShareAccess/RefCount inconsistent with "
           "the opens that actually succeeded";
}

void VolumeOpenerThread(void* Parameter)
{
    OpenerState* opener = (OpenerState*)Parameter;
    PDEVICE_OBJECT volume = opener->FileObject.DeviceObject;

    ShimCallDriver(BlorgCreate, volume, &opener->CreateIrp);

    if (Opened(opener))
    {
        InterlockedIncrement(&opener->Ran);
        ShimCallDriver(BlorgCleanup, volume, &opener->CleanupIrp);
        ShimCallDriver(BlorgClose, volume, &opener->CloseIrp);
        opener->CreateIrp.CompletionCount = 0;
    }
}

void VolumeOpenSetup(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    DispatchBuild(proof);

    for (OpenerState* opener : { &proof->OpenerA, &proof->OpenerB })
    {
        opener->FileObject.FileName.Length = 0;
        KmSchedSpawn(VolumeOpenerThread, opener);
    }
}

void VolumeOpenTeardown(void* Parameter)
{
    DispatchProof* proof = (DispatchProof*)Parameter;

    proof->Violations += (1 != proof->OpenerA.Ran || 1 != proof->OpenerB.Ran || 0 != proof->Vcb->ShareAccess.OpenCount);

    DispatchProofTeardown(proof);
}

TEST_F(DispatchSchedTest, NoInterleavingOfVolumeHandlesMiscountsThem)
{
    static DispatchProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(VolumeOpenSetup, VolumeOpenTeardown, &proof));

    EXPECT_EQ(0, proof.Violations) << "a volume handle was refused, or left counted once closed";
}

struct ParkedOpenProof
{
    DispatchProof Dispatch;

    long Unfinished;
    long AnsweredFirst;
    long Freed;
    volatile LONG NodeFreed;
};

int OpenParked(void* Parameter)
{
    (void)Parameter;

    return ShimOplockParked();
}

void NothingToClaim(void* Parameter)
{
    (void)Parameter;
}

void OplockHolderThread(void* Parameter)
{
    ParkedOpenProof* proof = (ParkedOpenProof*)Parameter;

    KmSchedWaitUntilClaim(OpenParked, nullptr, NothingToClaim, nullptr, "an open to be parked");

    BlorgNodeDereference(proof->Dispatch.Node);
    ShimAcknowledgeOplockBreak();
    ShimDrainWorkItems();

    KmSchedNoteFootprint((const void*)&proof->Dispatch.OpenerA.Ran, sizeof(long), 0);
    proof->AnsweredFirst += (0 == proof->Dispatch.OpenerA.Ran);
}

void ParkedOpenSetup(void* Parameter)
{
    ParkedOpenProof* proof = (ParkedOpenProof*)Parameter;

    DispatchBuild(&proof->Dispatch);

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;
    BlorgPathCacheInsertExists(&proof->Dispatch.Path, &meta, TicketNow());

    proof->NodeFreed = 0;
    ShimWatchFree(proof->Dispatch.Node, &proof->NodeFreed);
    ShimForceNextOplockCheck(STATUS_PENDING);

    KmSchedSpawn(OpenerThreadA, &proof->Dispatch);
    KmSchedSpawn(OplockHolderThread, proof);
}

void ParkedOpenTeardown(void* Parameter)
{
    ParkedOpenProof* proof = (ParkedOpenProof*)Parameter;
    const IRP* irp = &proof->Dispatch.OpenerA.CreateIrp;

    ShimWatchFree(nullptr, nullptr);
    proof->Freed += proof->NodeFreed;
    proof->Dispatch.Node = BlorgNodeTableLookup(&proof->Dispatch.Path);
    proof->Unfinished += (1 != irp->CompletionCount || STATUS_SUCCESS != irp->IoStatus.Status);

    DispatchProofTeardown(&proof->Dispatch);
    BlorgPathCacheCleanup();
    BlorgPathCacheInit();
}

TEST_F(DispatchSchedTest, AnOpenParkedByAnOplockIsFinishedOnceHoweverSoonTheHolderAnswers)
{
    static ParkedOpenProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(ParkedOpenSetup, ParkedOpenTeardown, &proof));

    EXPECT_EQ(0, proof.Unfinished) << "a parked open was lost, failed or finished twice";
    EXPECT_EQ(0, proof.Dispatch.Violations) << "the node's counts disagree with the open that succeeded";
    EXPECT_GT(proof.AnsweredFirst, 0) << "no schedule ran the second pass before the first had returned";
    EXPECT_GT(proof.Freed, 0) << "no schedule freed the node between the passes";
}

struct OplockRequestProof
{
    DispatchProof Dispatch;
    IO_STACK_LOCATION Stack;
    IRP Request;
    bool Refuse;
    volatile long Returned;

    long Unfinished;
    long BrokenFirst;
    long AloneCounted;
    long BothCounted;
};

void OplockRequestThread(void* Parameter)
{
    OplockRequestProof* proof = (OplockRequestProof*)Parameter;

    ShimForceNextOplockRequestExclusive();
    ShimCallDriver(BlorgFileSystemControl, proof->Dispatch.Volume, &proof->Request);

    proof->AloneCounted += (1 == ShimLastOplockOpenCount());
    proof->BothCounted += (2 == ShimLastOplockOpenCount());

    InterlockedIncrement(&proof->Returned);
}

int OplockGranted(void* Parameter)
{
    (void)Parameter;

    return ShimOplockGranted();
}

void OplockBreakerThread(void* Parameter)
{
    OplockRequestProof* proof = (OplockRequestProof*)Parameter;

    KmSchedWaitUntilClaim(OplockGranted, nullptr, NothingToClaim, nullptr, "an oplock to be granted");

    ShimBreakGrantedOplock();

    KmSchedNoteFootprint((const void*)&proof->Returned, sizeof(proof->Returned), 0);
    proof->BrokenFirst += (0 == proof->Returned);
}

void OplockRequestBuild(OplockRequestProof* proof)
{
    DispatchBuild(&proof->Dispatch);
    ShimCallDriver(BlorgCreate, proof->Dispatch.Volume, &proof->Dispatch.OpenerA.CreateIrp);

    memset(&proof->Stack, 0, sizeof(proof->Stack));
    memset(&proof->Request, 0, sizeof(proof->Request));
    proof->Returned = 0;

    proof->Stack.MajorFunction = IRP_MJ_FILE_SYSTEM_CONTROL;
    proof->Stack.MinorFunction = IRP_MN_USER_FS_REQUEST;
    proof->Stack.DeviceObject = proof->Dispatch.Volume;
    proof->Stack.FileObject = &proof->Dispatch.OpenerA.FileObject;
    proof->Stack.Parameters.FileSystemControl.FsControlCode = FSCTL_REQUEST_BATCH_OPLOCK;
    proof->Request.StackLocation = &proof->Stack;
}

void OplockRequestSetup(void* Parameter)
{
    OplockRequestProof* proof = (OplockRequestProof*)Parameter;

    OplockRequestBuild(proof);

    if (proof->Refuse)
    {
        ShimRefuseNextOplockRequest();
    }
    else
    {
        KmSchedSpawn(OplockBreakerThread, proof);
    }

    KmSchedSpawn(OplockRequestThread, proof);
    KmSchedSpawn(OpenerThreadB, &proof->Dispatch);
}

void OplockRequestTeardown(void* Parameter)
{
    OplockRequestProof* proof = (OplockRequestProof*)Parameter;
    const NTSTATUS expected = proof->Refuse ? STATUS_OPLOCK_NOT_GRANTED : STATUS_SUCCESS;

    proof->Unfinished += (1 != proof->Request.CompletionCount || expected != proof->Request.IoStatus.Status);

    DispatchProofTeardown(&proof->Dispatch);
}

void ProveOplockRequest(OplockRequestProof* proof)
{
    ASSERT_NO_FATAL_FAILURE(Prove(OplockRequestSetup, OplockRequestTeardown, proof));

    EXPECT_EQ(0, proof->Unfinished) << "an oplock request was lost, or finished twice or with another answer";
    EXPECT_EQ(0, proof->Dispatch.Violations) << "the node's counts disagree with the opens that succeeded";
    EXPECT_GT(proof->AloneCounted, 0) << "no schedule asked before the other open";
    EXPECT_GT(proof->BothCounted, 0) << "no schedule asked after it";
}

TEST_F(DispatchSchedTest, ARefusedOplockRequestIsFinishedOnceAndSaysSo)
{
    static OplockRequestProof proof;

    proof = {};
    proof.Refuse = true;

    ProveOplockRequest(&proof);
}

TEST_F(DispatchSchedTest, AGrantedOplockRequestIsFinishedOnceHoweverSoonItIsBroken)
{
    static OplockRequestProof proof;

    proof = {};

    ProveOplockRequest(&proof);
    EXPECT_GT(proof.BrokenFirst, 0) << "no schedule broke the oplock before the request returned";
}

struct FastIoProof
{
    OplockRequestProof Request;
    IO_STACK_LOCATION ReadStack;
    IRP Read;

    long LeftOn;
    long Allowed;
    long NotAllowed;
};

UCHAR FastIoFlag(const FastIoProof* proof)
{
    const PFCB fcb = (PFCB)proof->Request.Dispatch.OpenerA.FileObject.FsContext;

    KmSchedNoteFootprint(&fcb->Header.Oplock, 1, 0);

    return fcb->Header.IsFastIoPossible;
}

void FastIoRequestThread(void* Parameter)
{
    OplockRequestThread(&((FastIoProof*)Parameter)->Request);
}

void FastIoReadThread(void* Parameter)
{
    FastIoProof* proof = (FastIoProof*)Parameter;

    ShimCallDriver(BlorgRead, proof->Request.Dispatch.Volume, &proof->Read);

    proof->Allowed += (FastIoIsPossible == FastIoFlag(proof));
    proof->NotAllowed += (FastIoIsPossible != FastIoFlag(proof));
}

void FastIoSetup(void* Parameter)
{
    FastIoProof* proof = (FastIoProof*)Parameter;

    OplockRequestBuild(&proof->Request);
    AllowUnlockedReadState((PFCB)proof->Request.Dispatch.OpenerA.FileObject.FsContext);

    memset(&proof->ReadStack, 0, sizeof(proof->ReadStack));
    memset(&proof->Read, 0, sizeof(proof->Read));

    proof->ReadStack.MajorFunction = IRP_MJ_READ;
    proof->ReadStack.DeviceObject = proof->Request.Dispatch.Volume;
    proof->ReadStack.FileObject = &proof->Request.Dispatch.OpenerA.FileObject;
    proof->ReadStack.Parameters.Read.Length = 1;
    proof->ReadStack.Parameters.Read.ByteOffset.QuadPart = MAXLONG64 - 1;
    proof->Read.Flags = IRP_NOCACHE;
    proof->Read.StackLocation = &proof->ReadStack;

    KmSchedSpawn(FastIoRequestThread, proof);
    KmSchedSpawn(FastIoReadThread, proof);
}

void FastIoTeardown(void* Parameter)
{
    FastIoProof* proof = (FastIoProof*)Parameter;

    proof->LeftOn += (!ShimOplockGranted() || FastIoIsPossible == FastIoFlag(proof));

    ShimBreakGrantedOplock();
    DispatchProofTeardown(&proof->Request.Dispatch);
}

TEST_F(DispatchSchedTest, NoInterleavingLeavesFastIoOnUnderAnExclusiveOplock)
{
    static FastIoProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(FastIoSetup, FastIoTeardown, &proof));

    EXPECT_EQ(0, proof.LeftOn);
    EXPECT_GT(proof.Allowed, 0) << "no schedule let the read turn fast I/O on";
    EXPECT_GT(proof.NotAllowed, 0) << "no schedule granted the oplock first";
}

struct LockProof
{
    DispatchProof Dispatch;
    IO_STACK_LOCATION LockStack[3];
    IRP Locks[3];
    LARGE_INTEGER Length;
    IO_STACK_LOCATION ReadStack;
    IRP Read;

    long Wrong;
};

NTSTATUS SendLock(LockProof* proof, int index)
{
    return ShimCallDriver(BlorgLockControl, proof->Dispatch.Volume, &proof->Locks[index]);
}

void PrepareLock(LockProof* proof, int index, UCHAR minor, OpenerState* owner, LONGLONG start)
{
    PIO_STACK_LOCATION stack = &proof->LockStack[index];

    stack->MajorFunction = IRP_MJ_LOCK_CONTROL;
    stack->MinorFunction = minor;
    stack->Flags = SL_EXCLUSIVE_LOCK;
    stack->DeviceObject = proof->Dispatch.Volume;
    stack->FileObject = &owner->FileObject;
    stack->Parameters.LockControl.ByteOffset.QuadPart = start;
    stack->Parameters.LockControl.Length = &proof->Length;
    proof->Locks[index].StackLocation = stack;
}

void LockThread(void* Parameter)
{
    LockProof* proof = (LockProof*)Parameter;

    proof->Wrong += (STATUS_SUCCESS != SendLock(proof, 1));
}

void UnlockThread(void* Parameter)
{
    LockProof* proof = (LockProof*)Parameter;

    proof->Wrong += (STATUS_SUCCESS != SendLock(proof, 2));
}

void LockReadThread(void* Parameter)
{
    LockProof* proof = (LockProof*)Parameter;

    ShimCallDriver(BlorgRead, proof->Dispatch.Volume, &proof->Read);
}

void LockSetup(void* Parameter)
{
    LockProof* proof = (LockProof*)Parameter;

    DispatchBuild(&proof->Dispatch);
    ShimCallDriver(BlorgCreate, proof->Dispatch.Volume, &proof->Dispatch.OpenerA.CreateIrp);
    ShimCallDriver(BlorgCreate, proof->Dispatch.Volume, &proof->Dispatch.OpenerB.CreateIrp);
    AllowUnlockedReadState((PFCB)proof->Dispatch.Node);

    memset(proof->LockStack, 0, sizeof(proof->LockStack));
    memset(proof->Locks, 0, sizeof(proof->Locks));
    memset(&proof->ReadStack, 0, sizeof(proof->ReadStack));
    memset(&proof->Read, 0, sizeof(proof->Read));
    proof->Length.QuadPart = 8;

    PrepareLock(proof, 0, IRP_MN_LOCK, &proof->Dispatch.OpenerB, 0);
    PrepareLock(proof, 1, IRP_MN_LOCK, &proof->Dispatch.OpenerA, 8);
    PrepareLock(proof, 2, IRP_MN_UNLOCK_SINGLE, &proof->Dispatch.OpenerB, 0);
    proof->Wrong += (STATUS_SUCCESS != SendLock(proof, 0));

    proof->ReadStack.MajorFunction = IRP_MJ_READ;
    proof->ReadStack.DeviceObject = proof->Dispatch.Volume;
    proof->ReadStack.FileObject = &proof->Dispatch.OpenerB.FileObject;
    proof->ReadStack.Parameters.Read.Length = 1;
    proof->ReadStack.Parameters.Read.ByteOffset.QuadPart = MAXLONG64 - 1;
    proof->Read.Flags = IRP_NOCACHE;
    proof->Read.StackLocation = &proof->ReadStack;

    KmSchedSpawn(LockThread, proof);
    KmSchedSpawn(UnlockThread, proof);
    KmSchedSpawn(LockReadThread, proof);
}

void LockTeardown(void* Parameter)
{
    LockProof* proof = (LockProof*)Parameter;
    const PFCB fcb = (PFCB)proof->Dispatch.Node;

    proof->Wrong += (FastIoIsQuestionable != fcb->Header.IsFastIoPossible || 1 != fcb->FileLock.Count);

    DispatchProofTeardown(&proof->Dispatch);
}

TEST_F(DispatchSchedTest, NoInterleavingLeavesFastIoUnquestionedOverALock)
{
    static LockProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(LockSetup, LockTeardown, &proof));

    EXPECT_EQ(0, proof.Wrong) << "a lock is held, and a fast read would not look for it";
}

struct UnwaitingOpenProof
{
    DispatchProof Dispatch;

    long Unopened;
    long ToldA;
    long ToldB;
};

void UnwaitingOpenSetup(void* Parameter)
{
    UnwaitingOpenProof* proof = (UnwaitingOpenProof*)Parameter;

    DispatchBuild(&proof->Dispatch);

    proof->Dispatch.OpenerA.CreateStack.Parameters.Create.Options |= FILE_COMPLETE_IF_OPLOCKED;
    proof->Dispatch.OpenerB.CreateStack.Parameters.Create.Options |= FILE_COMPLETE_IF_OPLOCKED;

    ShimForceNextOplockCheck(STATUS_OPLOCK_BREAK_IN_PROGRESS);

    KmSchedSpawn(OpenerThreadA, &proof->Dispatch);
    KmSchedSpawn(OpenerThreadB, &proof->Dispatch);
}

void UnwaitingOpenTeardown(void* Parameter)
{
    UnwaitingOpenProof* proof = (UnwaitingOpenProof*)Parameter;
    const OpenerState* openers[] = { &proof->Dispatch.OpenerA, &proof->Dispatch.OpenerB };
    long told[] = { 0, 0 };

    for (int i = 0; i < 2; ++i)
    {
        const NTSTATUS status = openers[i]->CreateIrp.IoStatus.Status;

        told[i] = (STATUS_OPLOCK_BREAK_IN_PROGRESS == status);
        proof->Unopened += (!Opened(openers[i]) || proof->Dispatch.Node != openers[i]->FileObject.FsContext ||
            nullptr == openers[i]->FileObject.FsContext2);
    }

    proof->Unopened += (1 != told[0] + told[1]);
    proof->ToldA += told[0];
    proof->ToldB += told[1];

    DispatchProofTeardown(&proof->Dispatch);
}

TEST_F(DispatchSchedTest, AnOpenThatWillNotWaitForABreakIsOpenedWhateverRunsBesideIt)
{
    static UnwaitingOpenProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(UnwaitingOpenSetup, UnwaitingOpenTeardown, &proof));

    EXPECT_EQ(0, proof.Unopened) << "an open reported success with no file behind it";
    EXPECT_EQ(0, proof.Dispatch.Violations) << "the node's counts disagree with the opens that succeeded";
    EXPECT_GT(proof.ToldA, 0) << "the first open was never the one told of the break";
    EXPECT_GT(proof.ToldB, 0) << "nor was the second";
}

struct TwoAnswersProof
{
    DispatchProof Dispatch;
    CREATE_NET_RESULT Before;
    CREATE_NET_RESULT After;
    long TookAfter;

    long WentBack;
    long BeforeApplied;
    long AfterApplied;
};

const ULONG64 kSizeBefore = 5000;
const ULONG64 kSizeAfter = 6000;

void AnswerOpen(TwoAnswersProof* proof, OpenerState* opener, CREATE_NET_RESULT* answer)
{
    opener->CreateIrp.Tail.Overlay.DriverContext[0] =
        (PVOID)(ULONG_PTR)(IRP_CONTEXT_FLAG_WAIT | IRP_CONTEXT_FLAG_IN_FSP | IRP_CONTEXT_FLAG_NET_DONE);
    opener->CreateIrp.Tail.Overlay.DriverContext[1] = answer;

    FsRtlEnterFileSystem();
    opener->CreateIrp.IoStatus.Status =
        BlorgVolumeCreate(&opener->CreateIrp, &opener->CreateStack, proof->Dispatch.Volume);
    FsRtlExitFileSystem();
    opener->CreateIrp.CompletionCount = 1;
}

void BeforeAnswerThread(void* Parameter)
{
    TwoAnswersProof* proof = (TwoAnswersProof*)Parameter;

    AnswerOpen(proof, &proof->Dispatch.OpenerA, &proof->Before);
}

void AfterAnswerThread(void* Parameter)
{
    TwoAnswersProof* proof = (TwoAnswersProof*)Parameter;
    OpenerState* opener = &proof->Dispatch.OpenerB;

    AnswerOpen(proof, opener, &proof->After);

    proof->TookAfter = (LONGLONG)kSizeAfter == ((PFCB)proof->Dispatch.Node)->Header.FileSize.QuadPart;

    ShimCallDriver(BlorgCleanup, proof->Dispatch.Volume, &opener->CleanupIrp);
    ShimCallDriver(BlorgClose, proof->Dispatch.Volume, &opener->CloseIrp);
    opener->CreateIrp.CompletionCount = 0;
}

void TwoAnswersBuild(TwoAnswersProof* proof)
{
    DispatchBuild(&proof->Dispatch);
    memset(&((PFCB)proof->Dispatch.Node)->MetaTicket, 0, sizeof(PATH_CACHE_TICKET));
    proof->TookAfter = 0;

    proof->Before.Meta.Size = kSizeBefore;
    BlorgPathCacheTakeTicket(&proof->Before.Ticket);
    proof->Before.Path = &proof->Dispatch.Path;
    ShimAdvanceInterruptTime(1);
    proof->After.Meta.Size = kSizeAfter;
    BlorgPathCacheTakeTicket(&proof->After.Ticket);
    proof->After.Path = &proof->Dispatch.Path;
}

void TwoAnswersSetup(void* Parameter)
{
    TwoAnswersProof* proof = (TwoAnswersProof*)Parameter;

    TwoAnswersBuild(proof);

    KmSchedSpawn(BeforeAnswerThread, proof);
    KmSchedSpawn(AfterAnswerThread, proof);
}

void TwoAnswersTeardown(void* Parameter)
{
    TwoAnswersProof* proof = (TwoAnswersProof*)Parameter;
    const LONGLONG size = ((PFCB)proof->Dispatch.Node)->Header.FileSize.QuadPart;

    proof->WentBack += (proof->TookAfter && (LONGLONG)kSizeAfter != size);
    proof->BeforeApplied += ((LONGLONG)kSizeBefore == size);
    proof->AfterApplied += ((LONGLONG)kSizeAfter == size);

    DispatchProofTeardown(&proof->Dispatch);
}

TEST_F(DispatchSchedTest, NoInterleavingOfTwoAnswersTakesAFileBackToTheEarlier)
{
    static TwoAnswersProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(TwoAnswersSetup, TwoAnswersTeardown, &proof));

    EXPECT_EQ(0, proof.WentBack) << "a file that had its new size was given the old one again";
    EXPECT_EQ(0, proof.Dispatch.Violations) << "the node's counts disagree with the opens that succeeded";
    EXPECT_GT(proof.BeforeApplied, 0) << "no schedule kept the earlier answer while its handle was open";
    EXPECT_GT(proof.AfterApplied, 0) << "no schedule ended with the later one";
}

struct PurgeCloseProof
{
    TwoAnswersProof Answers;
    OpenerState Kept;

    long Closed;
    long NeverClosed;
    long Apart;
};

void CloseKept(PVOID Context)
{
    PurgeCloseProof* proof = (PurgeCloseProof*)Context;

    KmSchedNoteFootprint(&proof->Closed, sizeof(proof->Closed), 1);

    if (0 == proof->Closed++)
    {
        ShimCallDriver(BlorgClose, proof->Answers.Dispatch.Volume, &proof->Kept.CloseIrp);
    }
}

void PurgeCloseBeforeThread(void* Parameter)
{
    TwoAnswersProof* answers = &((PurgeCloseProof*)Parameter)->Answers;

    AnswerOpen(answers, &answers->Dispatch.OpenerA, &answers->Before);
}

void PurgeCloseAfterThread(void* Parameter)
{
    TwoAnswersProof* answers = &((PurgeCloseProof*)Parameter)->Answers;

    AnswerOpen(answers, &answers->Dispatch.OpenerB, &answers->After);
}

void PurgeCloseSetup(void* Parameter)
{
    PurgeCloseProof* proof = (PurgeCloseProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;

    TwoAnswersBuild(&proof->Answers);

    BlorgPathCacheTakeTicket(&((PFCB)dispatch->Node)->MetaTicket);
    PrepareOpener(&proof->Kept, dispatch);
    ShimCallDriver(BlorgCreate, dispatch->Volume, &proof->Kept.CreateIrp);
    ShimCallDriver(BlorgCleanup, dispatch->Volume, &proof->Kept.CleanupIrp);
    memset(&((PFCB)dispatch->Node)->MetaTicket, 0, sizeof(PATH_CACHE_TICKET));
    BlorgNodeDereference(dispatch->Node);

    proof->Closed = 0;
    ShimSetCachePageInRoutine(CloseKept, proof);

    KmSchedSpawn(PurgeCloseBeforeThread, proof);
    KmSchedSpawn(PurgeCloseAfterThread, proof);
}

void PurgeCloseTeardown(void* Parameter)
{
    PurgeCloseProof* proof = (PurgeCloseProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;

    ShimSetCachePageInRoutine(nullptr, nullptr);

    proof->NeverClosed += (0 == proof->Closed);
    proof->Apart += (dispatch->OpenerA.FileObject.FsContext != dispatch->OpenerB.FileObject.FsContext);
    dispatch->Node = BlorgNodeTableLookup(&dispatch->Path);

    DispatchProofTeardown(dispatch);
}

TEST_F(DispatchSchedTest, NoInterleavingFreesAFileWhosePurgeClosesTheLastHandleCcKept)
{
    static PurgeCloseProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(PurgeCloseSetup, PurgeCloseTeardown, &proof));

    EXPECT_EQ(0, proof.Apart) << "the two opens got a node each";
    EXPECT_EQ(0, proof.Answers.Dispatch.Violations) << "the node's counts disagree with the opens that succeeded";
    EXPECT_EQ(0, proof.NeverClosed) << "a schedule purged nothing";
}

struct ReopenProof
{
    TwoAnswersProof Answers;
    bool LastClosed;

    long KeptOld;
    long Joined;
    long Refreshed;
};

void ReopenCloseThread(void* Parameter)
{
    ReopenProof* proof = (ReopenProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;
    OpenerState* opener = &dispatch->OpenerA;
    PCOMMON_CONTEXT node = (PCOMMON_CONTEXT)opener->FileObject.FsContext;

    ShimCallDriver(BlorgCleanup, dispatch->Volume, &opener->CleanupIrp);

    FsRtlEnterFileSystem();
    ExAcquireResourceSharedLite(node->Header.Resource, TRUE);
    proof->LastClosed = (0 == node->ShareAccess.OpenCount);
    ExReleaseResourceLite(node->Header.Resource);
    FsRtlExitFileSystem();

    ShimCallDriver(BlorgClose, dispatch->Volume, &opener->CloseIrp);
    opener->CreateIrp.CompletionCount = 0;
    ShimDrainWorkItems();
}

void ReopenOpenThread(void* Parameter)
{
    OpenerThreadB(&((ReopenProof*)Parameter)->Answers.Dispatch);
}

void ReopenSetup(void* Parameter)
{
    ReopenProof* proof = (ReopenProof*)Parameter;
    TwoAnswersProof* answers = &proof->Answers;
    DispatchProof* dispatch = &answers->Dispatch;

    DispatchBuild(dispatch);
    ShimCallDriver(BlorgCreate, dispatch->Volume, &dispatch->OpenerA.CreateIrp);
    memset(&((PFCB)dispatch->Node)->MetaTicket, 0, sizeof(PATH_CACHE_TICKET));

    answers->After.Meta.Size = kSizeAfter;
    BlorgPathCacheInsertExists(&dispatch->Path, &answers->After.Meta, TicketNow());

    KmSchedSpawn(ReopenCloseThread, proof);
    KmSchedSpawn(ReopenOpenThread, proof);
}

void ReopenTeardown(void* Parameter)
{
    ReopenProof* proof = (ReopenProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;

    dispatch->Node = (PCOMMON_CONTEXT)dispatch->OpenerB.FileObject.FsContext;

    const bool refreshed = ((LONGLONG)kSizeAfter == dispatch->Node->Header.FileSize.QuadPart);

    proof->KeptOld += proof->LastClosed && !refreshed;
    proof->Joined += !refreshed;
    proof->Refreshed += refreshed;

    DispatchProofTeardown(dispatch);
    BlorgPathCacheCleanup();
    BlorgPathCacheInit();
}

TEST_F(DispatchSchedTest, NoInterleavingReopensAnOldVersionOnceItsLastHandleHasClosed)
{
    static ReopenProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(ReopenSetup, ReopenTeardown, &proof));

    EXPECT_EQ(0, proof.KeptOld) << "an open went by a handle that had closed before it was counted";
    EXPECT_EQ(0, proof.Answers.Dispatch.Violations);
    EXPECT_GT(proof.Joined, 0) << "no schedule opened the file beside the old handle";
    EXPECT_GT(proof.Refreshed, 0) << "no schedule opened it after the close";
}

const USHORT kFolderBytes = sizeof(L"\\media") - sizeof(WCHAR);

struct FolderProof
{
    TwoAnswersProof Answers;
    PCOMMON_CONTEXT Folder;
    bool Replaced;

    long Unopened;
    long Kept;
    long HeldPast;
    long LetGoFirst;
    volatile long Closed;
};

void FolderAnswerThread(void* Parameter)
{
    FolderProof* proof = (FolderProof*)Parameter;

    FsRtlEnterFileSystem();
    BlorgPathCacheInsertExists(proof->Answers.After.Path, &proof->Answers.After.Meta, &proof->Answers.After.Ticket);
    FsRtlExitFileSystem();
    AnswerOpen(&proof->Answers, &proof->Answers.Dispatch.OpenerA, &proof->Answers.After);

    KmSchedNoteFootprint((const void*)&proof->Closed, sizeof(proof->Closed), 0);
    proof->HeldPast += (0 == proof->Closed);
    proof->LetGoFirst += (0 != proof->Closed);
}

void FolderOpenThread(void* Parameter)
{
    OpenerThreadB(&((FolderProof*)Parameter)->Answers.Dispatch);
}

void FolderCloseThread(void* Parameter)
{
    FolderProof* proof = (FolderProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;

    ShimCallDriver(BlorgCleanup, dispatch->Volume, &dispatch->OpenerB.CleanupIrp);
    ShimCallDriver(BlorgClose, dispatch->Volume, &dispatch->OpenerB.CloseIrp);
    InterlockedIncrement(&proof->Closed);
}

void FolderSetup(void* Parameter)
{
    FolderProof* proof = (FolderProof*)Parameter;
    TwoAnswersProof* answers = &proof->Answers;
    DispatchProof* dispatch = &answers->Dispatch;

    DispatchBuild(dispatch);
    BlorgNodeDereference(dispatch->Node);
    dispatch->Node = nullptr;
    proof->Closed = 0;

    static UNICODE_STRING folder;
    folder = dispatch->Path;
    folder.Length = folder.MaximumLength = kFolderBytes;

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.IsDirectory = TRUE;
    BlorgPathCacheInsertExists(&folder, &meta, TicketNow());

    answers->After.Meta.IsDirectory = !proof->Replaced;
    answers->After.Meta.LastModifiedTime = 7;
    BlorgPathCacheTakeTicket(&answers->After.Ticket);
    answers->After.Path = &folder;
    dispatch->OpenerA.FileObject.FileName.Length = kFolderBytes;
    dispatch->OpenerB.FileObject.FileName.Length = kFolderBytes;

    if (proof->Replaced)
    {
        ShimCallDriver(BlorgCreate, dispatch->Volume, &dispatch->OpenerB.CreateIrp);
        KmSchedSpawn(FolderCloseThread, proof);
    }
    else
    {
        proof->Folder = OpenNode(&folder, &meta, dispatch->Volume);
        KmSchedSpawn(FolderOpenThread, proof);
    }

    KmSchedSpawn(FolderAnswerThread, proof);
}

void FolderTeardown(void* Parameter)
{
    FolderProof* proof = (FolderProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;

    proof->Unopened += (!Opened(&dispatch->OpenerA) || !Opened(&dispatch->OpenerB) ||
        proof->Replaced != (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(dispatch->OpenerA.FileObject.FsContext)));

    ShimCallDriver(BlorgCleanup, dispatch->Volume, &dispatch->OpenerA.CleanupIrp);
    ShimCallDriver(BlorgClose, dispatch->Volume, &dispatch->OpenerA.CloseIrp);

    if (!proof->Replaced)
    {
        ShimCallDriver(BlorgCleanup, dispatch->Volume, &dispatch->OpenerB.CleanupIrp);
        ShimCallDriver(BlorgClose, dispatch->Volume, &dispatch->OpenerB.CloseIrp);
        BlorgNodeDereference(proof->Folder);
    }

    proof->Kept += (nullptr != BlorgNodeTableLookup(proof->Answers.After.Path));

    DispatchProofTeardown(dispatch);
    BlorgPathCacheCleanup();
    BlorgPathCacheInit();
}

TEST_F(DispatchSchedTest, NoInterleavingOpensAFolderAgainstHalfOfAnUpdate)
{
    static FolderProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(FolderSetup, FolderTeardown, &proof));

    EXPECT_EQ(0, proof.Unopened);
    EXPECT_EQ(0, proof.Kept);
}

TEST_F(DispatchSchedTest, NoInterleavingLosesAFolderReplacedWhileItsLastHandleCloses)
{
    static FolderProof proof;

    proof = {};
    proof.Replaced = true;

    ASSERT_NO_FATAL_FAILURE(Prove(FolderSetup, FolderTeardown, &proof));

    EXPECT_EQ(0, proof.Unopened);
    EXPECT_EQ(0, proof.Kept) << "a node outlived every handle";
    EXPECT_GT(proof.HeldPast, 0) << "no schedule replaced the folder while its handle was open";
    EXPECT_GT(proof.LetGoFirst, 0) << "nor after it had closed";
}

struct SizeQueryProof
{
    TwoAnswersProof Answers;
    IO_STACK_LOCATION Stack;
    IRP Irp;
    FILE_NETWORK_OPEN_INFORMATION Info;

    long Torn;
    long Old;
    long New;
};

void SizeQueryThread(void* Parameter)
{
    SizeQueryProof* proof = (SizeQueryProof*)Parameter;

    ShimCallDriver(BlorgQueryInformation, proof->Answers.Dispatch.Volume, &proof->Irp);
}

void SizeAnswerThread(void* Parameter)
{
    TwoAnswersProof* proof = &((SizeQueryProof*)Parameter)->Answers;

    AnswerOpen(proof, &proof->Dispatch.OpenerA, &proof->After);
}

void SizeQuerySetup(void* Parameter)
{
    SizeQueryProof* proof = (SizeQueryProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;

    DispatchBuild(dispatch);
    dispatch->OpenerB.SecurityContext.DesiredAccess = FILE_READ_ATTRIBUTES;
    ShimCallDriver(BlorgCreate, dispatch->Volume, &dispatch->OpenerB.CreateIrp);

    memset(&((PFCB)dispatch->Node)->MetaTicket, 0, sizeof(PATH_CACHE_TICKET));
    proof->Answers.After.Meta.Size = kSizeAfter;
    proof->Answers.After.Meta.LastModifiedTime = kSizeAfter;
    BlorgPathCacheTakeTicket(&proof->Answers.After.Ticket);
    proof->Answers.After.Path = &dispatch->Path;

    memset(&proof->Stack, 0, sizeof(proof->Stack));
    proof->Stack.MajorFunction = IRP_MJ_QUERY_INFORMATION;
    proof->Stack.FileObject = &dispatch->OpenerB.FileObject;
    proof->Stack.DeviceObject = dispatch->Volume;
    proof->Stack.Parameters.QueryFile.FileInformationClass = FileNetworkOpenInformation;
    proof->Stack.Parameters.QueryFile.Length = sizeof(proof->Info);

    memset(&proof->Irp, 0, sizeof(proof->Irp));
    proof->Irp.StackLocation = &proof->Stack;
    proof->Irp.AssociatedIrp.SystemBuffer = &proof->Info;

    KmSchedSpawn(SizeQueryThread, proof);
    KmSchedSpawn(SizeAnswerThread, proof);
}

void SizeQueryTeardown(void* Parameter)
{
    SizeQueryProof* proof = (SizeQueryProof*)Parameter;
    const bool newSize = ((LONGLONG)kSizeAfter == proof->Info.EndOfFile.QuadPart);

    proof->Torn += (newSize != ((LONGLONG)kSizeAfter == proof->Info.LastWriteTime.QuadPart));
    proof->Old += !newSize;
    proof->New += newSize;

    DispatchProofTeardown(&proof->Answers.Dispatch);
}

TEST_F(DispatchSchedTest, NoInterleavingAnswersAQueryWithHalfOfAnUpdate)
{
    static SizeQueryProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(SizeQuerySetup, SizeQueryTeardown, &proof));

    EXPECT_EQ(0, proof.Torn) << "a size came back with the times of another version";
    EXPECT_GT(proof.Old, 0) << "no schedule asked before the update";
    EXPECT_GT(proof.New, 0) << "no schedule asked after it";
}

struct FaultProof
{
    TwoAnswersProof Answers;
    FILE_OBJECT FileObject;
    IO_STACK_LOCATION Stack;
    IRP Irp;

    long Wrong;
    long Applied;
};

void FaultThread(void* Parameter)
{
    FaultProof* proof = (FaultProof*)Parameter;

    ShimCallDriver(BlorgRead, proof->Answers.Dispatch.Volume, &proof->Irp);
}

void FaultOpenThread(void* Parameter)
{
    TwoAnswersProof* proof = &((FaultProof*)Parameter)->Answers;

    AnswerOpen(proof, &proof->Dispatch.OpenerA, &proof->After);
}

void FaultSetup(void* Parameter)
{
    FaultProof* proof = (FaultProof*)Parameter;
    DispatchProof* dispatch = &proof->Answers.Dispatch;

    DispatchBuild(dispatch);

    PFCB fcb = (PFCB)dispatch->Node;

    memset(&fcb->MetaTicket, 0, sizeof(PATH_CACHE_TICKET));
    proof->Answers.After.Meta.Size = kSizeAfter;
    BlorgPathCacheTakeTicket(&proof->Answers.After.Ticket);
    proof->Answers.After.Path = &dispatch->Path;

    memset(&proof->FileObject, 0, sizeof(proof->FileObject));
    proof->FileObject.FsContext = fcb;
    proof->FileObject.DeviceObject = dispatch->Volume;
    proof->FileObject.SectionObjectPointer = &fcb->NonPaged->SectionObjectPointers;

    memset(&proof->Stack, 0, sizeof(proof->Stack));
    proof->Stack.MajorFunction = IRP_MJ_READ;
    proof->Stack.FileObject = &proof->FileObject;
    proof->Stack.DeviceObject = dispatch->Volume;
    proof->Stack.Parameters.Read.Length = PAGE_SIZE;
    proof->Stack.Parameters.Read.ByteOffset.QuadPart = 4 * PAGE_SIZE;

    memset(&proof->Irp, 0, sizeof(proof->Irp));
    proof->Irp.StackLocation = &proof->Stack;
    proof->Irp.Flags = IRP_PAGING_IO | IRP_NOCACHE;

    KmSchedSpawn(FaultThread, proof);
    KmSchedSpawn(FaultOpenThread, proof);
}

void FaultTeardown(void* Parameter)
{
    FaultProof* proof = (FaultProof*)Parameter;

    proof->Wrong += 1 != proof->Irp.CompletionCount || STATUS_END_OF_FILE != proof->Irp.IoStatus.Status;
    proof->Applied += ((LONGLONG)kSizeAfter == ((PFCB)proof->Answers.Dispatch.Node)->Header.FileSize.QuadPart);

    DispatchProofTeardown(&proof->Answers.Dispatch);
}

TEST_F(DispatchSchedTest, NoInterleavingReadsAFilesSizeWhileAnOpenChangesIt)
{
    static FaultProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(FaultSetup, FaultTeardown, &proof));

    EXPECT_EQ(0, proof.Wrong);
    EXPECT_EQ(0, proof.Answers.Dispatch.Violations);
    EXPECT_GT(proof.Applied, 0) << "no schedule gave the file its new size";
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
    query->Irp.Flags = IRP_SYNCHRONOUS_API;
}

void FirstQueryThread(void* Parameter)
{
    DirCtrlProof* proof = (DirCtrlProof*)Parameter;

    proof->First.Status = ShimCallDriver(BlorgDirectoryControl, proof->Volume, &proof->First.Irp);
}

void RestartScanThread(void* Parameter)
{
    DirCtrlProof* proof = (DirCtrlProof*)Parameter;

    proof->Restart.Status = ShimCallDriver(BlorgDirectoryControl, proof->Volume, &proof->Restart.Irp);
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
    BlorgCreateCCB(&proof->Ccb, proof->Volume);

    PDIRECTORY_INFO listing = BuildSyntheticListing(2, 1);
    BlorgPathCachePublishListing(&proof->Dcb->FullPath, listing, TicketNow());
    BlorgReleaseDirectoryInfo(listing);

    KmSchedAllowRaces(&proof->Ccb->Flags, sizeof(proof->Ccb->Flags), 0);
    KmSchedAllowRaces(&proof->Ccb->SearchPattern, sizeof(proof->Ccb->SearchPattern), 0);
    KmSchedAllowRaces(&proof->Ccb->CurrentIndex, sizeof(proof->Ccb->CurrentIndex), 1);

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

    ASSERT_NO_FATAL_FAILURE(Prove(DirCtrlProofSetup, DirCtrlProofTeardown, &proof));

    EXPECT_EQ(0, proof.Violations)
        << "a query on the shared handle did not enumerate the cached listing";
}

struct WatchProof
{
    DirCtrlProof Folder;
    PCHANGE_BATCH Batch;

    long Untold;
    long Ended;
    long ToldNext;
};

void WatchThread(void* Parameter)
{
    DirCtrlProof* proof = &((WatchProof*)Parameter)->Folder;

    proof->Restart.Status = ShimCallDriver(BlorgDirectoryControl, proof->Volume, &proof->Restart.Irp);
}

void FeedReturnsThread(void* Parameter)
{
    BlorgChangeFeedReceive(STATUS_SUCCESS, ((WatchProof*)Parameter)->Batch);
}

void WatchSetup(void* Parameter)
{
    WatchProof* proof = (WatchProof*)Parameter;
    DirCtrlProof* folder = &proof->Folder;

    BlorgChangeFeedReceive(STATUS_IO_TIMEOUT, nullptr);

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"\\media");

    BlorgCreateDCB(&folder->Dcb, (CSHORT)BLORGFS_DCB_SIGNATURE, &name, folder->Volume);
    BlorgCreateCCB(&folder->Ccb, folder->Volume);

    for (QueryState* watch : { &folder->First, &folder->Restart })
    {
        PrepareQuery(watch, folder, 0);
        watch->Stack.MinorFunction = IRP_MN_NOTIFY_CHANGE_DIRECTORY;
    }

    ShimCallDriver(BlorgDirectoryControl, folder->Volume, &folder->First.Irp);
    FsRtlNotifyCleanup(nullptr, &BlorgGetVolumeDeviceExtension(folder->Volume)->NotifyList, folder->Ccb);

    proof->Batch = (PCHANGE_BATCH)ExAllocatePoolZero(PagedPool, sizeof(CHANGE_BATCH), 'TCRT');
    proof->Batch->Epoch = 7;
    proof->Batch->Reset = TRUE;

    KmSchedSpawn(WatchThread, proof);
    KmSchedSpawn(FeedReturnsThread, proof);
}

void WatchTeardown(void* Parameter)
{
    WatchProof* proof = (WatchProof*)Parameter;
    DirCtrlProof* folder = &proof->Folder;
    const NTSTATUS status = folder->Restart.Irp.IoStatus.Status;

    proof->Untold += (1 != folder->Restart.Irp.CompletionCount);
    proof->Ended += (STATUS_NOTIFY_CLEANUP == status);
    proof->ToldNext += (STATUS_NOTIFY_ENUM_DIR == status);

    FsRtlNotifyCleanup(nullptr, &BlorgGetVolumeDeviceExtension(folder->Volume)->NotifyList, folder->Ccb);
    BlorgFreeFileContext(folder->Ccb, folder->Volume);
    BlorgFreeFileContext(folder->Dcb, folder->Volume);
}

TEST_F(DispatchSchedTest, NoInterleavingLeavesAWatcherUntoldOfALoss)
{
    static WatchProof proof;

    proof = {};

    ShimReset();
    proof.Folder.Volume = StructsModelCreateVolume();
    global.VolumeDeviceObject = proof.Folder.Volume;

    const BOOLEAN feedWasOn = global.ChangeFeed;
    global.ChangeFeed = TRUE;
    BlorgChangeFeedStart(proof.Folder.Volume);

    Prove(WatchSetup, WatchTeardown, &proof);

    BlorgChangeFeedStop();
    global.ChangeFeed = feedWasOn;
    global.VolumeDeviceObject = nullptr;
    StructsModelDestroyVolume(proof.Folder.Volume);

    EXPECT_EQ(0, proof.Untold) << "a watch waits for a change that was already missed";
    EXPECT_GT(proof.Ended, 0) << "no schedule watched before the feed came back";
    EXPECT_GT(proof.ToldNext, 0) << "no schedule watched after it";
}

}
