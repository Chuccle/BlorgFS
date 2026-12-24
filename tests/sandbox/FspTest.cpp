//
// Second passes (Fsp.c): what posts an IRP to a system worker, what the
// worker does with it, and what happens when it cannot be posted. The work
// items are the shim's, run by ShimDrainWorkItems, which reports one queued
// twice or freed while queued.
//
// Each handler's own second pass is tested with the handler
// (CreateDirectoryTest.cpp, DirCtrlTest.cpp, ReadTest.cpp).
//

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

    //
    // A read of nothing succeeds at the top of BlorgVolumeRead, before it
    // looks at the file, so a pass that runs is seen without a file to read.
    //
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

//
// A lookup can complete before the call that issued it returns, and then
// the next pass runs inside the first, whose top-level IRP must survive it.
//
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

//
// The contract BlorgFspDispatch asserts, shown to be checked: a thread that
// brings it an IRP, or takes a lock, without disabling kernel APCs is
// reported.
//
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

//
// Only creates, reads and directory queries are posted. Another major
// function reaching a worker must still be answered, not left pending for a
// caller that then waits forever.
//
TEST_F(FspTest, AMajorFunctionWithNoSecondPassIsFailedRatherThanStranded)
{
    PrepareIrp(IRP_MJ_WRITE);

    ASSERT_EQ(STATUS_PENDING, BlorgFsdPostRequest(&Irp));
    ShimDrainWorkItems();

    EXPECT_EQ(1u, Irp.CompletionCount);
    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, Irp.IoStatus.Status);
}

//
// With no memory for a work item the poster still owns the IRP and fails it.
//
TEST_F(FspTest, APostWithoutAWorkItemIsRefusedAndLeavesTheIrpToItsCaller)
{
    PrepareIrp(IRP_MJ_READ);
    ShimFailNextWorkItem();

    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, BlorgFsdPostRequest(&Irp));
    EXPECT_EQ(0u, ShimDrainWorkItems());
    EXPECT_EQ(0u, Irp.CompletionCount);
}

//
// A granted break posts the parked IRP rather than running it: the callback
// runs on the thread of whoever acknowledged the break.
//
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

//
// The oplock package owns a parked IRP, so with no memory to post it there is
// nobody to hand a refusal to: the callback completes it itself.
//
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

//
// Freeing a node completes what its oplock still parks through the same
// callback, once the volume has gone (DriverDeleteFileSystemDeviceObject).
// Posted then, the pass would run against a volume being freed.
//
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

} // namespace
