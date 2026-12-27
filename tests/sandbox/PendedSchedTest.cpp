#include <gtest/gtest.h>

extern "C" {
#include "SandboxSocket.h"
#include "Scheduler.h"
}

#include "DeviceKindScope.h"
#include "SandboxPump.h"
#include "SchedProof.h"
#include "UnlockedReadState.h"

namespace
{

const ULONG kLength = 4;

#define ANSWER "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ"
#define DELIVER_ANSWER { SandboxStepDeliver, (const unsigned char*)ANSWER, sizeof(ANSWER) - 1, STATUS_SUCCESS, FALSE }

const SANDBOX_STEP kAnswers[] = { DELIVER_ANSWER, DELIVER_ANSWER, DELIVER_ANSWER };

const SANDBOX_STEP kAnswersLate[] =
{
    { SandboxStepStall, nullptr, 0, STATUS_SUCCESS, FALSE },
    DELIVER_ANSWER, DELIVER_ANSWER, DELIVER_ANSWER
};

struct PendedRead
{
    PFCB Fcb;
    FILE_OBJECT FileObject;
    IO_STACK_LOCATION Stack;
    IRP Irp;
    CCB Ccb;
    unsigned char Buffer[kLength];

    void Prepare(PDEVICE_OBJECT volume, PFCB fcb, bool uncached)
    {
        memset(this, 0, sizeof(*this));

        Fcb = fcb;

        Ccb.NodeTypeCode = BLORGFS_CCB_SIGNATURE;
        Ccb.NodeByteSize = sizeof(CCB);
        ExInitializePushLock(&Ccb.CacheMapLock);

        FileObject.FsContext = fcb;
        FileObject.FsContext2 = &Ccb;
        FileObject.DeviceObject = volume;
        FileObject.SectionObjectPointer = &fcb->NonPaged->SectionObjectPointers;

        Stack.MajorFunction = IRP_MJ_READ;
        Stack.FileObject = &FileObject;
        Stack.DeviceObject = volume;
        Stack.Parameters.Read.Length = kLength;

        Irp.StackLocation = &Stack;
        Irp.Flags = uncached ? (IRP_PAGING_IO | IRP_NOCACHE) : 0;
        Irp.MdlAddress = IoAllocateMdl(Buffer, kLength, FALSE, FALSE, nullptr);
    }

    void Issue()
    {
        ShimCallDriver(BlorgRead, FileObject.DeviceObject, &Irp);
    }

    bool Waiting() const
    {
        KmSchedNoteFootprint(&Fcb->NonPaged->ReadWaiting, sizeof(LIST_ENTRY), 0);

        return !IsListEmpty(&Fcb->NonPaged->ReadWaiting);
    }

    bool Finished() const
    {
        KmSchedNoteFootprint(&Irp, sizeof(Irp), 0);

        return 0 != Irp.CompletionCount;
    }

    bool Served() const
    {
        return 1 == Irp.CompletionCount && STATUS_SUCCESS == Irp.IoStatus.Status &&
            kLength == Irp.IoStatus.Information && 0 == memcmp(Buffer, "WXYZ", kLength);
    }
};

struct PendedProof
{
    PDEVICE_OBJECT Volume;
    PFCB Files[2];
    PendedRead Reads[4];
    int ReadCount;

    long Unserved;
    long OnTheLink;
    long Contended;

    void Build(ULONG fetches)
    {
        static const wchar_t* const paths[] = { L"\\media\\copy.bin", L"\\media\\clip.bin" };

        SandboxInitialize();
        BlorgReadInit();
        BlorgStatisticsReset();
        SandboxSetPeerScript(kAnswers, RTL_NUMBER_OF(kAnswers));
        global.ReadFairBudget = 0;
        global.ReadFairFetches = fetches;

        Volume = StructsModelCreateVolume();
        global.VolumeDeviceObject = Volume;

        for (int i = 0; i < 2; ++i)
        {
            UNICODE_STRING name;
            name.Buffer = const_cast<PWSTR>(paths[i]);
            name.Length = (USHORT)(wcslen(name.Buffer) * sizeof(wchar_t));
            name.MaximumLength = name.Length;

            BlorgCreateFCB(&Files[i], (CSHORT)BLORGFS_FCB_SIGNATURE, &name, Volume, 4096);
            InitializeListHead(&Files[i]->Links);
            AllowUnlockedReadState(Files[i]);
        }

        ReadCount = 0;
    }

    PendedRead* Add(PFCB fcb, bool uncached)
    {
        PendedRead* read = &Reads[ReadCount++];

        read->Prepare(Volume, fcb, uncached);

        return read;
    }

    static void Settle()
    {
        do
        {
            SandboxDrainCompletions();
        } while (ShimDrainWorkItems() > 0);
    }

    void TearDown()
    {
        Settle();

        for (int i = 0; i < ReadCount; ++i)
        {
            Unserved += !Reads[i].Served();
            IoFreeMdl(Reads[i].Irp.MdlAddress);
        }

        BLORGFS_STATISTICS_RESPONSE response;
        BlorgStatisticsQuery(&response);
        OnTheLink += (0 != response.FetchesActive);

        global.ReadFairFetches = READ_FAIR_FETCHES;
        global.VolumeDeviceObject = nullptr;

        BlorgCleanupWskClient();
        BlorgFreeFileContext(Files[0], Volume);
        BlorgFreeFileContext(Files[1], Volume);
        StructsModelDestroyVolume(Volume);
    }
};

int Always(void* Context)
{
    (void)Context;

    return 1;
}

void Nothing(void* Context)
{
    (void)Context;
}

class PendedSchedTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("PendedSchedTest teardown");
    }
};

enum { TurnStalled, TurnAhead, TurnOther, TurnWaiting };

struct TurnProof : PendedProof
{
    long HeldUp;
};

void TurnAheadThread(void* Parameter)
{
    ((TurnProof*)Parameter)->Reads[TurnAhead].Issue();
}

void TurnWaitingThread(void* Parameter)
{
    TurnProof* proof = (TurnProof*)Parameter;

    proof->Reads[TurnWaiting].Issue();

    const bool ahead = proof->Reads[TurnAhead].Waiting();
    const bool behind = proof->Reads[TurnWaiting].Waiting();

    proof->Contended += ahead && behind;
}

int TurnFinished(void* Parameter)
{
    return ((const TurnProof*)Parameter)->Reads[TurnOther].Finished();
}

void TurnAnswerThread(void* Parameter)
{
    Pump pump = { Always, TurnFinished, Nothing, Parameter };

    pump.Run();
}

void TurnSetup(void* Parameter)
{
    TurnProof* proof = (TurnProof*)Parameter;

    proof->Build(1);

    PendedRead* stalled = proof->Add(proof->Files[0], true);
    proof->Add(proof->Files[0], true);
    PendedRead* other = proof->Add(proof->Files[1], true);
    proof->Add(proof->Files[1], true);

    SandboxSetPeerScript(kAnswersLate, RTL_NUMBER_OF(kAnswersLate));
    stalled->Issue();
    SandboxSetPeerScript(kAnswers, RTL_NUMBER_OF(kAnswers));
    other->Issue();

    KmSchedSpawn(TurnAheadThread, proof);
    KmSchedSpawn(TurnWaitingThread, proof);
    KmSchedSpawn(TurnAnswerThread, proof);
}

void TurnTeardown(void* Parameter)
{
    TurnProof* proof = (TurnProof*)Parameter;

    PendedProof::Settle();

    proof->HeldUp += !proof->Reads[TurnOther].Served() || !proof->Reads[TurnWaiting].Served();

    SandboxResumeStalled();
    proof->TearDown();
}

TEST_F(PendedSchedTest, NoInterleavingHoldsAFilesReadBehindAnotherFiles)
{
    static TurnProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(TurnSetup, TurnTeardown, &proof));

    EXPECT_EQ(0, proof.HeldUp) << "a file with nothing in flight waited for another file's fetch";
    EXPECT_EQ(0, proof.Unserved);
    EXPECT_EQ(0, proof.OnTheLink);
    EXPECT_GT(proof.Contended, 0) << "no schedule had both files' reads waiting at once";
}

enum { RefusedFault, RefusedRead };

void RefusedReadThread(void* Parameter)
{
    PendedProof* proof = (PendedProof*)Parameter;

    proof->Reads[RefusedRead].Issue();
    proof->Contended += proof->Reads[RefusedRead].Waiting();
}

int RefusedFinished(void* Parameter)
{
    const PendedProof* proof = (const PendedProof*)Parameter;

    return proof->Reads[RefusedFault].Finished() && proof->Reads[RefusedRead].Finished();
}

void RefusedAnswerThread(void* Parameter)
{
    Pump pump = { Always, RefusedFinished, Nothing, Parameter };

    pump.Run();
}

void RefusedSetup(void* Parameter)
{
    PendedProof* proof = (PendedProof*)Parameter;

    proof->Build(1);
    proof->Add(proof->Files[0], true)->Issue();
    proof->Add(proof->Files[0], false);

    ShimForceNextCcCopyReadMiss();
    ShimForceNextCcAsyncCopyRead(ShimCcAsyncRefuses, STATUS_SUCCESS);

    KmSchedSpawn(RefusedReadThread, proof);
    KmSchedSpawn(RefusedAnswerThread, proof);
}

void PendedTeardown(void* Parameter)
{
    ((PendedProof*)Parameter)->TearDown();
}

TEST_F(PendedSchedTest, ACachedReadTheCacheManagerRefusesIsServedOnce)
{
    static PendedProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(RefusedSetup, PendedTeardown, &proof));

    EXPECT_EQ(0, proof.Unserved) << "a refused read was lost, failed or served without its bytes";
    EXPECT_EQ(0, proof.OnTheLink);
    EXPECT_GT(proof.Contended, 0) << "no schedule held the refused read for its turn";
}

int ReadParked(void* Parameter)
{
    (void)Parameter;

    return ShimOplockParked();
}

void ParkedReadThread(void* Parameter)
{
    PendedProof* proof = (PendedProof*)Parameter;

    proof->Reads[0].Issue();
    proof->Contended += proof->Reads[0].Finished();
}

void ParkedHolderThread(void* Parameter)
{
    (void)Parameter;

    KmSchedWaitUntilClaim(ReadParked, nullptr, Nothing, nullptr, "a read to be parked");
    ShimAcknowledgeOplockBreak();
}

int ParkedFinished(void* Parameter)
{
    return ((const PendedProof*)Parameter)->Reads[0].Finished();
}

void ParkedAnswerThread(void* Parameter)
{
    Pump pump = { Always, ParkedFinished, Nothing, Parameter };

    pump.Run();
}

void ParkedSetup(void* Parameter)
{
    PendedProof* proof = (PendedProof*)Parameter;

    proof->Build(READ_FAIR_FETCHES);
    proof->Add(proof->Files[0], false);

    ShimForceNextOplockCheck(STATUS_PENDING);
    ShimForceNextCcCopyReadMiss();
    ShimForceNextCcAsyncCopyRead(ShimCcAsyncRefuses, STATUS_SUCCESS);

    KmSchedSpawn(ParkedReadThread, proof);
    KmSchedSpawn(ParkedHolderThread, proof);
    KmSchedSpawn(ParkedAnswerThread, proof);
}

TEST_F(PendedSchedTest, AReadParkedByAnOplockIsServedOnceHoweverSoonTheHolderAnswers)
{
    static PendedProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(ParkedSetup, PendedTeardown, &proof));

    EXPECT_EQ(0, proof.Unserved) << "a parked read was lost, failed or served without its bytes";
    EXPECT_EQ(0, proof.OnTheLink);
    EXPECT_GT(proof.Contended, 0) << "no schedule finished the read before its first dispatch returned";
}

}
