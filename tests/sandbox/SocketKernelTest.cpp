#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
#include "..\..\src\TlsRecord.h"
#include "Scheduler.h"

VOID SandboxFailNextHandshakesWith(ULONG Count, NTSTATUS Status);
VOID SandboxResetHandshakes(VOID);
ULONG SandboxHandshakesStarted(VOID);
ULONG SandboxHandshakesAbovePassive(VOID);

}

#include "StatisticsEnvironment.h"

namespace
{

struct CompletionRecord
{
    int Calls = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    SIZE_T Bytes = 0;
};

CompletionRecord LastCompletion;

void RecordCompletion(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID Context)
{
    (void)Context;

    LastCompletion.Calls++;
    LastCompletion.Status = Status;
    LastCompletion.Bytes = (SIZE_T)BytesTransferred;
}

struct AcquireRecord
{
    int Calls = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    PKSOCKET Socket = nullptr;
    BOOLEAN Reused = FALSE;
};

AcquireRecord LastAcquire;

void RecordAcquire(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID Context)
{
    (void)Context;

    LastAcquire.Calls++;
    LastAcquire.Status = Status;
    LastAcquire.Socket = Socket;
    LastAcquire.Reused = Reused;
}

WSK_MODEL_BEHAVIOUR Behaviour(WSK_MODEL_COMPLETION completion,
                              NTSTATUS status = STATUS_SUCCESS,
                              SIZE_T bytes = 0,
                              const unsigned char* payload = nullptr,
                              SIZE_T payloadLength = 0)
{
    WSK_MODEL_BEHAVIOUR behaviour = {};
    behaviour.Completion = completion;
    behaviour.Status = status;
    behaviour.Bytes = bytes;
    behaviour.Payload = payload;
    behaviour.PayloadLength = payloadLength;
    return behaviour;
}

class SocketKernelTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();
        WskModelReset();

        LastCompletion = {};
        LastAcquire = {};

        global.TlsEnabled = FALSE;
        SandboxResetHandshakes();

        ASSERT_EQ(STATUS_SUCCESS, BlorgInitialiseWskClient());
    }

    void TearDown() override
    {
        BlorgCleanupWskClient();

        global.TlsEnabled = FALSE;

        KmAssertQuiescent("SocketKernelTest teardown");
    }

    PKSOCKET AcquireSocket()
    {
        SOCKADDR_IN address = {};
        address.sin_family = AF_INET;
        address.sin_port = htons(80);

        LastAcquire = {};

        NTSTATUS status = BlorgAcquireReusableWskSocketAsync(
            (PSOCKADDR)&address, TRUE, RecordAcquire, nullptr);

        EXPECT_EQ(STATUS_PENDING, status);
        EXPECT_EQ(1, LastAcquire.Calls);
        EXPECT_TRUE(NT_SUCCESS(LastAcquire.Status));

        if (LastAcquire.Socket)
        {
            BlorgStartWskReceiveDeadline(LastAcquire.Socket);
        }

        return LastAcquire.Socket;
    }
};

TEST_F(SocketKernelTest, TheServersAddressIsKeptOutOfPagedMemory)
{
    const long live = KmObjectsLive(KmObjectPool);
    UNICODE_STRING host = RTL_CONSTANT_STRING(L"server");
    UNICODE_STRING port = RTL_CONSTANT_STRING(L"8080");
    ADDRINFOEXW hints = {};
    SOCKADDR_STORAGE address = {};

    ASSERT_EQ(STATUS_SUCCESS, BlorgResolveWskAddress(&host, &port, &hints, &address));

    EXPECT_EQ(AF_INET, address.ss_family);
    EXPECT_EQ(htons(8080), ((SOCKADDR_IN*)&address)->sin_port);
    EXPECT_EQ(live, KmObjectsLive(KmObjectPool)) << "the answer WSK allocated was left behind";
}

TEST_F(SocketKernelTest, TouchingPagedMemoryAtDispatchLevelIsReported)
{
    char* paged = (char*)ExAllocatePoolZero(PagedPool, 8, 'GPST');
    char* resident = (char*)ExAllocatePoolZero(NonPagedPoolNx, 8, 'GPST');
    ASSERT_TRUE(paged && resident);

    ShimRequireResident(paged, 8);

    KmSetIrql(DISPATCH_LEVEL);
    ShimRequireResident(resident, 8);
    ShimRequireResident(paged + 8, 1);

    KmExpectViolation(KmViolationIrql);
    ShimRequireResident(paged + 7, 1);
    KmSetIrql(PASSIVE_LEVEL);

    EXPECT_EQ(KmViolationIrql, KmTakeViolation());

    ExFreePool(resident);
    ExFreePool(paged);
}

TEST_F(SocketKernelTest, ReceiveThatNeverCompletesTimesOut)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    WSK_MODEL_BEHAVIOUR never = Behaviour(WskModelNever);
    WskModelSetReceiveBehaviour(&never);

    unsigned char buffer[64] = {};

    NTSTATUS status = BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr);

    ASSERT_EQ(STATUS_PENDING, status);
    EXPECT_EQ(0, LastCompletion.Calls) << "an operation that never completed must not have called back";

    KmAdvanceTime(SOCKET_RECEIVE_TIMEOUT_MS - 1);
    WskModelPumpCancellations();

    EXPECT_EQ(0, LastCompletion.Calls) << "watchdog fired early";

    int fired = KmAdvanceTime(2);
    EXPECT_EQ(1, fired) << "the receive watchdog did not fire";

    WskModelPumpCancellations();

    EXPECT_EQ(1, LastCompletion.Calls);
    EXPECT_EQ(STATUS_IO_TIMEOUT, LastCompletion.Status)
        << "a timed-out operation must surface as IO_TIMEOUT, not the "
           "STATUS_CANCELLED the IRP actually completed with";
    EXPECT_EQ(1u, WskModelCancelled());

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, BytesThatDripInDoNotMoveTheReceiveDeadline)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    static const unsigned char byte[] = "a";
    WSK_MODEL_BEHAVIOUR drip = Behaviour(WskModelInline, STATUS_SUCCESS, 1, byte, 1);
    WskModelSetReceiveBehaviour(&drip);

    unsigned char buffer[64] = {};

    for (int i = 0; i < 2; ++i)
    {
        ASSERT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));
        KmAdvanceTime(10000);
    }

    WSK_MODEL_BEHAVIOUR never = Behaviour(WskModelNever);
    WskModelSetReceiveBehaviour(&never);
    LastCompletion = {};

    ASSERT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));
    KmAdvanceTime(SOCKET_RECEIVE_TIMEOUT_MS - 20000 - 1);
    WskModelPumpCancellations();
    EXPECT_EQ(0, LastCompletion.Calls);

    KmAdvanceTime(2);
    WskModelPumpCancellations();
    EXPECT_EQ(1, LastCompletion.Calls);
    EXPECT_EQ(STATUS_IO_TIMEOUT, LastCompletion.Status);

    WskModelSetReceiveBehaviour(&drip);
    EXPECT_EQ(STATUS_IO_TIMEOUT, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr))
        << "the deadline has passed, whatever the server still sends";

    BlorgStartWskReceiveDeadline(socket);
    EXPECT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, SendUsesItsOwnTimeout)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    WSK_MODEL_BEHAVIOUR never = Behaviour(WskModelNever);
    WskModelSetSendBehaviour(&never);

    unsigned char buffer[16] = {};

    ASSERT_EQ(STATUS_PENDING, BlorgSendWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));

    KmAdvanceTime(SOCKET_SEND_TIMEOUT_MS - 1);
    WskModelPumpCancellations();
    EXPECT_EQ(0, LastCompletion.Calls);

    KmAdvanceTime(2);
    WskModelPumpCancellations();

    EXPECT_EQ(1, LastCompletion.Calls);
    EXPECT_EQ(STATUS_IO_TIMEOUT, LastCompletion.Status);

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, NormalCompletionDisarmsTheWatchdog)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    static const unsigned char payload[] = "hello";

    WSK_MODEL_BEHAVIOUR inlineOk =
        Behaviour(WskModelInline, STATUS_SUCCESS, sizeof(payload) - 1, payload, sizeof(payload) - 1);
    WskModelSetReceiveBehaviour(&inlineOk);

    unsigned char buffer[64] = {};

    ASSERT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));

    EXPECT_EQ(1, LastCompletion.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastCompletion.Status);
    EXPECT_EQ(sizeof(payload) - 1, LastCompletion.Bytes);
    EXPECT_STREQ("hello", (const char*)buffer);

    int fired = KmAdvanceTime(SOCKET_RECEIVE_TIMEOUT_MS * 4);
    EXPECT_EQ(0, fired) << "a completed operation left its watchdog armed";
    EXPECT_EQ(1, LastCompletion.Calls) << "completion delivered twice";

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, CompletionRacingAnExpiredTimerFreesTheContextOnce)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 4);
    WskModelSetReceiveBehaviour(&deferred);

    unsigned char buffer[64] = {};

    ASSERT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));

    EXPECT_EQ(1, KmAdvanceTime(SOCKET_RECEIVE_TIMEOUT_MS + 1));

    WskModelReleaseDeferred();

    EXPECT_EQ(1, LastCompletion.Calls) << "exactly one completion must reach the caller";

    WskModelPumpCancellations();

    EXPECT_EQ(1, LastCompletion.Calls) << "the cancel produced a second completion";

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, CompletionBeforeExpiryOwnsTheFree)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 4);
    WskModelSetReceiveBehaviour(&deferred);

    unsigned char buffer[64] = {};

    ASSERT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));

    KmAdvanceTime(SOCKET_RECEIVE_TIMEOUT_MS / 2);

    WskModelReleaseDeferred();

    EXPECT_EQ(1, LastCompletion.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastCompletion.Status);

    EXPECT_EQ(0, KmAdvanceTime(SOCKET_RECEIVE_TIMEOUT_MS * 2)) << "timer was not disarmed by the completion";

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, ConcurrentWatchdogsAreIndependent)
{
    const int kOperations = 8;

    PKSOCKET sockets[kOperations] = {};
    unsigned char buffers[kOperations][32] = {};

    WSK_MODEL_BEHAVIOUR never = Behaviour(WskModelNever);
    WskModelSetReceiveBehaviour(&never);

    for (int i = 0; i < kOperations; ++i)
    {
        sockets[i] = AcquireSocket();
        ASSERT_NE(nullptr, sockets[i]);

        ASSERT_EQ(STATUS_PENDING,
            BlorgReceiveWskAsync(sockets[i], buffers[i], sizeof(buffers[i]), 0, RecordCompletion, nullptr));
    }

    EXPECT_EQ(0, LastCompletion.Calls);

    EXPECT_EQ(kOperations, KmAdvanceTime(SOCKET_RECEIVE_TIMEOUT_MS + 1))
        << "every outstanding operation should have its own armed watchdog";

    WskModelPumpCancellations();

    EXPECT_EQ(kOperations, LastCompletion.Calls);
    EXPECT_EQ(STATUS_IO_TIMEOUT, LastCompletion.Status);

    for (int i = 0; i < kOperations; ++i)
    {
        BlorgCloseWskSocketAsync(sockets[i]);
    }
}

TEST_F(SocketKernelTest, InlineCompletionsNestWithoutCorruption)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    static const unsigned char payload[] = "xyz";

    WSK_MODEL_BEHAVIOUR inlineOk =
        Behaviour(WskModelInline, STATUS_SUCCESS, sizeof(payload) - 1, payload, sizeof(payload) - 1);
    WskModelSetReceiveBehaviour(&inlineOk);

    unsigned char buffer[16] = {};

    const int kDepth = 64;

    for (int i = 0; i < kDepth; ++i)
    {
        ASSERT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, RecordCompletion, nullptr));
    }

    EXPECT_EQ(kDepth, LastCompletion.Calls);
    EXPECT_EQ(kDepth, (int)WskModelReceives());

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, CompletionsRunAtDispatchLevel)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    static unsigned char observedIrql = 0xFF;

    struct Local
    {
        static void Completion(NTSTATUS Status, ULONG_PTR Bytes, PVOID Context)
        {
            (void)Status;
            (void)Bytes;
            (void)Context;
            observedIrql = KmGetIrql();
        }
    };

    WSK_MODEL_BEHAVIOUR inlineOk = Behaviour(WskModelInline, STATUS_SUCCESS, 0);
    WskModelSetReceiveBehaviour(&inlineOk);

    unsigned char buffer[8] = {};

    ASSERT_EQ(STATUS_PENDING, BlorgReceiveWskAsync(socket, buffer, sizeof(buffer), 0, Local::Completion, nullptr));

    EXPECT_EQ(DISPATCH_LEVEL, observedIrql);
    EXPECT_EQ(PASSIVE_LEVEL, KmGetIrql()) << "IRQL was not restored after the completion";

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, LocalBindFamilyFollowsTheRemoteAddress)
{
    SOCKADDR_IN6 v6 = {};
    v6.sin6_family = AF_INET6;
    v6.sin6_port = htons(80);

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&v6, TRUE, RecordAcquire, nullptr));

    EXPECT_EQ(AF_INET6, WskModelLastRemoteFamily());
    EXPECT_EQ(AF_INET6, WskModelLastLocalFamily())
        << "an IPv6 remote was connected from an address of a different family";

    BlorgCloseWskSocketAsync(LastAcquire.Socket);

    SOCKADDR_IN v4 = {};
    v4.sin_family = AF_INET;
    v4.sin_port = htons(80);

    LastAcquire = {};

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&v4, TRUE, RecordAcquire, nullptr));

    EXPECT_EQ(AF_INET, WskModelLastRemoteFamily());
    EXPECT_EQ(AF_INET, WskModelLastLocalFamily());

    BlorgCloseWskSocketAsync(LastAcquire.Socket);
}

TEST_F(SocketKernelTest, ReleasedSocketIsHandedBackAsReused)
{
    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, FALSE, RecordAcquire, nullptr));

    PKSOCKET first = LastAcquire.Socket;
    ASSERT_NE(nullptr, first);
    EXPECT_FALSE(LastAcquire.Reused) << "the first acquire cannot be a reuse";

    BlorgReleaseReusableWskSocket(first);

    LastAcquire = {};

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, FALSE, RecordAcquire, nullptr));

    EXPECT_EQ(first, LastAcquire.Socket) << "the pooled connection was not reused";
    EXPECT_TRUE(LastAcquire.Reused);
    EXPECT_EQ(1u, WskModelConnects()) << "a reuse must not open a second connection";

    BlorgCloseWskSocketAsync(LastAcquire.Socket);
}

TEST_F(SocketKernelTest, AtDispatchLevelOnlyAPooledSocketIsHandedOver)
{
    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    PKSOCKET pooled = AcquireSocket();
    BlorgReleaseReusableWskSocket(pooled);
    LastAcquire = {};

    KIRQL oldIrql;
    KeRaiseIrql(DISPATCH_LEVEL, &oldIrql);

    EXPECT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, FALSE, RecordAcquire, nullptr));
    EXPECT_EQ(pooled, LastAcquire.Socket);

    EXPECT_EQ(STATUS_RETRY,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, FALSE, RecordAcquire, nullptr));

    KeLowerIrql(oldIrql);

    EXPECT_EQ(1, LastAcquire.Calls) << "a refused acquire must not call back";
    EXPECT_EQ(1u, WskModelConnects());

    BlorgCloseWskSocketAsync(pooled);
}

TEST_F(SocketKernelTest, ForceFreshBypassesThePool)
{
    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, FALSE, RecordAcquire, nullptr));

    PKSOCKET pooled = LastAcquire.Socket;
    BlorgReleaseReusableWskSocket(pooled);

    LastAcquire = {};

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, TRUE, RecordAcquire, nullptr));

    EXPECT_NE(pooled, LastAcquire.Socket);
    EXPECT_FALSE(LastAcquire.Reused);
    EXPECT_EQ(2u, WskModelConnects());

    BlorgCloseWskSocketAsync(LastAcquire.Socket);
}

TEST_F(SocketKernelTest, CleanupDrainsThePool)
{
    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    for (int i = 0; i < 4; ++i)
    {
        LastAcquire = {};
        ASSERT_EQ(STATUS_PENDING,
            BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, TRUE, RecordAcquire, nullptr));
        BlorgReleaseReusableWskSocket(LastAcquire.Socket);
    }

    EXPECT_GT(KmObjectsLive(KmObjectSocket), 0);

    BlorgCleanupWskClient();
    ASSERT_EQ(STATUS_SUCCESS, BlorgInitialiseWskClient());

    EXPECT_EQ(0, KmObjectsLive(KmObjectSocket)) << "the pool did not drain";
}

TEST_F(SocketKernelTest, FailedConnectReportsAndLeaksNothing)
{
    WSK_MODEL_BEHAVIOUR failing = Behaviour(WskModelInline, STATUS_CONNECTION_REFUSED);
    WskModelSetConnectBehaviour(&failing);

    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, TRUE, RecordAcquire, nullptr));

    EXPECT_EQ(1, LastAcquire.Calls);
    EXPECT_FALSE(NT_SUCCESS(LastAcquire.Status));
    EXPECT_EQ(nullptr, LastAcquire.Socket) << "a failed connect must not hand back a socket";
}

TEST_F(SocketKernelTest, AllocationFailuresAreClean)
{
    for (LONG failAt = 0; failAt < 6; ++failAt)
    {
        SCOPED_TRACE(::testing::Message() << "failing allocation #" << failAt);

        ShimPoolFailAt(failAt);

        SOCKADDR_IN address = {};
        address.sin_family = AF_INET;
        address.sin_port = htons(80);

        LastAcquire = {};

        NTSTATUS status = BlorgAcquireReusableWskSocketAsync(
            (PSOCKADDR)&address, TRUE, RecordAcquire, nullptr);

        ShimPoolFailAt(-1);

        if (STATUS_PENDING == status)
        {
            EXPECT_EQ(1, LastAcquire.Calls);

            if (NT_SUCCESS(LastAcquire.Status) && LastAcquire.Socket)
            {
                BlorgCloseWskSocketAsync(LastAcquire.Socket);
            }
        }

        WskModelReleaseDeferred();
        WskModelPumpCancellations();
    }
}

TEST_F(SocketKernelTest, AConnectionShortOfAnIrpIsRefusedWhole)
{
    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    for (LONG allowed = 0; allowed < 2; ++allowed)
    {
        SCOPED_TRACE(::testing::Message() << allowed << " IRP(s) to be had");
        LastAcquire = {};

        ShimLimitIrpAllocations(allowed);
        const NTSTATUS status = BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, TRUE, RecordAcquire, nullptr);
        ShimLimitIrpAllocations(-1);

        EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, status);
        EXPECT_EQ(0, LastAcquire.Calls);
        EXPECT_EQ(0, KmObjectsLive(KmObjectIrp));
    }
}

TEST_F(SocketKernelTest, ASocketClosesWhenNoIrpIsToBeHad)
{
    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    ASSERT_EQ(STATUS_PENDING, BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, TRUE, RecordAcquire, nullptr));
    ASSERT_NE(nullptr, LastAcquire.Socket);

    ShimLimitIrpAllocations(0);
    BlorgCloseWskSocketAsync(LastAcquire.Socket);
    ShimLimitIrpAllocations(-1);

    EXPECT_EQ(0, KmObjectsLive(KmObjectSocket));

    ASSERT_EQ(STATUS_PENDING, BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, TRUE, RecordAcquire, nullptr));
    BlorgReleaseReusableWskSocket(LastAcquire.Socket);

    ShimLimitIrpAllocations(0);
    BlorgCleanupWskClient();
    ShimLimitIrpAllocations(-1);

    EXPECT_EQ(0, KmObjectsLive(KmObjectSocket));

    ASSERT_EQ(STATUS_SUCCESS, BlorgInitialiseWskClient());
}

TEST_F(SocketKernelTest, ATlsReceiveNeedsItsWholeAccumulatorAndBuildsItOnce)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);

    ShimPoolFailAt(0);
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, BlorgTlsReceive(socket, RecordCompletion, nullptr));
    ShimPoolFailAt(-1);

    EXPECT_EQ(nullptr, socket->TlsRecvBuffer);
    EXPECT_EQ(nullptr, socket->TlsPlaintextScratch)
        << "scratch must not be attempted once TlsRecvBuffer itself failed";

    ShimPoolFailAt(1);
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, BlorgTlsReceive(socket, RecordCompletion, nullptr));
    ShimPoolFailAt(-1);

    EXPECT_NE(nullptr, socket->TlsRecvBuffer)
        << "TlsRecvBuffer succeeded on this call and must be kept for the retry";
    EXPECT_EQ(nullptr, socket->TlsPlaintextScratch);
    EXPECT_EQ(0, LastCompletion.Calls);

    ASSERT_EQ(STATUS_PENDING, BlorgTlsReceive(socket, RecordCompletion, nullptr));
    EXPECT_NE(nullptr, socket->TlsPlaintextScratch);
    ASSERT_NE(nullptr, socket->TlsRecvMdl);
    EXPECT_EQ(1, LastCompletion.Calls);

    PUCHAR recvBuffer = socket->TlsRecvBuffer;
    PUCHAR scratch = socket->TlsPlaintextScratch;
    PMDL mdl = socket->TlsRecvMdl;

    ASSERT_EQ(STATUS_PENDING, BlorgTlsReceive(socket, RecordCompletion, nullptr));
    EXPECT_EQ(recvBuffer, socket->TlsRecvBuffer);
    EXPECT_EQ(scratch, socket->TlsPlaintextScratch);
    EXPECT_EQ(mdl, socket->TlsRecvMdl);

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, TlsRecordsAreFramedWholeAndAPartialOneIsKept)
{
    PKSOCKET socket = AcquireSocket();
    ASSERT_NE(nullptr, socket);
    ASSERT_EQ(STATUS_PENDING, BlorgTlsReceive(socket, RecordCompletion, nullptr));

    PUCHAR record = nullptr;
    ULONG payloadLength = 0;

    static const UCHAR two[] = { 0x17, 3, 3, 0, 2, 0xAA, 0xBB, 0x14, 3, 3, 0, 0, 0x17, 3, 3, 0, 3, 0xCC };
    memcpy(socket->TlsRecvBuffer, two, sizeof(two));
    socket->TlsRecvOffset = 0;
    socket->TlsRecvLength = 4;
    EXPECT_EQ(STATUS_PENDING, BlorgTlsNextRecord(socket, &record, &payloadLength)) << "a partial header";
    socket->TlsRecvLength = 6;
    EXPECT_EQ(STATUS_PENDING, BlorgTlsNextRecord(socket, &record, &payloadLength)) << "a partial payload";
    EXPECT_EQ(0u, socket->TlsRecvOffset);

    socket->TlsRecvLength = sizeof(two);
    ASSERT_EQ(STATUS_SUCCESS, BlorgTlsNextRecord(socket, &record, &payloadLength));
    EXPECT_EQ(socket->TlsRecvBuffer, record);
    EXPECT_EQ(2u, payloadLength);
    ASSERT_EQ(STATUS_SUCCESS, BlorgTlsNextRecord(socket, &record, &payloadLength));
    EXPECT_EQ(0x14, record[0]);
    EXPECT_EQ(0u, payloadLength);
    EXPECT_EQ(STATUS_PENDING, BlorgTlsNextRecord(socket, &record, &payloadLength));

    ASSERT_EQ(STATUS_PENDING, BlorgTlsReceive(socket, RecordCompletion, nullptr));
    EXPECT_EQ(12u, socket->TlsRecvOffset) << "room for a whole record behind it, so nothing moves";

    const ULONG tail = BlorgTlsRecvCapacity - 6;
    memcpy(socket->TlsRecvBuffer + tail, two + 12, 6);
    socket->TlsRecvOffset = tail;
    socket->TlsRecvLength = BlorgTlsRecvCapacity;
    ASSERT_EQ(STATUS_PENDING, BlorgTlsReceive(socket, RecordCompletion, nullptr));
    EXPECT_EQ(0u, socket->TlsRecvOffset);
    EXPECT_EQ(6u, socket->TlsRecvLength);
    EXPECT_EQ(0, memcmp(socket->TlsRecvBuffer, two + 12, 6));

    const ULONG largest = TLS_RECORD_CIPHERTEXT_MAX;
    socket->TlsRecvBuffer[3] = (UCHAR)(largest >> 8);
    socket->TlsRecvBuffer[4] = (UCHAR)largest;
    EXPECT_EQ(STATUS_PENDING, BlorgTlsNextRecord(socket, &record, &payloadLength));
    socket->TlsRecvBuffer[4]++;
    EXPECT_EQ(STATUS_INVALID_PARAMETER, BlorgTlsNextRecord(socket, &record, &payloadLength));

    BlorgCloseWskSocketAsync(socket);
}

TEST_F(SocketKernelTest, PrewarmChainIssuesExactlyItsBudgetAndTerminates)
{
    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&deferred);

    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    BlorgPrewarmSocketPool((PSOCKADDR)&address, 3);

    EXPECT_EQ(1, WskModelDeferredCount())
        << "the pump keeps exactly one step outstanding";

    int rounds = 0;

    while (WskModelReleaseDeferred() + ShimDrainWorkItems() > 0 && rounds < 16)
    {
        ++rounds;
    }

    EXPECT_GT(rounds, 0) << "nothing was released";
    EXPECT_LT(rounds, 16) << "the chain did not terminate";
    EXPECT_EQ(0, WskModelDeferredCount()) << "the chain did not terminate";
    EXPECT_EQ(0u, ShimPendingWorkItems());
    EXPECT_EQ(3u, WskModelConnects());
    EXPECT_EQ(0u, SandboxHandshakesStarted()) << "a plaintext pre-warm must not handshake";

    BlorgCleanupWskClient();
    ASSERT_EQ(STATUS_SUCCESS, BlorgInitialiseWskClient());

    EXPECT_EQ(0, KmObjectsLive(KmObjectSocket)) << "the filled pool did not drain";
}

TEST_F(SocketKernelTest, APrewarmedSocketHandshakesBeforeItIsPooled)
{
    global.TlsEnabled = TRUE;

    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&deferred);

    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    BlorgPrewarmSocketPool((PSOCKADDR)&address, 2);

    int rounds = 0;

    while (WskModelReleaseDeferred() + ShimDrainWorkItems() > 0 && rounds < 16)
    {
        ++rounds;
    }

    EXPECT_LT(rounds, 16) << "the chain did not terminate";
    EXPECT_EQ(0u, ShimPendingWorkItems());
    EXPECT_EQ(2u, WskModelConnects());
    EXPECT_EQ(2u, SandboxHandshakesStarted());
    EXPECT_EQ(0u, SandboxHandshakesAbovePassive());

    WSK_MODEL_BEHAVIOUR inlineConnect = Behaviour(WskModelInline, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&inlineConnect);

    for (int i = 0; i < 2; ++i)
    {
        SCOPED_TRACE(::testing::Message() << "acquire #" << i);

        LastAcquire = {};

        ASSERT_EQ(STATUS_PENDING,
            BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, FALSE, RecordAcquire, nullptr));

        ASSERT_NE(nullptr, LastAcquire.Socket);
        EXPECT_TRUE(LastAcquire.Reused) << "the pre-warmed socket was not pooled";
        EXPECT_EQ(TlsHandshakeComplete, LastAcquire.Socket->Tls.State);

        BlorgCloseWskSocketAsync(LastAcquire.Socket);
    }

    EXPECT_EQ(2u, WskModelConnects());
}

TEST_F(SocketKernelTest, APrewarmSocketWhoseHandshakeFailsIsClosedNotPooled)
{
    global.TlsEnabled = TRUE;
    SandboxFailNextHandshakesWith(1, STATUS_CONNECTION_RESET);

    WSK_MODEL_BEHAVIOUR deferred = Behaviour(WskModelDeferred, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&deferred);

    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    BlorgPrewarmSocketPool((PSOCKADDR)&address, 2);

    int rounds = 0;

    while (WskModelReleaseDeferred() + ShimDrainWorkItems() > 0 && rounds < 16)
    {
        ++rounds;
    }

    EXPECT_LT(rounds, 16) << "the chain did not terminate";
    EXPECT_EQ(2u, WskModelConnects()) << "a failed handshake must not end the chain";
    EXPECT_EQ(2u, SandboxHandshakesStarted());
    EXPECT_EQ(1u, WskModelCloses()) << "the failed socket was not closed";
    EXPECT_EQ(1, KmObjectsLive(KmObjectSocket));

    WSK_MODEL_BEHAVIOUR inlineConnect = Behaviour(WskModelInline, STATUS_SUCCESS, 0);
    WskModelSetConnectBehaviour(&inlineConnect);

    LastAcquire = {};

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, FALSE, RecordAcquire, nullptr));

    ASSERT_NE(nullptr, LastAcquire.Socket);
    EXPECT_TRUE(LastAcquire.Reused);
    EXPECT_EQ(TlsHandshakeComplete, LastAcquire.Socket->Tls.State)
        << "the socket whose handshake failed was pooled";

    BlorgCloseWskSocketAsync(LastAcquire.Socket);
}

TEST_F(SocketKernelTest, ConnectThatNeverCompletesTimesOut)
{
    WSK_MODEL_BEHAVIOUR never = Behaviour(WskModelNever);
    WskModelSetConnectBehaviour(&never);

    SOCKADDR_IN address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(80);

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&address, TRUE, RecordAcquire, nullptr));
    EXPECT_EQ(0, LastAcquire.Calls);

    KmAdvanceTime(SOCKET_CONNECT_TIMEOUT_MS - 1);
    WskModelPumpCancellations();

    EXPECT_EQ(0, LastAcquire.Calls) << "connect watchdog fired early";

    EXPECT_EQ(1, KmAdvanceTime(2)) << "the connect watchdog did not fire";

    WskModelPumpCancellations();

    EXPECT_EQ(1, LastAcquire.Calls);
    EXPECT_EQ(STATUS_IO_TIMEOUT, LastAcquire.Status)
        << "a timed-out connect must surface as IO_TIMEOUT, the one failure the client retries";
    EXPECT_EQ(nullptr, LastAcquire.Socket);
    EXPECT_EQ(1u, WskModelCancelled());
}

TEST_F(SocketKernelTest, ReleaseIntoAFullPoolClosesTheSocket)
{
    const ULONG64 turnedAwayBefore = BlorgStatisticsForCurrentProcessor()->ConnectionsClosedPoolFull;
    const ULONG64 pooledBefore = BlorgStatisticsForCurrentProcessor()->ConnectionsReleasedToPool;

    ULONG released = 0;
    ULONG closesBeforeLast = 0;

    while (turnedAwayBefore == BlorgStatisticsForCurrentProcessor()->ConnectionsClosedPoolFull)
    {
        ASSERT_LT(released, 1024u) << "the pool took every socket released into it";

        PKSOCKET socket = AcquireSocket();
        ASSERT_NE(nullptr, socket);

        closesBeforeLast = WskModelCloses();
        ASSERT_TRUE(NT_SUCCESS(BlorgReleaseReusableWskSocket(socket)));
        ++released;
    }

    EXPECT_EQ(closesBeforeLast + 1, WskModelCloses())
        << "a socket the pool had no room for was not closed";
    EXPECT_EQ(released - 1, BlorgStatisticsForCurrentProcessor()->ConnectionsReleasedToPool - pooledBefore);
    EXPECT_EQ(C_CAST(long, released - 1), KmObjectsLive(KmObjectSocket));
}

TEST_F(SocketKernelTest, PooledSocketForAnotherAddressIsClosedAndReplaced)
{
    SOCKADDR_IN original = {};
    original.sin_family = AF_INET;
    original.sin_port = htons(80);
    original.sin_addr.s_addr = htonl(0x0A000001);

    SOCKADDR_IN otherPort = original;
    otherPort.sin_port = htons(8080);

    SOCKADDR_IN otherHost = otherPort;
    otherHost.sin_addr.s_addr = htonl(0x0A000002);

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&original, FALSE, RecordAcquire, nullptr));
    ASSERT_NE(nullptr, LastAcquire.Socket);
    BlorgReleaseReusableWskSocket(LastAcquire.Socket);

    const SOCKADDR_IN* targets[] = { &otherPort, &otherHost };
    ULONG expectedConnects = 1;

    for (const SOCKADDR_IN* target : targets)
    {
        LastAcquire = {};

        ASSERT_EQ(STATUS_PENDING,
            BlorgAcquireReusableWskSocketAsync((PSOCKADDR)target, FALSE, RecordAcquire, nullptr));

        ++expectedConnects;

        ASSERT_EQ(1, LastAcquire.Calls);
        ASSERT_TRUE(NT_SUCCESS(LastAcquire.Status));
        ASSERT_NE(nullptr, LastAcquire.Socket);
        EXPECT_FALSE(LastAcquire.Reused) << "a socket connected to another address was handed back";
        EXPECT_EQ(expectedConnects, WskModelConnects());
        EXPECT_EQ(expectedConnects - 1, WskModelCloses())
            << "the pooled socket for the old address was dropped without being closed";

        const SOCKADDR_IN* connected = C_CAST(const SOCKADDR_IN*, &LastAcquire.Socket->RemoteAddress);
        EXPECT_EQ(target->sin_port, connected->sin_port);
        EXPECT_EQ(target->sin_addr.s_addr, connected->sin_addr.s_addr);

        BlorgReleaseReusableWskSocket(LastAcquire.Socket);
    }

    LastAcquire = {};

    ASSERT_EQ(STATUS_PENDING,
        BlorgAcquireReusableWskSocketAsync((PSOCKADDR)&otherHost, FALSE, RecordAcquire, nullptr));
    EXPECT_TRUE(LastAcquire.Reused) << "a socket for the current address must still be reused";
    EXPECT_EQ(expectedConnects, WskModelConnects());

    BlorgCloseWskSocketAsync(LastAcquire.Socket);
}

}
