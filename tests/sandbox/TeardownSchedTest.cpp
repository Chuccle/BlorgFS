//
// Exhaustive interleaving proofs of what the driver waits for before it
// takes something away: the HTTP client's drain, the change feed's stop and
// the disk cache's cleanup, and the pin that keeps a cached block's slot
// from being reused under a read.
//
// The three teardowns make one claim: once the call returns, nothing the
// driver started still runs, and nothing new starts. Each proof runs the
// real call against the work it has to wait for. As it returns the caller
// marks the driver gone; every completion checks the mark, and race
// detection reports a completion that is not ordered before it even when it
// happened to run first.
//
// They explore as PathCacheSchedTest.cpp's ExploreAtomic does: a step for
// every interlocked and unlocked access as well as every lock and wait, weak
// memory, and the reduction.
//

#include <gtest/gtest.h>

extern "C" {
#include "SandboxSocket.h"
#include "Scheduler.h"
}

#include "DeviceKindScope.h"

namespace
{

const char kNotFound[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";

const SANDBOX_STEP kNotFoundScript[] =
{
    { SandboxStepDeliver, (const unsigned char*)kNotFound, sizeof(kNotFound) - 1, STATUS_SUCCESS, FALSE }
};

//
// Whether the teardown under proof has returned. One plain variable, so that
// race detection covers it.
//
struct Gone
{
    long Marked;
    long UsedAfter;

    void Mark()
    {
        KmSchedNoteAccess(&Marked, 1);
        Marked = 1;
    }

    void Use()
    {
        KmSchedNoteAccess(&Marked, 0);
        UsedAfter += Marked;
    }
};

//
// Explores, and holds every proof here to the same standard: exhausted, no
// deadlock, no race. ASSERT on the deadlock, as an abandoned replay leaves
// state behind it.
//
void Prove(KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context)
{
    const int cap = 1000000;

    KmSchedSetAtomicYields(1);
    KmSchedSetWeakMemory(1);
    KmSchedSetReduction(1);
    KmSchedSetRaceDetection(1);

    const KM_SCHED_RESULT result = KmExploreInterleavings(Setup, Teardown, Context, cap);
    const long races = KmSchedRaceCount();

    KmSchedSetRaceDetection(0);
    KmSchedSetReduction(0);
    KmSchedSetWeakMemory(0);
    KmSchedSetAtomicYields(0);

    ASSERT_EQ(0, result.Deadlocks);
    EXPECT_EQ(0, result.Truncated) << "a schedule hit the depth cap";
    EXPECT_LT(result.Schedules, cap) << "hit the schedule cap -- sampled, not exhausted";
    EXPECT_EQ(0, races);

    printf("[  sched   ] %d interleavings, max depth %d\n", result.Schedules, result.MaxDepth);
}

//
// Runs completions and work items as the transport and the system's workers
// do, and then any I/O to the disk cache's file that was held back, until
// Finished says no more can come.
//
struct Pump
{
    int (*Ready)(void* Context);
    int (*Finished)(void* Context);
    void (*Serve)(void* Context);
    void* Context;

    int Pending() const
    {
        return (SandboxCompletionsPending() || ShimPendingWorkItems() > 0) && Ready(Context);
    }

    static int Wake(void* Parameter)
    {
        const Pump* pump = (const Pump*)Parameter;

        return pump->Pending() || pump->Finished(pump->Context);
    }

    static void Claim(void* Parameter)
    {
        (void)Parameter;
    }

    void Run()
    {
        for (;;)
        {
            KmSchedWaitUntilClaim(Wake, this, Claim, this, "something to complete");

            if (!Pending())
            {
                return;
            }

            Serve(Context);
            SandboxCompleteOne();
            ShimDrainWorkItems();
            DiskCacheModelCompleteHeld();
        }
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

//
// The HTTP client's drain. One request is waiting for its answer when unload
// begins and another is issued against it, so a schedule may refuse the
// second, or must wait for it too.
//
struct DrainProof
{
    DEVICE_OBJECT Device;
    Gone Driver;
    SIZE_T Allocated;
    long Issuing;
    long Outstanding;

    long Refused;
    long Accepted;
    long LeftAllocated;
};

void DrainAnswered(NTSTATUS Status, PCHANGE_BATCH Batch, PVOID Context)
{
    (void)Status;
    (void)Batch;

    DrainProof* proof = (DrainProof*)Context;

    proof->Driver.Use();
    KmSchedNoteFootprint(&proof->Outstanding, sizeof(long), 1);
    proof->Outstanding--;
}

void DrainIssue(DrainProof* proof)
{
    KmSchedNoteFootprint(&proof->Outstanding, sizeof(long), 1);
    proof->Outstanding++;

    if (STATUS_PENDING == BlorgHttpGetChanges(0, 0, DrainAnswered, proof))
    {
        proof->Accepted++;
        return;
    }

    KmSchedNoteFootprint(&proof->Outstanding, sizeof(long), 1);
    proof->Outstanding--;
    proof->Refused++;
}

void DrainIssueThread(void* Parameter)
{
    DrainProof* proof = (DrainProof*)Parameter;

    DrainIssue(proof);

    KmSchedNoteFootprint(&proof->Outstanding, sizeof(long), 1);
    proof->Issuing = 0;
}

int DrainFinished(void* Parameter)
{
    const DrainProof* proof = (const DrainProof*)Parameter;

    KmSchedNoteFootprint(&proof->Outstanding, sizeof(long), 0);

    return !proof->Issuing && 0 == proof->Outstanding;
}

void DrainAnswerThread(void* Parameter)
{
    Pump pump = { Always, DrainFinished, Nothing, Parameter };

    pump.Run();
}

void DrainUnloadThread(void* Parameter)
{
    DrainProof* proof = (DrainProof*)Parameter;

    BlorgDrainHttpClient();
    proof->Driver.Mark();
    proof->LeftAllocated += (ShimPoolOutstanding() != proof->Allocated);
}

void DrainSetup(void* Parameter)
{
    DrainProof* proof = (DrainProof*)Parameter;

    SandboxInitialize();
    BlorgStatisticsReset();
    SandboxSetPeerScript(kNotFoundScript, RTL_NUMBER_OF(kNotFoundScript));
    global.FileSystemDeviceObject = &proof->Device;

    proof->Driver.Marked = 0;
    proof->Allocated = ShimPoolOutstanding();
    proof->Outstanding = 0;
    proof->Issuing = 1;
    DrainIssue(proof);

    KmSchedSpawn(DrainUnloadThread, proof);
    KmSchedSpawn(DrainIssueThread, proof);
    KmSchedSpawn(DrainAnswerThread, proof);
}

void DrainTeardown(void* Parameter)
{
    (void)Parameter;

    BlorgCleanupWskClient();
    global.FileSystemDeviceObject = nullptr;
}

class TeardownSchedTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        BlorgPathCacheCleanup();
        BlorgPathCacheInit();
    }

    void TearDown() override
    {
        SandboxInitialize();
        KmAssertQuiescent("TeardownSchedTest teardown");
    }
};

TEST_F(TeardownSchedTest, TheHttpDrainWaitsForEveryRequestItLetIn)
{
    static DrainProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(DrainSetup, DrainTeardown, &proof));

    EXPECT_EQ(0, proof.Driver.UsedAfter) << "a request completed after the drain returned";
    EXPECT_EQ(0, proof.LeftAllocated) << "a request's memory was still held when the drain returned";
    EXPECT_GT(proof.Refused, 0) << "no schedule issued a request after the drain began";
    EXPECT_GT(proof.Accepted, proof.Refused) << "no schedule let the second request in";
}

//
// The change feed's stop. The follower runs as the driver starts it. The
// server answers one poll, and then holds the next until the stop is waiting
// for the thread: a server that kept answering would keep the follower going
// for as long as the explorer left the stop unrun. It answers 404, as one
// that predates the feed does: a reset would go live, and flush 512 cache
// buckets in every schedule.
//
struct FeedProof
{
    PDEVICE_OBJECT Volume;
    Gone Driver;
    long Polls;
    long Stopped;
    long LeftLive;
    long Busiest;
};

int FeedMayAnswer(void* Parameter)
{
    const FeedProof* proof = (const FeedProof*)Parameter;

    KmSchedNoteFootprint(&proof->Polls, sizeof(long), 0);

    return 0 == proof->Polls || ShimSystemThreadReferenced();
}

int FeedFinished(void* Parameter)
{
    const FeedProof* proof = (const FeedProof*)Parameter;

    KmSchedNoteFootprint(&proof->Stopped, sizeof(long), 0);

    return 0 != proof->Stopped;
}

void FeedServe(void* Parameter)
{
    FeedProof* proof = (FeedProof*)Parameter;

    proof->Driver.Use();
    KmSchedNoteFootprint(&proof->Polls, sizeof(long), 1);
    proof->Polls++;
}

void FeedServerThread(void* Parameter)
{
    Pump pump = { FeedMayAnswer, FeedFinished, FeedServe, Parameter };

    pump.Run();
}

void FeedStopThread(void* Parameter)
{
    FeedProof* proof = (FeedProof*)Parameter;

    BlorgChangeFeedStop();
    proof->Driver.Mark();

    KmSchedNoteFootprint(&proof->Stopped, sizeof(long), 1);
    proof->Stopped = 1;
    proof->LeftLive += global.ChangeFeedLive;
}

void FeedSetup(void* Parameter)
{
    FeedProof* proof = (FeedProof*)Parameter;

    SandboxInitialize();
    BlorgStatisticsReset();
    SandboxSetPeerScript(kNotFoundScript, RTL_NUMBER_OF(kNotFoundScript));
    BlorgPathCacheFollowFeed(TRUE);

    proof->Driver.Marked = 0;
    proof->Polls = 0;
    proof->Stopped = 0;
    proof->Volume = StructsModelCreateVolume();

    global.ChangeFeed = TRUE;
    BlorgChangeFeedStart(proof->Volume);

    KmSchedSpawn(FeedStopThread, proof);
    KmSchedSpawn(FeedServerThread, proof);
}

void FeedTeardown(void* Parameter)
{
    FeedProof* proof = (FeedProof*)Parameter;

    proof->Busiest = (proof->Polls > proof->Busiest) ? proof->Polls : proof->Busiest;
    global.ChangeFeed = FALSE;

    BlorgCleanupWskClient();
    StructsModelDestroyVolume(proof->Volume);
}

TEST_F(TeardownSchedTest, StoppingTheChangeFeedLeavesNothingOfItRunning)
{
    static FeedProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(FeedSetup, FeedTeardown, &proof));

    EXPECT_EQ(0, proof.Driver.UsedAfter) << "a poll was answered after the stop returned";
    EXPECT_EQ(0, proof.LeftLive) << "the stop left the caches on the feed's long lifetime";
    EXPECT_GT(proof.Busiest, 1) << "no schedule stopped the feed with a second poll in flight";
}

//
// The disk cache's cleanup, against a read being served, and then against two
// fetched blocks being taken and the worker that writes them. All four
// threads at once are past what can be exhausted. The model of the file reports
// anything sent to it, or finishing on it, once its handle is closed.
//
const ULONG kBlock = DISK_CACHE_BLOCK_SIZE;
const ULONG64 kModifiedTime = 0x01DB000000000000ull;

struct CacheProof
{
    DEVICE_OBJECT Device;
    DISK_CACHE_KEY Key;
    NON_PAGED_NODE Node;
    IRP Irp;
    bool Reads;
    long Filling;

    long Served;
    long Refused;
    long Wrong;
    long Written;
};

alignas(PAGE_SIZE) unsigned char CacheBody[3 * kBlock];
alignas(PAGE_SIZE) unsigned char CacheBuffer[kBlock];

CacheProof* CacheUnderProof;

void CacheAdmit(CacheProof* proof, ULONG64 Offset, ULONG Length)
{
    FILE_BUFFER body = {};
    body.BodyBuffer = (PCHAR)CacheBody + Offset;
    body.BodyBufferSize = Length;
    body.HasVersion = TRUE;
    body.VersionSize = sizeof(CacheBody);
    body.VersionTime = kModifiedTime;

    BlorgDiskCacheAdmit(&proof->Node, &body, Offset, Length);
}

void CacheReadCompleted(PIRP Irp, NTSTATUS Status, ULONG Valid, ULONG Fetches, BOOLEAN Refetch)
{
    (void)Irp;
    (void)Valid;
    (void)Fetches;
    (void)Refetch;

    if (!NT_SUCCESS(Status) || 0 != memcmp(CacheBuffer, CacheBody, kBlock))
    {
        CacheUnderProof->Wrong++;
    }
}

void CacheReadThread(void* Parameter)
{
    CacheProof* proof = (CacheProof*)Parameter;
    ULONG fetches = 0;

    if (BlorgDiskCacheRead(&proof->Irp, &proof->Key, nullptr, 0, kBlock, kBlock, &fetches, CacheReadCompleted))
    {
        proof->Served++;
    }
    else
    {
        proof->Refused++;
    }
}

void CacheFillThread(void* Parameter)
{
    CacheProof* proof = (CacheProof*)Parameter;

    CacheAdmit(proof, kBlock, 2 * kBlock);

    KmSchedNoteFootprint(&proof->Filling, sizeof(long), 1);
    proof->Filling = 0;
}

int CacheFillFinished(void* Parameter)
{
    const CacheProof* proof = (const CacheProof*)Parameter;

    KmSchedNoteFootprint(&proof->Filling, sizeof(long), 0);

    return !proof->Filling;
}

void CacheWorkerThread(void* Parameter)
{
    Pump pump = { Always, CacheFillFinished, Nothing, Parameter };

    pump.Run();
}

void CacheUnloadThread(void* Parameter)
{
    (void)Parameter;

    BlorgDiskCacheCleanup();
}

void CacheSetup(void* Parameter)
{
    CacheProof* proof = (CacheProof*)Parameter;

    CacheUnderProof = proof;

    SandboxInitialize();
    BlorgStatisticsReset();
    DiskCacheModelReset();
    global.FileSystemDeviceObject = &proof->Device;

    UNICODE_STRING store;
    RtlInitUnicodeString(&store, L"\\??\\C:\\ProgramData\\BlorgFS\\BlockCache.bin");
    BlorgDiskCacheInitialize(&store, 1);

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"\\media\\clip.bin");
    proof->Node = {};
    BlorgDiskCacheNoteFile(&proof->Node, &name, sizeof(CacheBody), kModifiedTime, &proof->Key);

    //
    // The first block is held and the other two have been missed once, so the
    // threads start with one block to serve and two to write.
    //
    CacheAdmit(proof, 0, sizeof(CacheBody));
    CacheAdmit(proof, 0, kBlock);
    ShimDrainWorkItems();

    proof->Irp = {};
    proof->Irp.MdlAddress = IoAllocateMdl(CacheBuffer, kBlock, FALSE, FALSE, nullptr);
    proof->Filling = 1;

    KmSchedSpawn(CacheUnloadThread, proof);

    if (proof->Reads)
    {
        KmSchedSpawn(CacheReadThread, proof);
        return;
    }

    // Each write finishes after the worker that sent it has returned.
    DiskCacheModelHold(TRUE);

    KmSchedSpawn(CacheFillThread, proof);
    KmSchedSpawn(CacheWorkerThread, proof);
}

void CacheTeardown(void* Parameter)
{
    CacheProof* proof = (CacheProof*)Parameter;

    proof->Written += (DiskCacheModelIrps(IRP_MJ_WRITE) > 1);

    IoFreeMdl(proof->Irp.MdlAddress);
    global.FileSystemDeviceObject = nullptr;
}

TEST_F(TeardownSchedTest, CleaningUpTheDiskCacheWaitsForItsReadsAndWrites)
{
    static CacheProof proof;

    proof = {};

    for (SIZE_T i = 0; i < sizeof(CacheBody); ++i)
    {
        CacheBody[i] = (unsigned char)(i * 7 + (i >> 13));
    }

    proof.Reads = true;
    ASSERT_NO_FATAL_FAILURE(Prove(CacheSetup, CacheTeardown, &proof));

    proof.Reads = false;
    ASSERT_NO_FATAL_FAILURE(Prove(CacheSetup, CacheTeardown, &proof));

    EXPECT_EQ(0, proof.Wrong) << "a read was served something else";
    EXPECT_GT(proof.Served, 0);
    EXPECT_GT(proof.Refused, 0) << "no schedule cleaned up before the read";
    EXPECT_GT(proof.Written, 0) << "no schedule wrote the fetched blocks";
}

//
// The pin. A cache of one slot holds A; two threads serve A from it, and then
// one A and one B, while another fills it with B. Store is the slot's bytes in the cache file, a
// plain variable to both, so race detection reports a fill that overlaps a
// read, and a read that finds B under A's key was given a reused slot.
//
struct PinProof
{
    DISK_CACHE_INDEX Index;
    DISK_CACHE_KEY A;
    DISK_CACHE_KEY B;
    bool ReadsB;
    long Store;

    long Served;
    long Replaced;
    long Kept;
    long Wrong;
};

void PinRead(PinProof* proof, const DISK_CACHE_KEY* Key, long Expected)
{
    ULONG slot;

    if (0 == BlorgDiskCacheIndexPinHeld(&proof->Index, Key, Key->Block, &slot))
    {
        return;
    }

    KmSchedNoteAccess(&proof->Store, 0);
    proof->Wrong += (Expected != proof->Store);

    BlorgDiskCacheIndexUnpin(&proof->Index, &slot, 1, TRUE);
    proof->Served++;
}

void PinReadAThread(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    PinRead(proof, &proof->A, 1);
}

void PinReadBThread(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;

    PinRead(proof, &proof->B, 2);
}

void PinFillThread(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;
    ULONG slot;

    if (DiskCacheReserved != BlorgDiskCacheIndexReserve(&proof->Index, &proof->B, &slot))
    {
        proof->Kept++;
        return;
    }

    KmSchedNoteAccess(&proof->Store, 1);
    proof->Store = 2;

    BlorgDiskCacheIndexCommit(&proof->Index, slot, TRUE);
    proof->Replaced++;
}

void PinSetup(void* Parameter)
{
    PinProof* proof = (PinProof*)Parameter;
    ULONG slot;

    ShimReset();
    BlorgDiskCacheIndexInitialize(&proof->Index, 1);

    proof->A = {};
    proof->A.File[0] = 1;
    proof->B = proof->A;
    proof->B.Block = 1;

    BlorgDiskCacheIndexReserve(&proof->Index, &proof->A, &slot);
    BlorgDiskCacheIndexReserve(&proof->Index, &proof->A, &slot);
    BlorgDiskCacheIndexCommit(&proof->Index, slot, TRUE);
    BlorgDiskCacheIndexReserve(&proof->Index, &proof->B, &slot);
    proof->Store = 1;

    KmSchedSpawn(PinReadAThread, proof);
    KmSchedSpawn(proof->ReadsB ? PinReadBThread : PinReadAThread, proof);
    KmSchedSpawn(PinFillThread, proof);
}

void PinTeardown(void* Parameter)
{
    BlorgDiskCacheIndexCleanup(&((PinProof*)Parameter)->Index);
}

TEST_F(TeardownSchedTest, APinnedBlocksSlotIsNeverReused)
{
    static PinProof proof;

    proof = {};

    ASSERT_NO_FATAL_FAILURE(Prove(PinSetup, PinTeardown, &proof));

    proof.ReadsB = true;
    ASSERT_NO_FATAL_FAILURE(Prove(PinSetup, PinTeardown, &proof));

    EXPECT_EQ(0, proof.Wrong) << "a read was served another block's bytes";
    EXPECT_GT(proof.Served, 0);
    EXPECT_GT(proof.Replaced, 0) << "no schedule reused the slot once it was unpinned";
    EXPECT_GT(proof.Kept, 0) << "no schedule tried to reuse the slot while it was pinned";
}

} // namespace
