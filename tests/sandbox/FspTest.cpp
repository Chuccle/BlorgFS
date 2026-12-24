#include <gtest/gtest.h>

extern "C" {
#include "SandboxSocket.h"
}

#include "DeviceKindScope.h"

namespace
{

class FspTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        KmAssertQuiescent("FspTest teardown");
    }

    void PrepareIrp(UCHAR major)
    {
        Stack.MajorFunction = major;
        Stack.FileObject = &FileObject;
        Stack.DeviceObject = &Volume;
        Irp.StackLocation = &Stack;
    }

    DEVICE_OBJECT Volume = {};
    FILE_OBJECT FileObject = {};
    IO_STACK_LOCATION Stack = {};
    IRP Irp = {};
};

TEST_F(FspTest, APostedIrpIsCompletedOnceByAWorker)
{
    PrepareIrp(IRP_MJ_READ);
    IoSetTopLevelIrp(nullptr);

    ASSERT_EQ(STATUS_PENDING, BlorgFsdPostRequest(&Irp));
    EXPECT_EQ(0u, Irp.CompletionCount) << "the pass ran on the poster's thread";

    EXPECT_EQ(1u, ShimDrainWorkItems());

    EXPECT_EQ(1u, Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, Irp.IoStatus.Status);
    EXPECT_EQ(nullptr, IoGetTopLevelIrp())
        << "a system worker went back to its pool with this driver's top-level IRP";
}

TEST_F(FspTest, APassLeavesTheThreadsTopLevelIrpAsItFoundIt)
{
    PrepareIrp(IRP_MJ_READ);

    IRP outer = {};
    IoSetTopLevelIrp(&outer);

    IoMarkIrpPending(&Irp);
    FsRtlEnterFileSystem();
    BlorgFspDispatch(&Irp);
    FsRtlExitFileSystem();

    EXPECT_EQ(1u, Irp.CompletionCount);
    EXPECT_EQ(&outer, IoGetTopLevelIrp());

    IoSetTopLevelIrp(nullptr);
}

TEST_F(FspTest, APassWithKernelApcsEnabledIsReported)
{
    PrepareIrp(IRP_MJ_READ);

    IoMarkIrpPending(&Irp);
    const KM_APC_STATE outer = ShimEnterBareThread();
    KmExpectViolation(KmViolationLifetime);

    BlorgFspDispatch(&Irp);

    ShimLeaveBareThread(outer);

    EXPECT_EQ(KmViolationLifetime, KmTakeViolation());
    EXPECT_EQ(1u, Irp.CompletionCount);
}

TEST_F(FspTest, ALockTakenWithKernelApcsEnabledIsReported)
{
    ERESOURCE resource = {};
    ExInitializeResourceLite(&resource);

    const KM_APC_STATE outer = ShimEnterBareThread();
    KmExpectViolation(KmViolationIrql);

    ExAcquireResourceExclusiveLite(&resource, TRUE);
    ExReleaseResourceLite(&resource);

    ShimLeaveBareThread(outer);

    EXPECT_EQ(KmViolationIrql, KmTakeViolation());
    ExDeleteResourceLite(&resource);
}

TEST_F(FspTest, AMajorFunctionWithNoSecondPassIsFailedRatherThanStranded)
{
    PrepareIrp(IRP_MJ_WRITE);

    ASSERT_EQ(STATUS_PENDING, BlorgFsdPostRequest(&Irp));
    ShimDrainWorkItems();

    EXPECT_EQ(1u, Irp.CompletionCount);
    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, Irp.IoStatus.Status);
}

TEST_F(FspTest, APostWithoutAWorkItemIsRefusedAndLeavesTheIrpToItsCaller)
{
    PrepareIrp(IRP_MJ_READ);
    ShimFailNextWorkItem();

    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, BlorgFsdPostRequest(&Irp));
    EXPECT_EQ(0u, ShimDrainWorkItems());
    EXPECT_EQ(0u, Irp.CompletionCount);
}

TEST_F(FspTest, ABrokenOplockPostsTheIrpItParked)
{
    ScopedDeviceKind asVolume(&global.VolumeDeviceObject, &Volume);

    PrepareIrp(IRP_MJ_READ);
    Irp.IoStatus.Status = STATUS_SUCCESS;

    BlorgOplockComplete(nullptr, &Irp);
    EXPECT_EQ(0u, Irp.CompletionCount);

    ShimDrainWorkItems();
    EXPECT_EQ(1u, Irp.CompletionCount);
    EXPECT_EQ(STATUS_SUCCESS, Irp.IoStatus.Status);
}

TEST_F(FspTest, ABrokenOplockThatCannotPostCompletesTheIrp)
{
    ScopedDeviceKind asVolume(&global.VolumeDeviceObject, &Volume);

    PrepareIrp(IRP_MJ_READ);
    Irp.IoStatus.Status = STATUS_SUCCESS;
    ShimFailNextWorkItem();

    BlorgOplockComplete(nullptr, &Irp);

    EXPECT_EQ(1u, Irp.CompletionCount);
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, Irp.IoStatus.Status);
}

TEST_F(FspTest, AnOplockReleasedByTheVolumesTeardownFailsTheIrp)
{
    ScopedDeviceKind noVolume(&global.VolumeDeviceObject, nullptr);

    PrepareIrp(IRP_MJ_READ);
    Irp.IoStatus.Status = STATUS_SUCCESS;

    BlorgOplockComplete(nullptr, &Irp);

    EXPECT_EQ(1u, Irp.CompletionCount);
    EXPECT_EQ(STATUS_DEVICE_REMOVED, Irp.IoStatus.Status);
    EXPECT_EQ(0u, ShimDrainWorkItems());
}

}
