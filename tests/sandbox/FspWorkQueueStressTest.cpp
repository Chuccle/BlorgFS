#include <gtest/gtest.h>

#include <vector>
#include <memory>

extern "C" {
#include "SandboxSocket.h"

VOID BlorgFspDispatch(PVOID StartContext);
}

#include "DeviceKindScope.h"

namespace
{

struct StressIrpSlot
{
    FILE_OBJECT FileObject;
    IO_STACK_LOCATION Stack;
    IRP Irp;
};

struct StressState
{
    volatile long Ready;
    volatile long Barrier;
};

struct ProducerArg
{
    StressState* State;
    int Iterations;
    std::vector<std::unique_ptr<StressIrpSlot>> Slots;
};

DWORD WINAPI WorkerThreadMain(LPVOID)
{
    BlorgFspDispatch(NULL);
    return 0;
}

DWORD WINAPI ProducerThreadMain(LPVOID param)
{
    ProducerArg* arg = (ProducerArg*)param;
    StressState* state = arg->State;

    arg->Slots.reserve(arg->Iterations);

    InterlockedIncrement(&state->Ready);

    while (!ReadNoFence(&state->Barrier))
    {
        SwitchToThread();
    }

    for (int i = 0; i < arg->Iterations; ++i)
    {
        arg->Slots.push_back(std::make_unique<StressIrpSlot>());
        StressIrpSlot* slot = arg->Slots.back().get();
        memset(slot, 0, sizeof(*slot));

        slot->Stack.MajorFunction = IRP_MJ_READ;
        slot->Stack.FileObject = &slot->FileObject;
        slot->Stack.Parameters.Read.Length = 0;
        slot->Irp.StackLocation = &slot->Stack;

        NTSTATUS status = BlorgFsdPostRequest(&slot->Irp, &slot->Stack);

        if (STATUS_PENDING != status)
        {
            ADD_FAILURE() << "BlorgFsdPostRequest returned " << std::hex << status
                          << " instead of STATUS_PENDING on iteration " << i;
        }

        if (0 == (i % 37))
        {
            SwitchToThread();
        }
    }

    return 0;
}

class FspWorkQueueStressTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("FspWorkQueueStressTest teardown");
    }
};

TEST_F(FspWorkQueueStressTest, ConcurrentPostersAndWorkersCompleteEveryIrpExactlyOnce)
{
    ShimReset();

    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateWorkQueue());

    const int kWorkers = 8;
    const int kProducers = 8;
    const int kIterationsPerProducer = 500;

    HANDLE workerHandles[kWorkers];

    for (int i = 0; i < kWorkers; ++i)
    {
        workerHandles[i] = CreateThread(NULL, 0, WorkerThreadMain, NULL, 0, NULL);
        ASSERT_NE((HANDLE)NULL, workerHandles[i]);
    }

    StressState state = {};

    std::vector<std::unique_ptr<ProducerArg>> producerArgs;
    HANDLE producerHandles[kProducers];

    for (int i = 0; i < kProducers; ++i)
    {
        producerArgs.push_back(std::make_unique<ProducerArg>());
        producerArgs.back()->State = &state;
        producerArgs.back()->Iterations = kIterationsPerProducer;
        producerHandles[i] = CreateThread(NULL, 0, ProducerThreadMain, producerArgs.back().get(), 0, NULL);
        ASSERT_NE((HANDLE)NULL, producerHandles[i]);
    }

    while (ReadNoFence(&state.Ready) < kProducers)
    {
        SwitchToThread();
    }

    InterlockedExchange(&state.Barrier, 1);

    ASSERT_EQ(WAIT_OBJECT_0, WaitForMultipleObjects(kProducers, producerHandles, TRUE, 30000))
        << "producer threads did not finish posting within 30s";

    for (int i = 0; i < kProducers; ++i)
    {
        CloseHandle(producerHandles[i]);
    }

    int totalPosted = kProducers * kIterationsPerProducer;
    DWORD start = GetTickCount();

    for (;;)
    {
        int completed = 0;

        for (auto& arg : producerArgs)
        {
            for (auto& slot : arg->Slots)
            {
                if (slot->Irp.CompletionCount > 0)
                {
                    ++completed;
                }
            }
        }

        if (completed >= totalPosted)
        {
            break;
        }

        ASSERT_LT(GetTickCount() - start, 30000u)
            << "not every posted IRP completed within 30s -- " << completed
            << "/" << totalPosted << " completed, queue or dispatch lost work";

        SwitchToThread();
    }

    BlorgDestroyWorkQueue();

    ASSERT_EQ(WAIT_OBJECT_0, WaitForMultipleObjects(kWorkers, workerHandles, TRUE, 30000))
        << "worker threads did not exit within 30s of BlorgDestroyWorkQueue";

    for (int i = 0; i < kWorkers; ++i)
    {
        CloseHandle(workerHandles[i]);
    }

    int checked = 0;

    for (auto& arg : producerArgs)
    {
        for (auto& slot : arg->Slots)
        {
            EXPECT_EQ(1, slot->Irp.CompletionCount)
                << "an IRP completed " << slot->Irp.CompletionCount
                << " times instead of exactly once";
            EXPECT_EQ(STATUS_SUCCESS, slot->Irp.IoStatus.Status)
                << "a zero-length read must succeed synchronously once dispatched, "
                   "not race into a cancellation";
            EXPECT_EQ(0u, slot->Irp.IoStatus.Information);
            ++checked;
        }
    }

    ASSERT_EQ(totalPosted, checked);
}

TEST_F(FspWorkQueueStressTest, UnhandledMajorFunctionIsCompletedRatherThanStranded)
{
    SandboxInitialize();
    BlorgReadInit();

    static const SANDBOX_STEP script[] =
    {
        { SandboxStepDeliver,
          (const unsigned char*)"HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ",
          sizeof("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ") - 1,
          STATUS_SUCCESS, TRUE }
    };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    PDEVICE_OBJECT volume = StructsModelCreateVolume();
    ASSERT_NE(nullptr, volume);
    ScopedDeviceKind asVolume(&global.VolumeDeviceObject, volume);

    wchar_t pathBuffer[] = L"\\media\\batch.bin";
    UNICODE_STRING path;
    path.Buffer = pathBuffer;
    path.Length = (USHORT)(wcslen(pathBuffer) * sizeof(wchar_t));
    path.MaximumLength = path.Length;

    PFCB fcb = nullptr;
    ASSERT_EQ(STATUS_SUCCESS,
        BlorgCreateFCB(&fcb, (CSHORT)BLORGFS_FCB_SIGNATURE, &path, volume, 4096));
    InitializeListHead(&fcb->Links);

    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateWorkQueue());

    unsigned char readBuffer[4] = {};
    StressIrpSlot readSlot{};
    readSlot.FileObject.FsContext = fcb;
    readSlot.FileObject.DeviceObject = volume;
    readSlot.FileObject.SectionObjectPointer = &fcb->NonPaged->SectionObjectPointers;
    readSlot.Stack.MajorFunction = IRP_MJ_READ;
    readSlot.Stack.FileObject = &readSlot.FileObject;
    readSlot.Stack.DeviceObject = volume;
    readSlot.Stack.Parameters.Read.Length = sizeof(readBuffer);
    readSlot.Stack.Parameters.Read.ByteOffset.QuadPart = 0;
    readSlot.Irp.StackLocation = &readSlot.Stack;
    readSlot.Irp.Flags = IRP_NOCACHE;
    readSlot.Irp.MdlAddress = IoAllocateMdl(readBuffer, sizeof(readBuffer), FALSE, FALSE, nullptr);
    ASSERT_NE(nullptr, readSlot.Irp.MdlAddress);

    StressIrpSlot writeSlot{};
    writeSlot.FileObject.DeviceObject = volume;
    writeSlot.Stack.MajorFunction = IRP_MJ_WRITE;
    writeSlot.Stack.FileObject = &writeSlot.FileObject;
    writeSlot.Stack.DeviceObject = volume;
    writeSlot.Stack.Parameters.Write.Length = 0;
    writeSlot.Irp.StackLocation = &writeSlot.Stack;

    ASSERT_EQ(STATUS_PENDING, BlorgFsdPostRequest(&readSlot.Irp, &readSlot.Stack));
    ASSERT_EQ(STATUS_PENDING, BlorgFsdPostRequest(&writeSlot.Irp, &writeSlot.Stack));

    HANDLE worker = CreateThread(NULL, 0, WorkerThreadMain, NULL, 0, NULL);
    ASSERT_NE((HANDLE)NULL, worker);

    DWORD start = GetTickCount();

    while (0 == writeSlot.Irp.CompletionCount && (GetTickCount() - start) < 5000)
    {
        SwitchToThread();
    }

    EXPECT_EQ(1, writeSlot.Irp.CompletionCount)
        << "an IRP whose major function the dispatch switch does not handle must be "
           "completed with a failure status, not silently stranded because the previous "
           "IRP in the same batch returned STATUS_PENDING";
    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, writeSlot.Irp.IoStatus.Status)
        << "the unhandled-major contract is STATUS_INVALID_DEVICE_REQUEST";

    EXPECT_EQ(1, readSlot.Irp.CompletionCount)
        << "the preceding read must still complete exactly once";

    BlorgDestroyWorkQueue();

    ASSERT_EQ(WAIT_OBJECT_0, WaitForSingleObject(worker, 30000));
    CloseHandle(worker);

    SandboxDrainCompletions();
    ShimDrainWorkItems();
    BlorgCleanupWskClient();

    IoFreeMdl(readSlot.Irp.MdlAddress);
    BlorgFreeFileContext(fcb, volume);
    StructsModelDestroyVolume(volume);
}

TEST_F(FspWorkQueueStressTest, TeardownDrainFreesTheStashOnAnIrpItCancels)
{
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateWorkQueue());

    StressIrpSlot slot{};
    slot.Stack.MajorFunction = IRP_MJ_CREATE;
    slot.Stack.FileObject = &slot.FileObject;
    slot.Irp.StackLocation = &slot.Stack;

    const SIZE_T before = ShimPoolOutstanding();

    PVOID stash = ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(CREATE_NET_RESULT), 'CRET');
    ASSERT_NE(nullptr, stash);

    slot.Irp.Tail.Overlay.DriverContext[1] = stash;
    BlorgSetIrpContextFlag(&slot.Irp, IRP_CONTEXT_FLAG_NET_DONE);

    ASSERT_EQ(STATUS_PENDING, BlorgFsdRequeueRequest(&slot.Irp));

    BlorgDestroyWorkQueue();

    EXPECT_EQ(1u, slot.Irp.CompletionCount) << "a drained IRP must still be completed exactly once";
    EXPECT_EQ(STATUS_CANCELLED, slot.Irp.IoStatus.Status);

    EXPECT_EQ(before, ShimPoolOutstanding())
        << "the stash the re-queue attached was orphaned when the drain cancelled the IRP";
}

TEST_F(FspWorkQueueStressTest, OplockReleaseAfterTeardownCompletesTheIrpRatherThanQueueingIt)
{
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateWorkQueue());

    BlorgDestroyWorkQueue();

    StressIrpSlot slot{};
    slot.Stack.MajorFunction = IRP_MJ_READ;
    slot.Stack.FileObject = &slot.FileObject;
    slot.Irp.StackLocation = &slot.Stack;
    slot.Irp.IoStatus.Status = STATUS_SUCCESS;

    BlorgOplockComplete(nullptr, &slot.Irp);

    EXPECT_EQ(1u, slot.Irp.CompletionCount)
        << "an oplock release arriving after teardown left the IRP in a queue nothing drains";
    EXPECT_EQ(STATUS_DEVICE_REMOVED, slot.Irp.IoStatus.Status);
}

TEST_F(FspWorkQueueStressTest, WorkersAreStartedWithKernelHandles)
{
    ShimSystemThreadAttributes = 0;

    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateWorkQueue());

    EXPECT_NE(0u, ShimSystemThreadAttributes & OBJ_KERNEL_HANDLE);

    BlorgDestroyWorkQueue();
}

TEST_F(FspWorkQueueStressTest, OplockReleaseOnALiveQueueStillRequeuesForAWorkerPass)
{
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateWorkQueue());

    StressIrpSlot slot{};
    slot.Stack.MajorFunction = IRP_MJ_READ;
    slot.Stack.FileObject = &slot.FileObject;
    slot.Irp.StackLocation = &slot.Stack;
    slot.Irp.IoStatus.Status = STATUS_SUCCESS;

    BlorgOplockComplete(nullptr, &slot.Irp);

    EXPECT_EQ(0u, slot.Irp.CompletionCount) << "a re-queued IRP must not be completed yet";

    BlorgDestroyWorkQueue();

    EXPECT_EQ(1u, slot.Irp.CompletionCount);
    EXPECT_EQ(STATUS_CANCELLED, slot.Irp.IoStatus.Status);
}

}
