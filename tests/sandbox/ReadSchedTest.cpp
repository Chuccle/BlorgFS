//
// Exhaustive interleaving proof that the fair share strands no read
// (ReadFair in Read.c), through the real dispatch, the real client and
// SandboxSocket.h's peer.
//
// A read past the budget is held, and only the completion of another fetch
// lets it go. So a read must never be put on the held list once the last
// completion that could release it has gone past: nothing would look at the
// list again, and whoever asked for the read would wait for ever. ReadTest's
// fair-share tests each fix one order. The one that matters is a completion
// landing between the admission finding the link full and the read reaching
// the list, which is where the admission lets go of the lock to allocate its
// work item.
//
// Two reads only: a third would go out on the empty link and its completion
// would release a stranded one.
//
// The others close a handle while each kind of cached read of it is running
// (ReadAcquireCacheMap in Read.c, CleanupVolume in Cleanup.c).
//

#include <gtest/gtest.h>

extern "C" {
#include "SandboxSocket.h"
#include "Scheduler.h"
}

#include "DeviceKindScope.h"
#include "SchedProof.h"

namespace
{

const ULONG kLength = 4;
const int kReads = 2;

struct FairRead
{
    FILE_OBJECT FileObject;
    IO_STACK_LOCATION Stack;
    IRP Irp;
    CCB Ccb;
    unsigned char Buffer[kLength];
};

struct FairProof
{
    PDEVICE_OBJECT Volume;
    PFCB Fcb;
    FairRead Reads[kReads];

    long Held;
    long Stranded;
    long OnTheLink;
};

//
// One read-ahead of the file, as Cc issues one.
//
void IssueReadAhead(FairProof* proof, FairRead* read)
{
    read->Ccb.NodeTypeCode = BLORGFS_CCB_SIGNATURE;
    read->Ccb.NodeByteSize = sizeof(CCB);

    read->FileObject.FsContext = proof->Fcb;
    read->FileObject.FsContext2 = &read->Ccb;
    read->FileObject.DeviceObject = proof->Volume;
    read->FileObject.SectionObjectPointer = &proof->Fcb->NonPaged->SectionObjectPointers;

    read->Stack.MajorFunction = IRP_MJ_READ;
    read->Stack.FileObject = &read->FileObject;
    read->Stack.DeviceObject = proof->Volume;
    read->Stack.Parameters.Read.Length = kLength;

    read->Irp.StackLocation = &read->Stack;
    read->Irp.Flags = IRP_PAGING_IO | IRP_NOCACHE;
    read->Irp.MdlAddress = IoAllocateMdl(read->Buffer, kLength, FALSE, FALSE, nullptr);

    IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP));
    ShimCallDriver(BlorgRead, proof->Volume, &read->Irp);
    IoSetTopLevelIrp(nullptr);
}

void ReadAheadThread(void* Parameter)
{
    FairProof* proof = (FairProof*)Parameter;

    IssueReadAhead(proof, &proof->Reads[1]);
}

void AnswerThread(void* Parameter)
{
    (void)Parameter;

    SandboxDrainCompletions();
}

//
// The first read is on the link when the threads start, and the budget is
// its size, so another is held for as long as it stays there.
//
void FairSetup(void* Parameter)
{
    static const SANDBOX_STEP script[] =
    {
        { SandboxStepDeliver, (const unsigned char*)"HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ",
          sizeof("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ") - 1, STATUS_SUCCESS, FALSE }
    };

    FairProof* proof = (FairProof*)Parameter;

    SandboxInitialize();
    BlorgReadInit();
    BlorgStatisticsReset();
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    global.ReadFairBudget = kLength;
    global.ReadFairFetches = READ_FAIR_FETCHES;

    proof->Volume = StructsModelCreateVolume();
    global.VolumeDeviceObject = proof->Volume;

    UNICODE_STRING name;
    name.Buffer = const_cast<PWSTR>(L"\\media\\copy.bin");
    name.Length = (USHORT)(wcslen(name.Buffer) * sizeof(wchar_t));
    name.MaximumLength = name.Length;

    BlorgCreateFCB(&proof->Fcb, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, proof->Volume, 4096);
    InitializeListHead(&proof->Fcb->Links);

    memset(proof->Reads, 0, sizeof(proof->Reads));
    IssueReadAhead(proof, &proof->Reads[0]);

    KmSchedSpawn(ReadAheadThread, proof);
    KmSchedSpawn(AnswerThread, proof);
}

//
// Whatever the threads left on the link is answered here, and what that
// releases is issued and answered in turn. A read still not completed then
// has nothing left that could complete it.
//
void FairTeardown(void* Parameter)
{
    FairProof* proof = (FairProof*)Parameter;

    do
    {
        SandboxDrainCompletions();
    } while (ShimDrainWorkItems() > 0);

    for (FairRead& read : proof->Reads)
    {
        if (1 != read.Irp.CompletionCount || STATUS_SUCCESS != read.Irp.IoStatus.Status)
        {
            proof->Stranded++;
        }

        IoFreeMdl(read.Irp.MdlAddress);
    }

    BLORGFS_STATISTICS_RESPONSE response;
    BlorgStatisticsQuery(&response);

    proof->Held += (0 != response.Totals.ReadsHeld);
    proof->OnTheLink += (0 != response.FetchesActive);

    global.ReadFairBudget = 0;
    global.VolumeDeviceObject = nullptr;

    BlorgCleanupWskClient();
    BlorgFreeFileContext(proof->Fcb, proof->Volume);
    StructsModelDestroyVolume(proof->Volume);
}

//
// How a cached read uses the handle's cache map.
//
enum CloseKind
{
    CloseCopied,    // copied by CcCopyReadEx, on a map it makes itself
    CloseMdl,       // CcMdlRead, on a map it makes itself
    ClosePosted,    // the same as CloseCopied, on a system worker
    CloseRefused,   // refused by the cache manager, and fetched uncached
    CloseAsync,     // finished later by the cache manager, on another thread
    CloseAsyncTwo,  // the same, beside a copied read of the same handle
    CloseFastIo     // FsRtlCopyRead, which holds the FCB resource
};

struct CloseRead
{
    IO_STACK_LOCATION Stack;
    IRP Irp;
    unsigned char Buffer[kLength];
};

//
// One handle, read by one thread and cleaned up by another, as when a program
// closes an overlapped handle while it reads. The third thread is the system's
// worker.
//
struct CloseProof
{
    CloseKind Kind;
    PDEVICE_OBJECT Volume;
    PFCB Fcb;
    CCB Ccb;
    FILE_OBJECT FileObject;
    CloseRead First;
    CloseRead Read;
    CloseRead Second;
    IO_STACK_LOCATION CleanupStack;
    IRP CleanupIrp;
    IO_STATUS_BLOCK FastStatus;
    BOOLEAN FastHandled;
    LONG GranuleSets;

    long Served;
    long Refused;
    long Wrong;
    long GranuleMoved;
};

void PrepareCloseRead(CloseProof* proof, CloseRead* read, BOOLEAN Mdl)
{
    memset(read, 0, sizeof(*read));
    read->Stack.MajorFunction = IRP_MJ_READ;
    read->Stack.MinorFunction = Mdl ? IRP_MN_MDL : 0;
    read->Stack.FileObject = &proof->FileObject;
    read->Stack.DeviceObject = proof->Volume;
    read->Stack.Parameters.Read.Length = kLength;
    read->Irp.StackLocation = &read->Stack;

    if (!Mdl)
    {
        read->Irp.MdlAddress = IoAllocateMdl(read->Buffer, kLength, FALSE, FALSE, nullptr);
    }
}

//
// A thread starts after everything CloseSetup did, which race detection does
// not know: setup releases the proof itself, and each thread acquires it.
//
CloseProof* CloseThreadStart(void* Parameter)
{
    KmSchedNoteAcquire(Parameter);

    return (CloseProof*)Parameter;
}

void CloseReadThread(void* Parameter)
{
    CloseProof* proof = CloseThreadStart(Parameter);

    if (CloseFastIo == proof->Kind)
    {
        LARGE_INTEGER offset = {};

        proof->FastHandled = BlorgFastIoRead(&proof->FileObject, &offset, kLength, TRUE, 0,
            proof->Read.Buffer, &proof->FastStatus, proof->Volume);
        return;
    }

    ShimCallDriver(BlorgRead, proof->Volume, &proof->Read.Irp);
}

void CloseSecondThread(void* Parameter)
{
    CloseProof* proof = CloseThreadStart(Parameter);

    ShimCallDriver(BlorgRead, proof->Volume, &proof->Second.Irp);
}

void CloseCleanupThread(void* Parameter)
{
    CloseProof* proof = CloseThreadStart(Parameter);

    ShimCallDriver(BlorgCleanup, proof->Volume, &proof->CleanupIrp);
}

void CloseWorkerThread(void* Parameter)
{
    CloseThreadStart(Parameter);

    ShimDrainWorkItems();
}

void CloseSetup(void* Parameter)
{
    static const SANDBOX_STEP script[] =
    {
        { SandboxStepDeliver, (const unsigned char*)"HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ",
          sizeof("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ") - 1, STATUS_SUCCESS, FALSE }
    };

    CloseProof* proof = (CloseProof*)Parameter;

    SandboxInitialize();
    BlorgReadInit();
    BlorgStatisticsReset();
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    ShimReadAheadGranularityReset();
    global.ReadFairFetches = READ_FAIR_FETCHES;
    global.ReadAheadGranularity = READ_AHEAD_GRANULARITY;
    global.ReadAheadMaxGranularity = READ_AHEAD_MAX_GRANULARITY;
    global.ReadAheadAdapt = TRUE;

    proof->Volume = StructsModelCreateVolume();
    global.VolumeDeviceObject = proof->Volume;

    UNICODE_STRING name;
    name.Buffer = const_cast<PWSTR>(L"\\media\\clip.bin");
    name.Length = (USHORT)(wcslen(name.Buffer) * sizeof(wchar_t));
    name.MaximumLength = name.Length;

    BlorgCreateFCB(&proof->Fcb, (CSHORT)BLORGFS_FCB_SIGNATURE, &name, proof->Volume, 4096);
    InitializeListHead(&proof->Fcb->Links);
    proof->Fcb->UncleanCount = 1;

    memset(&proof->Ccb, 0, sizeof(proof->Ccb));
    proof->Ccb.NodeTypeCode = BLORGFS_CCB_SIGNATURE;
    proof->Ccb.NodeByteSize = sizeof(CCB);
    ExInitializeRundownProtection(&proof->Ccb.CacheMapRundown);

    memset(&proof->FileObject, 0, sizeof(proof->FileObject));
    proof->FileObject.FsContext = proof->Fcb;
    proof->FileObject.FsContext2 = &proof->Ccb;
    proof->FileObject.DeviceObject = proof->Volume;
    proof->FileObject.SectionObjectPointer = &proof->Fcb->NonPaged->SectionObjectPointers;

    PrepareCloseRead(proof, &proof->First, FALSE);
    PrepareCloseRead(proof, &proof->Read, CloseMdl == proof->Kind);
    PrepareCloseRead(proof, &proof->Second, FALSE);
    proof->FastHandled = FALSE;

    memset(&proof->CleanupStack, 0, sizeof(proof->CleanupStack));
    memset(&proof->CleanupIrp, 0, sizeof(proof->CleanupIrp));
    proof->CleanupStack.MajorFunction = IRP_MJ_CLEANUP;
    proof->CleanupStack.FileObject = &proof->FileObject;
    proof->CleanupStack.DeviceObject = proof->Volume;
    proof->CleanupIrp.StackLocation = &proof->CleanupStack;

    //
    // A handle that has been read before has its map, and the read under
    // proof is the one that shrinks its read-ahead granule.
    //
    if (CloseAsync == proof->Kind || CloseAsyncTwo == proof->Kind || CloseFastIo == proof->Kind)
    {
        ShimCallDriver(BlorgRead, proof->Volume, &proof->First.Irp);

        proof->Ccb.ReadAheadAgreement = 1;
        proof->Fcb->ReadAheadConsumedBytes = 4ull * READ_AHEAD_GRANULARITY;
        proof->Fcb->ReadAheadFetchedBytes = 64ull * READ_AHEAD_GRANULARITY;
    }

    proof->GranuleSets = ShimReadAheadGranularitySets();

    if (CloseRefused == proof->Kind)
    {
        ShimForceNextCcCopyReadMiss();
        ShimForceNextCcAsyncCopyRead(ShimCcAsyncRefuses, STATUS_SUCCESS);
    }
    else if (CloseAsync == proof->Kind || CloseAsyncTwo == proof->Kind)
    {
        ShimForceNextCcCopyReadMiss();
    }

    KmSchedNoteRelease(proof);

    if (ClosePosted == proof->Kind)
    {
        BlorgFsdPostRequest(&proof->Read.Irp);
    }
    else
    {
        KmSchedSpawn(CloseReadThread, proof);
    }

    if (CloseAsyncTwo == proof->Kind)
    {
        KmSchedSpawn(CloseSecondThread, proof);
    }

    KmSchedSpawn(CloseCleanupThread, proof);

    if (ClosePosted == proof->Kind || CloseAsync == proof->Kind || CloseAsyncTwo == proof->Kind)
    {
        KmSchedSpawn(CloseWorkerThread, proof);
    }
}

//
// Every read completes once, with its bytes or refused, and leaves no map on a
// handle that is closed. A forced miss a refused read did not use up is
// cleared for the next schedule.
//
void CloseTeardown(void* Parameter)
{
    CloseProof* proof = (CloseProof*)Parameter;

    do
    {
        SandboxDrainCompletions();
    } while (ShimDrainWorkItems() > 0);

    BOOLEAN served = proof->FastHandled;

    if (CloseFastIo != proof->Kind)
    {
        CloseRead* reads[] = { &proof->Read, &proof->Second };

        for (int i = 0; i < ((CloseAsyncTwo == proof->Kind) ? 2 : 1); ++i)
        {
            const NTSTATUS status = reads[i]->Irp.IoStatus.Status;

            proof->Wrong += 1 != reads[i]->Irp.CompletionCount ||
                (STATUS_SUCCESS != status && STATUS_FILE_CLOSED != status);
        }

        served = (STATUS_SUCCESS == proof->Read.Irp.IoStatus.Status);
    }

    proof->Served += served;
    proof->Refused += !served;
    proof->Wrong += (nullptr != proof->FileObject.PrivateCacheMap) || 1 != proof->CleanupIrp.CompletionCount;
    proof->GranuleMoved += (ShimReadAheadGranularitySets() != proof->GranuleSets);

    ShimClearCcMisses();

    for (CloseRead* read : { &proof->First, &proof->Read, &proof->Second })
    {
        if (read->Irp.MdlAddress)
        {
            IoFreeMdl(read->Irp.MdlAddress);
        }
    }

    global.VolumeDeviceObject = nullptr;

    BlorgCleanupWskClient();
    BlorgFreeFileContext(proof->Fcb, proof->Volume);
    StructsModelDestroyVolume(proof->Volume);
}

//
// The cache map is a registered access, so a teardown that nothing orders
// against a use of it is reported as a race.
//
void ProveClose(CloseKind Kind, CloseProof* proof)
{
    const ULONG granularity = global.ReadAheadGranularity;
    const ULONG maxGranularity = global.ReadAheadMaxGranularity;
    const BOOLEAN adapt = global.ReadAheadAdapt;

    *proof = {};
    proof->Kind = Kind;

    Prove(CloseSetup, CloseTeardown, proof);

    global.ReadAheadGranularity = granularity;
    global.ReadAheadMaxGranularity = maxGranularity;
    global.ReadAheadAdapt = adapt;

    EXPECT_EQ(0, proof->Wrong) << "a read finished wrongly, or left a cache map behind";
    EXPECT_GT(proof->Served, 0) << "no schedule served the read";
    EXPECT_GT(proof->Refused, 0) << "no schedule ran the cleanup first";
}

class ReadSchedTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("ReadSchedTest teardown");
    }
};

TEST_F(ReadSchedTest, NoInterleavingStrandsAHeldRead)
{
    static FairProof proof;

    proof = {};

    KM_SCHED_RESULT result =
        KmExploreInterleavings(FairSetup, FairTeardown, &proof, 100000);

    //
    // ASSERT, not EXPECT: a deadlocked schedule abandons its replay, so any
    // assertion after this one would run against corrupted state.
    //
    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 100000)
        << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_EQ(0, proof.Stranded) << "a held read was never released";
    EXPECT_EQ(0, proof.OnTheLink);

    EXPECT_GT(proof.Held, 0) << "no schedule held a read";

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

TEST_F(ReadSchedTest, NoInterleavingTakesTheCacheMapFromACopiedRead)
{
    static CloseProof proof;

    ProveClose(CloseCopied, &proof);
}

TEST_F(ReadSchedTest, NoInterleavingTakesTheCacheMapFromAMdlRead)
{
    static CloseProof proof;

    ProveClose(CloseMdl, &proof);
}

TEST_F(ReadSchedTest, NoInterleavingTakesTheCacheMapFromAPostedRead)
{
    static CloseProof proof;

    ProveClose(ClosePosted, &proof);
}

TEST_F(ReadSchedTest, NoInterleavingTakesTheCacheMapFromARefusedRead)
{
    static CloseProof proof;

    ProveClose(CloseRefused, &proof);
}

TEST_F(ReadSchedTest, NoInterleavingTakesTheCacheMapFromAReadTheCacheManagerFinishes)
{
    static CloseProof proof;

    ProveClose(CloseAsync, &proof);

    EXPECT_GT(proof.GranuleMoved, 0) << "no schedule moved the read-ahead granule";
}

TEST_F(ReadSchedTest, NoInterleavingTakesTheCacheMapFromAPairOfReads)
{
    static CloseProof proof;

    ProveClose(CloseAsyncTwo, &proof);

    EXPECT_GT(proof.GranuleMoved, 0) << "no schedule moved the read-ahead granule";
}

TEST_F(ReadSchedTest, NoInterleavingTakesTheCacheMapFromAFastRead)
{
    static CloseProof proof;

    ProveClose(CloseFastIo, &proof);

    EXPECT_GT(proof.GranuleMoved, 0) << "no schedule moved the read-ahead granule";
}

} // namespace
