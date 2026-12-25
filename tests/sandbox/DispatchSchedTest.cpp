//
// Exhaustive interleaving proof of concurrent dispatch, through the real
// public IRP_MJ entry points -- BlorgCreate -- rather than through an
// internal function called directly.
//
// Every proof before this one in the project tested a function BELOW
// dispatch: BlorgNodeTableLookup, the socket
// watchdog's completion routine. This one tests the thing a real I/O
// request actually goes through first: two threads opening the SAME file
// at the same time, both landing in BlorgVolumeCreate's warm-node branch,
// both taking Fcb->Header.Resource exclusive around the composite
// IoCheckShareAccess-plus-RefCount-increment mutation Create.c's own
// comment calls out as needing to be atomic.
//
// The claim under proof: no interleaving of two concurrent opens
// - corrupts Header.Resource (double release, wrong-owner release,
//   recursive acquisition -- each already a fatal model violation, so a
//   run that hits one aborts rather than reporting a count),
// - leaves ShareAccess.OpenCount or the FCB's RefCount inconsistent with
//   the number of opens that actually reported success,
// - lets two openers touch the share access with nothing ordering them.
//
// CreateOpenNode is `static` in Create.c, so it is not reachable from a
// different translation unit -- which is exactly why this drives
// BlorgCreate itself rather than it: the
// alternative would be re-declaring driver internals as external, testing
// a copy of the contract rather than the contract.
//
// The last is what notices the resource not being taken at all. The share
// counts are plain fields, so without the lock an open is one step to the
// scheduler, the two openers run one after the other, and every count ends
// right. The model's share access routines register each access instead,
// and race detection reports two that no lock orders.
//

#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "Scheduler.h"

NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject);
}

#include "ListingBuilder.h"
#include "InsertUnderVcb.h"
#include "SchedProof.h"

namespace
{

//
// Three separate IRPs sharing one FILE_OBJECT, the way real I/O traffic
// does: the kernel never reuses one IRP across IRP_MJ_CREATE, CLEANUP and
// CLOSE, so a test that did would exercise a shape no real request ever
// takes. Reusing the Create IRP for Cleanup was the first version of this
// test's own bug -- it tripped "IoCompleteRequest on an already-completed
// IRP" because the Completed flag from Create's own completion was still
// set, which is a defect in the test's IRP plumbing, not in BlorgFS.
//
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

    //
    // The B: symlink's backing disk device object, normally set once by
    // DriverCreateDiskDeviceObject at mount and read by CreateOpenNode
    // to wire FileObject->Vpb on a successful open. Modelled here as a bare
    // DEVICE_OBJECT with a VPB, not through the real disk-device creation
    // path -- BlorgVolumeCreate never touches its contents beyond this one
    // pointer chase, so building the real DDO would add setup with nothing
    // under test.
    //
    DEVICE_OBJECT DiskDevice;
    VPB DiskVpb;

    OpenerState OpenerA;
    OpenerState OpenerB;

    volatile long Violations;
};

//
// Builds one real CREATE IRP the way the I/O manager would for
// FILE_OPEN, generous sharing, read access -- nothing about this opener
// is unusual, which is the point: the race is ordinary concurrent access
// to one file, not a crafted edge case.
//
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

    //
    // BlorgCreate's device-type switch reads this to route to
    // BlorgVolumeCreate; StructsModelCreateVolume does not set it; a test
    // that forgot this would silently exercise nothing.
    //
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

    //
    // Published, idle, zero handles: the file exists and is warm-findable
    // before either opener runs, which is what makes this a race between
    // two opens rather than a race with the cold-open path (already a
    // different, and already node-table-proven, concern). Stamped as just
    // read, so the warm path trusts it without a lookup
    // (CreateFcbIsCurrent).
    //
    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    PCOMMON_CONTEXT node = nullptr;
    InsertUnderVcb(proof->Root, &proof->Path, &meta, proof->Volume, &node);
    BlorgPathCacheTakeTicket(&((PFCB)node)->MetaTicket);
    PublishIdle(node);
    proof->Node = node;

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

    //
    // Both threads have already been joined by the time teardown runs, so
    // this reads IoStatus.Status and the node's counters single-threaded --
    // safe, and it is the only point in the replay where "how many opens
    // actually succeeded" and "what the node's own counters say" can be
    // compared without racing either.
    //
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

        if (proof->Node->RefCount != expectedOpens)
        {
            InterlockedIncrement(&proof->Violations);
        }

        //
        // Close whatever succeeded, through the real dispatch entries, so
        // the node returns to idle for the next replay -- BlorgCleanup
        // removes share access under Header.Resource, BlorgClose drops
        // the node-table reference the node-table proof already covers.
        //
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

        ShimDrainWorkItems();
    }

    //
    // Root DCB, VCB and the volume device object itself are rebuilt fresh
    // every replay in Setup, so they must be torn down here or their
    // resources' lock identities leak one per replay -- exactly the
    // "more than 2048 locks modelled" the model reports, correctly, when
    // this was missing. BlorgFreeFileContext is what calls
    // ExDeleteResourceLite, which is what returns the id.
    //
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

    KmSchedSetRaceDetection(1);

    KM_SCHED_RESULT result =
        KmExploreInterleavings(DispatchProofSetup, DispatchProofTeardown, &proof, 20000);

    KmSchedSetRaceDetection(0);

    EXPECT_EQ(0, KmSchedRaceCount()) << "two openers' share access updates were not ordered";

    EXPECT_EQ(0, proof.Violations)
        << "an interleaving left ShareAccess/RefCount inconsistent with "
           "the opens that actually succeeded";

    //
    // ASSERT, not EXPECT: a deadlocked schedule abandons its replay, so any
    // assertion after this one would run against corrupted state.
    //
    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 20000)
        << "hit the schedule cap -- sampled, not exhausted";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

//
// An open parked by the oplock package, whose holder answers from another
// thread before the check that parked it has returned. The second pass then
// runs on a worker while the first still holds the node's resource and pin.
// The open must be completed once, by the second pass, and the first pass
// must not touch the IRP again, which the model reports. Nothing holds the
// node once the first pass lets go of it, so it may be reaped before the
// second gets to it, which then opens another. The teardown checks the counts
// of whichever was opened, as it does above.
//
struct ParkedOpenProof
{
    DispatchProof Dispatch;

    long Unfinished;
    long AnsweredFirst;
    long Reaped;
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
    BlorgPathCacheInsertExists(&proof->Dispatch.Path, &meta, nullptr);

    ShimForceNextOplockCheck(STATUS_PENDING);

    KmSchedSpawn(OpenerThreadA, &proof->Dispatch);
    KmSchedSpawn(OplockHolderThread, proof);
}

void ParkedOpenTeardown(void* Parameter)
{
    ParkedOpenProof* proof = (ParkedOpenProof*)Parameter;
    const IRP* irp = &proof->Dispatch.OpenerA.CreateIrp;
    PCOMMON_CONTEXT opened = C_CAST(PCOMMON_CONTEXT, proof->Dispatch.OpenerA.FileObject.FsContext);

    proof->Reaped += (opened != proof->Dispatch.Node);
    proof->Dispatch.Node = opened;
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
    EXPECT_GT(proof.Reaped, 0) << "no schedule reaped the node between the passes";
}

//
// An oplock request against another open of the same file. The oplock package
// has the request from the moment the driver hands it over: a refusal
// finishes it before the call returns, and a grant may be broken, which
// finishes it too, just as soon. Either way it is finished once and by the
// package, the caller is told what became of it (ShimCallDriver checks the
// status against the request), and the driver does not touch it again, which
// the model reports.
//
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

//
// A read against a grant of an exclusive oplock on the same handle, which the
// read does not break. Whatever the order, fast I/O is off once the oplock is
// held. The read is past the end of the file, so it ends once it has been
// through the oplock.
//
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
    return ((PFCB)proof->Request.Dispatch.OpenerA.FileObject.FsContext)->Header.IsFastIoPossible;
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

//
// Two opens that will not wait for an oplock break, one of which is told that
// one is under way. That status is a success, so whichever gets it must have
// been opened, and counted, like the other: the teardown checks both against
// the node's counts and closes them.
//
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

//
// Two opens of one resident file, closed and out of date, that asked the
// server either side of a change to it. The answers may be applied in either
// order and the second may find the first's handle gone, which is when an FCB
// may take a new size. One that has taken the later answer never goes back to
// the earlier.
//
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

void TwoAnswersSetup(void* Parameter)
{
    TwoAnswersProof* proof = (TwoAnswersProof*)Parameter;

    DispatchBuild(&proof->Dispatch);
    memset(&((PFCB)proof->Dispatch.Node)->MetaTicket, 0, sizeof(PATH_CACHE_TICKET));
    proof->TookAfter = 0;

    proof->Before.Meta.Size = kSizeBefore;
    BlorgPathCacheTakeTicket(&proof->Before.Ticket);
    ShimAdvanceInterruptTime(1);
    proof->After.Meta.Size = kSizeAfter;
    BlorgPathCacheTakeTicket(&proof->After.Ticket);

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

    ASSERT_NO_FATAL_FAILURE(Prove(TwoAnswersSetup, TwoAnswersTeardown, &proof, true));

    EXPECT_EQ(0, proof.WentBack) << "a file that had its new size was given the old one again";
    EXPECT_EQ(0, proof.Dispatch.Violations) << "the node's counts disagree with the opens that succeeded";
    EXPECT_GT(proof.BeforeApplied, 0) << "no schedule kept the earlier answer while its handle was open";
    EXPECT_GT(proof.AfterApplied, 0) << "no schedule ended with the later one";
}

//
// Two queries on one directory handle: a first query, and a restart scan
// issued before the first one has set the handle's pattern. The restart
// sees no pattern, so it takes the resource exclusive as an initial query
// would, and when the first query gets in ahead of it, finds the pattern
// set on taking it. It must still replace the handle's snapshot under the
// resource exclusive: converting to shared there, as it once did, let a
// query holding the resource shared enumerate a snapshot the restart was
// freeing. DirCtrl.c asserts the exclusive hold before any replace, and
// the model's conversion is real under the scheduler, so the interleaving
// that converts fails that assertion.
//
// The directory's listing is cached, so neither query reaches the network.
// Both carry WAIT, as DirCtrlTest's do, so neither is posted when it meets
// the other's hold. The restart always enumerates from the start; the first
// query finds nothing left when the restart ran ahead of it and took every
// entry, which is the one other answer either order allows.
//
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

} // namespace
