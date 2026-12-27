#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
#include "Scheduler.h"
#include "WskModel.h"
}

namespace
{

const long long kSchedReceiveTimeoutMs = 30000;

struct WatchdogProof
{
    PKSOCKET Socket;
    unsigned char Buffer[64];

    volatile long Completions;
    volatile long Issued;

    volatile long TimerFired;
    volatile long DeferredReleased;
};

WatchdogProof* Proof = nullptr;

void CountCompletion(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    (void)Status;
    (void)BytesTransferred;
    (void)Context;

    if (Proof)
    {
        InterlockedIncrement(&Proof->Completions);
    }
}

WSK_MODEL_BEHAVIOUR Behaviour(WSK_MODEL_COMPLETION completion, NTSTATUS status, SIZE_T bytes)
{
    WSK_MODEL_BEHAVIOUR b = {};
    b.Completion = completion;
    b.Status = status;
    b.Bytes = bytes;
    return b;
}

void ExpiryThread(void* Parameter)
{
    WatchdogProof* proof = (WatchdogProof*)Parameter;

    KmAdvanceTime(kSchedReceiveTimeoutMs + 1);

    InterlockedIncrement(&proof->TimerFired);
}

void CompletionThread(void* Parameter)
{
    WatchdogProof* proof = (WatchdogProof*)Parameter;

    WskModelReleaseDeferred();

    InterlockedIncrement(&proof->DeferredReleased);
}

void WatchdogSetup(void* Parameter)
{
    WatchdogProof* proof = (WatchdogProof*)Parameter;

    proof->Completions = 0;
    proof->TimerFired = 0;
    proof->DeferredReleased = 0;
    proof->Socket = nullptr;

    WskModelReset();
    ShimReset();

    if (!NT_SUCCESS(BlorgInitialiseWskClient()))
    {
        return;
    }

    WSK_MODEL_BEHAVIOUR inlineOk = Behaviour(WskModelInline, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&inlineOk);

    SOCKADDR_IN remote = {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(80);

    PKSOCKET socket = nullptr;

    struct Acquire
    {
        static void Routine(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID Context)
        {
            (void)Status;
            (void)Reused;
            *(PKSOCKET*)Context = Socket;
        }
    };

    BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&remote, TRUE, Acquire::Routine, &socket);

    if (!socket)
    {
        return;
    }

    proof->Socket = socket;

    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 4);
    WskModelSetReceiveBehaviour(&deferred);

    if (STATUS_PENDING != BlorgReceiveWskAsync(socket, proof->Buffer, sizeof(proof->Buffer), 0, CountCompletion, nullptr))
    {
        return;
    }

    InterlockedIncrement(&proof->Issued);

    KmSchedSpawn(ExpiryThread, proof);
    KmSchedSpawn(CompletionThread, proof);
}

void WatchdogTeardown(void* Parameter)
{
    WatchdogProof* proof = (WatchdogProof*)Parameter;

    WskModelPumpCancellations();

    if (proof->Socket)
    {
        BlorgCloseWskSocketAsync(proof->Socket);
        proof->Socket = nullptr;
    }

    BlorgCleanupWskClient();
}

class SocketSchedTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();
        WskModelReset();
    }

    void TearDown() override
    {
        Proof = nullptr;
        KmAssertQuiescent("SocketSchedTest teardown");
    }
};

TEST_F(SocketSchedTest, NoInterleavingFreesTheContextTwice)
{
    static WatchdogProof proof;

    proof = {};
    Proof = &proof;

    KmSchedSetAtomicYields(1);

    KM_SCHED_RESULT result =
        KmExploreInterleavings(WatchdogSetup, WatchdogTeardown, &proof, 20000);

    KmSchedSetAtomicYields(0);

    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 20000)
        << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_GT(proof.Issued, 0) << "no schedule ever issued the receive";
    EXPECT_GT(proof.TimerFired, 0) << "the watchdog never expired";
    EXPECT_GT(proof.DeferredReleased, 0) << "the completion never landed";

    printf("[  sched   ] %d interleavings, max depth %d, %ld completions delivered\n",
        result.Schedules, result.MaxDepth, proof.Completions);
}

}
