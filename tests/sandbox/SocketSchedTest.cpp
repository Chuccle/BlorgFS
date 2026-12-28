#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
#include "Scheduler.h"
#include "WskModel.h"

VOID SandboxResetHandshakes(VOID);
}

#include "SchedProof.h"

namespace
{

const long long kSchedReceiveTimeoutMs = 30000;

struct WatchdogProof
{
    PKSOCKET Socket;
    unsigned char Buffer[64];

    volatile long Completions;
    volatile long Issued;
    long WrongCompletions;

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

void NothingToClaim(void* Parameter)
{
    (void)Parameter;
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
    BlorgStartWskReceiveDeadline(socket);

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

    if (1 != proof->Completions)
    {
        proof->WrongCompletions++;
    }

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

    EXPECT_EQ(0, proof.WrongCompletions)
        << "a schedule gave the caller no completion, or more than one";

    EXPECT_GT(proof.Issued, 0) << "no schedule ever issued the receive";
    EXPECT_GT(proof.TimerFired, 0) << "the watchdog never expired";
    EXPECT_GT(proof.DeferredReleased, 0) << "the completion never landed";

    printf("[  sched   ] %d interleavings, max depth %d\n",
        result.Schedules, result.MaxDepth);
}

struct EndProof
{
    BOOLEAN Connect;

    PKSOCKET Socket;
    unsigned char Buffer[64];
    LONG Ended;

    long Fired;
    long Disarmed;
};

void EndTransfer(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    (void)Status;
    (void)BytesTransferred;

    KmSchedNoteHandoff(Context);
    InterlockedIncrement(&((EndProof*)Context)->Ended);
}

void EndAcquire(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID Context)
{
    (void)Status;
    (void)Reused;

    ((EndProof*)Context)->Socket = Socket;
    KmSchedNoteHandoff(Context);
    InterlockedIncrement(&((EndProof*)Context)->Ended);
}

int OperationEnded(void* Parameter)
{
    const EndProof* proof = (const EndProof*)Parameter;

    KmSchedNoteFootprint(&proof->Ended, sizeof(LONG), 0);

    return 0 != proof->Ended;
}

void EndExpiryThread(void* Parameter)
{
    EndProof* proof = (EndProof*)Parameter;

    if (KmAdvanceTime(kSchedReceiveTimeoutMs + 1) > 0)
    {
        proof->Fired++;
    }
    else
    {
        proof->Disarmed++;
    }
}

void EndCompletionThread(void* Parameter)
{
    (void)Parameter;

    WskModelReleaseDeferred();
}

void EndUnloadThread(void* Parameter)
{
    EndProof* proof = (EndProof*)Parameter;

    KmSchedWaitUntilClaim(OperationEnded, proof, NothingToClaim, nullptr, "the operation to end");
    KmSchedNoteReceipt(proof);

    BlorgCloseWskSocketAsync(proof->Socket);
    BlorgCleanupWskClient();
}

void EndSetup(void* Parameter)
{
    EndProof* proof = (EndProof*)Parameter;

    WskModelReset();
    ShimReset();

    proof->Socket = nullptr;
    proof->Ended = 0;

    BlorgInitialiseWskClient();

    WSK_MODEL_BEHAVIOUR connect = Behaviour(proof->Connect ? WskModelDeferred : WskModelInline, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&connect);

    SOCKADDR_IN remote = {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(80);

    BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&remote, TRUE, EndAcquire, proof);

    if (!proof->Connect)
    {
        proof->Ended = 0;

        WSK_MODEL_BEHAVIOUR receive = Behaviour(WskModelDeferred, STATUS_SUCCESS, 4);
        WskModelSetReceiveBehaviour(&receive);

        BlorgStartWskReceiveDeadline(proof->Socket);
        BlorgReceiveWskAsync(proof->Socket, proof->Buffer, sizeof(proof->Buffer), 0, EndTransfer, proof);
    }

    KmSchedSpawn(EndExpiryThread, proof);
    KmSchedSpawn(EndCompletionThread, proof);
    KmSchedSpawn(EndUnloadThread, proof);
}

void EndTeardown(void* Parameter)
{
    (void)Parameter;
}

void ProveEnd(BOOLEAN Connect)
{
    static EndProof proof;

    proof = {};
    proof.Connect = Connect;

    Prove(EndSetup, EndTeardown, &proof);

    EXPECT_GT(proof.Fired, 0) << "the watchdog never expired";
    EXPECT_GT(proof.Disarmed, 0) << "the completion never disarmed the watchdog";
}

TEST_F(SocketSchedTest, UnloadWaitsForTheWatchdogAndCompletionOfAReceive)
{
    ProveEnd(FALSE);
}

TEST_F(SocketSchedTest, UnloadWaitsForTheWatchdogAndCompletionOfAConnect)
{
    ProveEnd(TRUE);
}

struct PrewarmProof
{
    struct Server
    {
        PrewarmProof* Proof;
        ULONG Connect;
    } Servers[2];

    ULONG Steps;
    BOOLEAN CompleteAtPassive;
    BOOLEAN Unload;

    DEVICE_OBJECT Device;
    Gone Driver;
    long Stopped;
    ULONG Answered;

    long Outstanding;
    long LeftOpen;
    ULONG Fewest;
    ULONG Most;
};

int PrewarmStopped(void* Parameter)
{
    const PrewarmProof* proof = ((const PrewarmProof::Server*)Parameter)->Proof;

    KmSchedNoteFootprint(&proof->Stopped, sizeof(long), 0);

    return 0 != proof->Stopped;
}

int ConnectToAnswer(void* Parameter)
{
    const PrewarmProof::Server* server = (const PrewarmProof::Server*)Parameter;

    KmSchedNoteFootprint(&server->Proof->Answered, sizeof(ULONG), 0);

    return PrewarmStopped(Parameter) || server->Proof->Answered == server->Proof->Steps ||
        (WskModelDeferredCount() > 0 && WskModelConnects() >= server->Connect);
}

int WorkToRun(void* Parameter)
{
    return PrewarmStopped(Parameter) || ShimPendingWorkItems() > 0;
}

void PrewarmTransportThread(void* Parameter)
{
    PrewarmProof::Server* server = (PrewarmProof::Server*)Parameter;

    KmSchedWaitUntilClaim(ConnectToAnswer, server, NothingToClaim, nullptr, "a connect to answer");

    if (WskModelDeferredCount() > 0)
    {
        server->Proof->Driver.Use();
        const int answered = WskModelReleaseDeferred();

        KmSchedNoteFootprint(&server->Proof->Answered, sizeof(ULONG), 1);
        server->Proof->Answered += answered;
    }
}

void PrewarmWorkerThread(void* Parameter)
{
    PrewarmProof::Server* server = (PrewarmProof::Server*)Parameter;

    KmSchedWaitUntilClaim(WorkToRun, server, NothingToClaim, nullptr, "a work item to run");

    if (ShimPendingWorkItems() > 0)
    {
        server->Proof->Driver.Use();
        ShimDrainWorkItems();
    }
}

void PrewarmUnloadThread(void* Parameter)
{
    PrewarmProof* proof = (PrewarmProof*)Parameter;

    BlorgDrainWskSocketPrewarm();
    proof->Driver.Mark();
    BlorgCleanupWskClient();

    proof->Outstanding += WskModelDeferredCount() + (long)ShimPendingWorkItems();

    KmSchedNoteFootprint(&proof->Stopped, sizeof(long), 1);
    proof->Stopped = 1;
}

void PrewarmFillThread(void* Parameter)
{
    SOCKADDR_IN remote = {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(80);

    BlorgPrewarmSocketPool((PSOCKADDR)&remote, ((const PrewarmProof*)Parameter)->Steps);
}

void PrewarmSetup(void* Parameter)
{
    PrewarmProof* proof = (PrewarmProof*)Parameter;

    WskModelReset();
    ShimReset();
    SandboxResetHandshakes();

    proof->Driver.Marked = 0;
    proof->Stopped = 0;
    proof->Answered = 0;
    proof->Servers[0] = { proof, 1 };
    proof->Servers[1] = { proof, 2 };
    global.FileSystemDeviceObject = &proof->Device;

    BlorgInitialiseWskClient();

    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&deferred);
    WskModelSetCompletionIrql(proof->CompleteAtPassive ? PASSIVE_LEVEL : DISPATCH_LEVEL);

    if (proof->Unload)
    {
        PrewarmFillThread(proof);
    }
    else
    {
        KmSchedSpawn(PrewarmFillThread, proof);
    }

    KmSchedSpawn(PrewarmTransportThread, &proof->Servers[0]);
    KmSchedSpawn(proof->CompleteAtPassive ? PrewarmTransportThread : PrewarmWorkerThread, &proof->Servers[1]);

    if (proof->Unload)
    {
        KmSchedSpawn(PrewarmUnloadThread, proof);
    }
}

void PrewarmTeardown(void* Parameter)
{
    PrewarmProof* proof = (PrewarmProof*)Parameter;
    const ULONG connects = WskModelConnects();

    proof->Fewest = (connects < proof->Fewest) ? connects : proof->Fewest;
    proof->Most = (connects > proof->Most) ? connects : proof->Most;

    if (!proof->Unload)
    {
        BlorgCleanupWskClient();
    }

    proof->LeftOpen += KmObjectsLive(KmObjectSocket);
    global.FileSystemDeviceObject = nullptr;
}

void ProvePrewarm(BOOLEAN Tls, BOOLEAN CompleteAtPassive, ULONG Steps, BOOLEAN Unload)
{
    static PrewarmProof proof;

    proof = {};
    proof.Fewest = MAXULONG;
    proof.CompleteAtPassive = CompleteAtPassive;
    proof.Steps = Steps;
    proof.Unload = Unload;
    global.TlsEnabled = Tls;

    Prove(PrewarmSetup, PrewarmTeardown, &proof);
    global.TlsEnabled = FALSE;

    EXPECT_EQ(0, proof.Driver.UsedAfter) << "a step ran after the drain returned";
    EXPECT_EQ(0, proof.Outstanding) << "the drain returned with a step in flight";
    EXPECT_EQ(0, proof.LeftOpen) << "a socket went into the pool after it was emptied";
    EXPECT_EQ(Unload ? 1u : Steps, proof.Fewest)
        << (Unload ? "no schedule stopped the fill after its first step" : "a schedule stalled the fill");
    EXPECT_EQ(Steps, proof.Most) << "no schedule let the fill finish, or one overran its count";
}

TEST_F(SocketSchedTest, UnloadWaitsForAPrewarmStepThatEndsOnAWorker)
{
    ProvePrewarm(FALSE, FALSE, 1, TRUE);
}

TEST_F(SocketSchedTest, UnloadWaitsForAPrewarmHandshake)
{
    ProvePrewarm(TRUE, FALSE, 1, TRUE);
}

TEST_F(SocketSchedTest, UnloadWaitsForThePrewarmLoopAsWellAsItsStep)
{
    ProvePrewarm(FALSE, TRUE, 2, TRUE);
}

TEST_F(SocketSchedTest, AStepThatEndsUnderThePrewarmLoopDoesNotStallTheFill)
{
    ProvePrewarm(FALSE, TRUE, 2, FALSE);
}

struct PoolProof
{
    struct User
    {
        PKSOCKET Socket;
        BOOLEAN Reused;
    } Users[2];

    long Fresh;
    long Shared;
    long LeftOpen;
};

const SOCKADDR_IN PoolRemote = { AF_INET, 80 };

VOID PoolAcquired(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID Context)
{
    PoolProof::User* user = (PoolProof::User*)Context;

    user->Socket = NT_SUCCESS(Status) ? Socket : nullptr;
    user->Reused = Reused;
}

void PoolUserThread(void* Parameter)
{
    PoolProof::User* user = (PoolProof::User*)Parameter;

    BlorgReleaseReusableWskSocket(user->Socket);
    user->Socket = nullptr;
    BlorgAcquireReusableWskSocketAsync((const SOCKADDR*)&PoolRemote, FALSE, PoolAcquired, user);
}

void PoolSetup(void* Parameter)
{
    PoolProof* proof = (PoolProof*)Parameter;

    WskModelReset();
    ShimReset();
    BlorgInitialiseWskClient();

    WSK_MODEL_BEHAVIOUR connected = Behaviour(WskModelInline, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&connected);

    for (PoolProof::User& user : proof->Users)
    {
        BlorgAcquireReusableWskSocketAsync((const SOCKADDR*)&PoolRemote, TRUE, PoolAcquired, &user);
    }

    for (PoolProof::User& user : proof->Users)
    {
        KmSchedSpawn(PoolUserThread, &user);
    }
}

void PoolTeardown(void* Parameter)
{
    PoolProof* proof = (PoolProof*)Parameter;

    proof->Fresh += !proof->Users[0].Reused || !proof->Users[1].Reused || 2 != WskModelConnects();
    proof->Shared += !proof->Users[0].Socket || proof->Users[0].Socket == proof->Users[1].Socket;

    for (PoolProof::User& user : proof->Users)
    {
        BlorgReleaseReusableWskSocket(user.Socket);
    }

    BlorgCleanupWskClient();
    proof->LeftOpen += KmObjectsLive(KmObjectSocket);
}

TEST_F(SocketSchedTest, NoInterleavingHandsAPooledSocketToTwoRequests)
{
    static PoolProof proof;

    proof = {};

    Prove(PoolSetup, PoolTeardown, &proof);

    EXPECT_EQ(0, proof.Fresh) << "a request connected with a socket in the pool";
    EXPECT_EQ(0, proof.Shared) << "one socket went to both requests";
    EXPECT_EQ(0, proof.LeftOpen) << "the pool lost a socket";
}

}
