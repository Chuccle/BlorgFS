#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "Scheduler.h"
}

#include "DeviceKindScope.h"
#include "InsertUnderVcb.h"

namespace
{

struct StressOpener
{
    FILE_OBJECT FileObject;
    IO_SECURITY_CONTEXT SecurityContext;
    IO_STACK_LOCATION CreateStack;
    IRP CreateIrp;
    IO_STACK_LOCATION CleanupStack;
    IRP CleanupIrp;
    IO_STACK_LOCATION CloseStack;
    IRP CloseIrp;
    WCHAR Name[32];
};

struct StressState
{
    PDEVICE_OBJECT Volume;
    UNICODE_STRING Path;

    volatile long Barrier;
    volatile long Ready;
};

void PrepareStressOpener(StressOpener* opener, StressState* state)
{
    memset(opener, 0, sizeof(*opener));

    memcpy(opener->Name, state->Path.Buffer, state->Path.Length);

    opener->FileObject.FileName = state->Path;
    opener->FileObject.FileName.Buffer = opener->Name;
    opener->FileObject.DeviceObject = state->Volume;
    opener->SecurityContext.DesiredAccess = FILE_READ_DATA;

    opener->CreateStack.MajorFunction = IRP_MJ_CREATE;
    opener->CreateStack.FileObject = &opener->FileObject;
    opener->CreateStack.DeviceObject = state->Volume;
    opener->CreateStack.Parameters.Create.Options = (ULONG)FILE_OPEN << 24;
    opener->CreateStack.Parameters.Create.ShareAccess =
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    opener->CreateStack.Parameters.Create.SecurityContext = &opener->SecurityContext;
    opener->CreateIrp.StackLocation = &opener->CreateStack;

    opener->CleanupStack.MajorFunction = IRP_MJ_CLEANUP;
    opener->CleanupStack.FileObject = &opener->FileObject;
    opener->CleanupStack.DeviceObject = state->Volume;
    opener->CleanupIrp.StackLocation = &opener->CleanupStack;

    opener->CloseStack.MajorFunction = IRP_MJ_CLOSE;
    opener->CloseStack.FileObject = &opener->FileObject;
    opener->CloseStack.DeviceObject = state->Volume;
    opener->CloseIrp.StackLocation = &opener->CloseStack;
}

struct ThreadArg
{
    StressState* State;
    int ThreadIndex;
    int Iterations;
};

DWORD WINAPI StressOpenCloseThread(LPVOID Param)
{
    ThreadArg* arg = (ThreadArg*)Param;
    StressState* state = arg->State;

    InterlockedIncrement(&state->Ready);

    while (!ReadNoFence(&state->Barrier))
    {
        SwitchToThread();
    }

    for (int i = 0; i < arg->Iterations; ++i)
    {
        StressOpener opener;
        PrepareStressOpener(&opener, state);

        ShimCallDriver(BlorgCreate, state->Volume, &opener.CreateIrp);

        if (NT_SUCCESS(opener.CreateIrp.IoStatus.Status))
        {
            SwitchToThread();

            ShimCallDriver(BlorgCleanup, state->Volume, &opener.CleanupIrp);
            ShimCallDriver(BlorgClose, state->Volume, &opener.CloseIrp);
        }
    }

    return 0;
}

class DispatchStressTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("DispatchStressTest teardown");
    }
};

TEST_F(DispatchStressTest, ManyThreadsOpenAndCloseWithoutLosingCounts)
{
    ShimReset();

    PDEVICE_OBJECT volume = StructsModelCreateVolume();
    ASSERT_NE(nullptr, volume);

    ScopedDeviceKind asVolume(&global.VolumeDeviceObject, volume);

    DEVICE_OBJECT diskDevice = {};
    VPB diskVpb = {};
    diskDevice.Vpb = &diskVpb;
    global.DiskDeviceObject = &diskDevice;

    ASSERT_EQ(STATUS_SUCCESS, BlorgNodeTableInit(volume));

    UNICODE_STRING rootName = { sizeof(WCHAR), sizeof(WCHAR), const_cast<PWSTR>(L"\\") };

    PDCB root = nullptr;
    PFCB vcb = nullptr;
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateDCB(&root, (CSHORT)BLORGFS_ROOT_DCB_SIGNATURE, &rootName, volume));
    ASSERT_EQ(STATUS_SUCCESS, BlorgCreateFCB(&vcb, (CSHORT)BLORGFS_VCB_SIGNATURE, nullptr, volume, 0));

    BlorgGetVolumeDeviceExtension(volume)->RootDcb = root;
    BlorgGetVolumeDeviceExtension(volume)->Vcb = vcb;

    wchar_t pathBuffer[] = L"\\media\\stress.bin";
    UNICODE_STRING path;
    path.Buffer = pathBuffer;
    path.Length = (USHORT)(wcslen(pathBuffer) * sizeof(wchar_t));
    path.MaximumLength = path.Length;

    DIRECTORY_ENTRY_METADATA meta = {};
    meta.Size = 4096;

    PCOMMON_CONTEXT node = nullptr;
    ASSERT_EQ(STATUS_SUCCESS, InsertUnderVcb(root, &path, &meta, volume, &node));
    BlorgPathCacheTakeTicket(&((PFCB)node)->MetaTicket);
    PublishIdle(node);

    StressState state = {};
    state.Volume = volume;
    state.Path = path;

    const int kThreads = 64;
    const int kIterationsPerThread = 2000;

    KmSetLockIdRecycling(1);

    ThreadArg args[kThreads];
    HANDLE handles[kThreads];

    for (int i = 0; i < kThreads; ++i)
    {
        args[i].State = &state;
        args[i].ThreadIndex = i;
        args[i].Iterations = kIterationsPerThread;
        handles[i] = CreateThread(NULL, 0, StressOpenCloseThread, &args[i], 0, NULL);
    }

    while (ReadNoFence(&state.Ready) < kThreads)
    {
        SwitchToThread();
    }

    InterlockedExchange(&state.Barrier, 1);

    WaitForMultipleObjects(kThreads, handles, TRUE, INFINITE);

    for (int i = 0; i < kThreads; ++i)
    {
        CloseHandle(handles[i]);
    }

    KmSetLockIdRecycling(0);

    PFCB fcb = (PFCB)node;

    EXPECT_EQ(0u, fcb->ShareAccess.OpenCount)
        << "ShareAccess.OpenCount did not return to zero after "
        << (kThreads * kIterationsPerThread) << " open/close cycles across "
        << kThreads << " real threads -- a lost update in the open or "
           "close path";

    EXPECT_EQ(0, node->RefCount)
        << "RefCount did not return to zero -- same class of lost update";

    BlorgNodeTableTeardown();
    BlorgFreeFileContext(root, volume);
    BlorgFreeFileContext(vcb, volume);
    StructsModelDestroyVolume(volume);
}

}
