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

void IssueReadAhead(FairProof* proof, FairRead* read)
{
    read->Ccb.NodeTypeCode = BLORGFS_CCB_SIGNATURE;
    read->Ccb.NodeByteSize = sizeof(CCB);
    ExInitializePushLock(&read->Ccb.CacheMapLock);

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

enum CloseKind
{
    CloseCopied,
    ClosePosted,
    CloseRefused,
    CloseAsync,
    CloseAsyncTwo,
    CloseFastIo
};

struct CloseRead
{
    IO_STACK_LOCATION Stack;
    IRP Irp;
    unsigned char Buffer[kLength];
};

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

void PrepareCloseRead(CloseProof* proof, CloseRead* read)
{
    memset(read, 0, sizeof(*read));
    read->Stack.MajorFunction = IRP_MJ_READ;
    read->Stack.FileObject = &proof->FileObject;
    read->Stack.DeviceObject = proof->Volume;
    read->Stack.Parameters.Read.Length = kLength;
    read->Irp.StackLocation = &read->Stack;

    read->Irp.MdlAddress = IoAllocateMdl(read->Buffer, kLength, FALSE, FALSE, nullptr);
}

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
    ExInitializePushLock(&proof->Ccb.CacheMapLock);

    memset(&proof->FileObject, 0, sizeof(proof->FileObject));
    proof->FileObject.FsContext = proof->Fcb;
    proof->FileObject.FsContext2 = &proof->Ccb;
    proof->FileObject.DeviceObject = proof->Volume;
    proof->FileObject.SectionObjectPointer = &proof->Fcb->NonPaged->SectionObjectPointers;

    PrepareCloseRead(proof, &proof->First);
    PrepareCloseRead(proof, &proof->Read);
    PrepareCloseRead(proof, &proof->Second);
    proof->FastHandled = FALSE;

    memset(&proof->CleanupStack, 0, sizeof(proof->CleanupStack));
    memset(&proof->CleanupIrp, 0, sizeof(proof->CleanupIrp));
    proof->CleanupStack.MajorFunction = IRP_MJ_CLEANUP;
    proof->CleanupStack.FileObject = &proof->FileObject;
    proof->CleanupStack.DeviceObject = proof->Volume;
    proof->CleanupIrp.StackLocation = &proof->CleanupStack;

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

}
