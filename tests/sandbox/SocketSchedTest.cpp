//
// Exhaustive interleaving proof of the socket watchdog's ownership
// protocol, on the real Socket.c.
//
// The claim, stated in Socket.h:
//
//   A completion routine that cancels its watchdog in time owns the free.
//   Otherwise the timer expired, and the completion routine and the timeout
//   DPC each finish with the context once; the second of them frees it.
//
// This is the most dangerous race in the driver. Both sides can run at
// once, both believe they might be last, and the loser must not touch the
// context again. Get it wrong in one direction and the context leaks; get
// it wrong in the other and it is freed twice, which in the kernel is a
// bugcheck on someone else's memory.
//
// SocketKernelTest already covers this with two hand-picked orderings --
// completion-then-expiry and expiry-then-completion. Those are the two
// interleavings someone thought of. This explores all of them, including
// the ones interleaved partway through each side's own work, which is
// where a two-step protocol like disarm-then-release actually breaks.
//

#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
#include "Scheduler.h"
#include "WskModel.h"

// The handshake stub's control (NoTlsHandshakeStub.c, SandboxSocket.h).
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

//
// The timer side: pushing the virtual clock past the deadline fires the
// timer, which queues the DPC, which cancels the IRP and releases its
// reference.
//
void ExpiryThread(void* Parameter)
{
    WatchdogProof* proof = (WatchdogProof*)Parameter;

    KmAdvanceTime(kSchedReceiveTimeoutMs + 1);

    InterlockedIncrement(&proof->TimerFired);
}

//
// The transport side: the real completion lands, disarms the watchdog and
// releases its own reference.
//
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

    //
    // Acquiring a socket inline keeps the setup out of the schedule: the
    // race under proof is between the watchdog and the completion, and
    // making connection establishment concurrent too would multiply the
    // state space without adding anything to the claim.
    //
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

    //
    // Anything the transport still had queued behind the cancel. If the
    // cancel produced a second delivery this is where it appears.
    //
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

//
// Every interleaving of the expiring watchdog and the landing completion.
// In each, exactly one completion must reach the caller (counted by the
// teardown) and the context must be freed exactly once, by whichever side
// is last to use it. ASan and the model's object accounting fail the run at
// a second free, a use after the free, or a leak.
//
TEST_F(SocketSchedTest, NoInterleavingFreesTheContextTwice)
{
    static WatchdogProof proof;

    proof = {};
    Proof = &proof;

    //
    // Required here: this protocol has no locks. Its entire arbitration is
    // the two sides racing one InterlockedDecrement, so without a
    // scheduling point at the atomic the explorer finds exactly the two
    // whole-thread orderings SocketKernelTest already covers by hand.
    //
    KmSchedSetAtomicYields(1);

    KM_SCHED_RESULT result =
        KmExploreInterleavings(WatchdogSetup, WatchdogTeardown, &proof, 20000);

    KmSchedSetAtomicYields(0);

    //
    // ASSERT, not EXPECT: a deadlocked schedule abandons its replay, so any
    // assertion after this one would run against corrupted state.
    //
    ASSERT_EQ(0, result.Deadlocks) << "a schedule deadlocked;";

    EXPECT_EQ(0, result.Truncated)
        << "a schedule hit the depth cap, so the space was not fully explored";

    EXPECT_LT(result.Schedules, 20000)
        << "hit the schedule cap -- sampled, not exhausted";

    EXPECT_EQ(0, proof.WrongCompletions)
        << "a schedule gave the caller no completion, or more than one";

    //
    // Coverage. If the receive never went pending, or one of the two racing
    // sides never ran, the schedules were trivial and prove nothing.
    //
    EXPECT_GT(proof.Issued, 0) << "no schedule ever issued the receive";
    EXPECT_GT(proof.TimerFired, 0) << "the watchdog never expired";
    EXPECT_GT(proof.DeferredReleased, 0) << "the completion never landed";

    printf("[  sched   ] %d interleavings, max depth %d\n",
        result.Schedules, result.MaxDepth);
}

//
// The end of an operation against unload, which waits for the callback, as
// the HTTP client's drain does, and then tears the client down. The watchdog
// may be expiring meanwhile and the completion routine is still on its way
// out, and neither may have a context left when the lookaside goes; the model
// reports one that does.
//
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

    InterlockedIncrement(&((EndProof*)Context)->Ended);
}

void EndAcquire(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID Context)
{
    (void)Status;
    (void)Reused;

    ((EndProof*)Context)->Socket = Socket;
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

//
// The pool's fill against unload. Whatever the order, once the drain returns
// no connect is outstanding, no work item is queued, and nothing of the fill
// runs again; and the client's cleanup then closes every socket the fill put
// in the pool.
//
// Connects complete at DISPATCH_LEVEL, and then the step ends on a worker, or
// at PASSIVE_LEVEL, and then it ends where it completed. The second is where
// one thread ends a step while another is still in the loop that issued it,
// so there two threads answer connects.
//
// Unload polls, so it is spawned last (KmSchedDelay).
//
struct PrewarmProof
{
    //
    // What a thread that serves the fill waits on. The explorer takes a
    // wait's context for a lock, so sharing one would make the threads
    // depend on each other.
    //
    struct Server
    {
        PrewarmProof* Proof;
        ULONG Connect; // Answers this one of the fill's connects, or a later one
    } Servers[2];

    ULONG Steps;
    BOOLEAN CompleteAtPassive;

    DEVICE_OBJECT Device;
    Gone Driver;
    long Stopped;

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
    return PrewarmStopped(Parameter) ||
        (WskModelDeferredCount() > 0 && WskModelConnects() >= ((const PrewarmProof::Server*)Parameter)->Connect);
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
        WskModelReleaseDeferred();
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

    proof->Outstanding += WskModelDeferredCount() + (long)ShimPendingWorkItems();

    KmSchedNoteFootprint(&proof->Stopped, sizeof(long), 1);
    proof->Stopped = 1;
}

void PrewarmSetup(void* Parameter)
{
    PrewarmProof* proof = (PrewarmProof*)Parameter;

    WskModelReset();
    ShimReset();
    SandboxResetHandshakes();

    proof->Driver.Marked = 0;
    proof->Stopped = 0;
    proof->Servers[0] = { proof, 1 };
    proof->Servers[1] = { proof, 2 };
    global.FileSystemDeviceObject = &proof->Device;

    BlorgInitialiseWskClient();

    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&deferred);
    WskModelSetCompletionIrql(proof->CompleteAtPassive ? PASSIVE_LEVEL : DISPATCH_LEVEL);

    SOCKADDR_IN remote = {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(80);

    BlorgPrewarmSocketPool((PSOCKADDR)&remote, proof->Steps);

    KmSchedSpawn(PrewarmTransportThread, &proof->Servers[0]);
    KmSchedSpawn(proof->CompleteAtPassive ? PrewarmTransportThread : PrewarmWorkerThread, &proof->Servers[1]);
    KmSchedSpawn(PrewarmUnloadThread, proof);
}

void PrewarmTeardown(void* Parameter)
{
    PrewarmProof* proof = (PrewarmProof*)Parameter;
    const ULONG connects = WskModelConnects();

    proof->Fewest = (connects < proof->Fewest) ? connects : proof->Fewest;
    proof->Most = (connects > proof->Most) ? connects : proof->Most;

    BlorgCleanupWskClient();
    proof->LeftOpen += KmObjectsLive(KmObjectSocket);
    global.FileSystemDeviceObject = nullptr;
}

void ProvePrewarm(BOOLEAN Tls, BOOLEAN CompleteAtPassive, ULONG Steps)
{
    static PrewarmProof proof;

    proof = {};
    proof.Fewest = MAXULONG;
    proof.CompleteAtPassive = CompleteAtPassive;
    proof.Steps = Steps;
    global.TlsEnabled = Tls;

    Prove(PrewarmSetup, PrewarmTeardown, &proof, Steps > 1);
    global.TlsEnabled = FALSE;

    EXPECT_EQ(0, proof.Driver.UsedAfter) << "a step ran after the drain returned";
    EXPECT_EQ(0, proof.Outstanding) << "the drain returned with a step in flight";
    EXPECT_EQ(0, proof.LeftOpen) << "a socket went into the pool after it was emptied";
    EXPECT_EQ(1u, proof.Fewest) << "no schedule stopped the fill after its first step";
    EXPECT_EQ(Steps, proof.Most) << "no schedule let the fill finish, or one overran its count";
}

TEST_F(SocketSchedTest, UnloadWaitsForAPrewarmStepThatEndsOnAWorker)
{
    ProvePrewarm(FALSE, FALSE, 1);
}

TEST_F(SocketSchedTest, UnloadWaitsForAPrewarmHandshake)
{
    ProvePrewarm(TRUE, FALSE, 1);
}

TEST_F(SocketSchedTest, UnloadWaitsForThePrewarmLoopAsWellAsItsStep)
{
    ProvePrewarm(FALSE, TRUE, 2);
}

} // namespace
