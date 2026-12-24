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

#include <gtest/gtest.h>

extern "C" {
#include "SandboxSocket.h"
#include "Scheduler.h"
}

#include "DeviceKindScope.h"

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

} // namespace
