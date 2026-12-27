#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "DeviceKindScope.h"

TEST(DispatchSandbox, ShimHooksActuallyFlipTheBranchTheyClaimTo)
{
    ShimForceNextOplockCheck(STATUS_PENDING);
    EXPECT_EQ(STATUS_PENDING, FsRtlCheckOplock(nullptr, nullptr, nullptr, nullptr, nullptr))
        << "the forced status did not come back out -- the oplock-pending "
           "path is still structurally unreachable";
    EXPECT_EQ(STATUS_SUCCESS, FsRtlCheckOplock(nullptr, nullptr, nullptr, nullptr, nullptr))
        << "the force did not reset -- it would corrupt every later call in the same run";

    ShimForceNextCcCopyReadMiss();
    IO_STATUS_BLOCK ios = {};
    EXPECT_FALSE(CcCopyReadEx(nullptr, nullptr, 0, TRUE, nullptr, &ios, nullptr))
        << "the forced miss did not come back out -- the repost-to-worker "
           "path is still structurally unreachable";
    EXPECT_TRUE(CcCopyReadEx(nullptr, nullptr, 0, TRUE, nullptr, &ios, nullptr))
        << "the force did not reset";

    KEVENT workEvent;
    KEVENT terminationEvent;
    KeInitializeEvent(&workEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&terminationEvent, NotificationEvent, FALSE);

    KeSetEvent(&terminationEvent, EVENT_INCREMENT, FALSE);

    PVOID objects[2] = { &workEvent, &terminationEvent };
    EXPECT_EQ(STATUS_WAIT_1,
        KeWaitForMultipleObjects(2, objects, WaitAny, Executive, KernelMode, FALSE, nullptr, nullptr))
        << "the termination event's signal did not come back out as index 1";

    KeSetEvent(&workEvent, EVENT_INCREMENT, FALSE);
    EXPECT_EQ(STATUS_WAIT_0,
        KeWaitForMultipleObjects(2, objects, WaitAny, Executive, KernelMode, FALSE, nullptr, nullptr))
        << "the work event's signal (index 0) was not reported now that it is set too -- "
           "WaitAny must return the lowest-indexed signalled object";
}

TEST(DispatchSandbox, FlushBuffersSucceedsOnEveryDeviceThisDriverOwns)
{
    DEVICE_OBJECT device;
    memset(&device, 0, sizeof(device));

    PDEVICE_OBJECT* const slots[] =
    {
        &global.VolumeDeviceObject,
        &global.DiskDeviceObject,
        &global.FileSystemDeviceObject
    };

    for (PDEVICE_OBJECT* slot : slots)
    {
        ScopedDeviceKind asOurs(slot, &device);

        IRP irp;
        memset(&irp, 0, sizeof(irp));

        EXPECT_EQ(STATUS_SUCCESS, BlorgFlushBuffers(&device, &irp));
        EXPECT_EQ(STATUS_SUCCESS, irp.IoStatus.Status);
        EXPECT_EQ(1u, irp.CompletionCount) << "a flush must be completed exactly once";
    }

    IRP foreign;
    memset(&foreign, 0, sizeof(foreign));

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, BlorgFlushBuffers(&device, &foreign))
        << "a flush on a device this driver does not own is a routing error, not a no-op";
}

TEST(DispatchSandbox, PrePostIrpLocksAnUnlockedUserBufferBeforeItIsQueued)
{
    unsigned char buffer[512] = {};

    FILE_OBJECT fileObject;
    memset(&fileObject, 0, sizeof(fileObject));

    IO_STACK_LOCATION stack;
    memset(&stack, 0, sizeof(stack));
    stack.MajorFunction = IRP_MJ_READ;
    stack.FileObject = &fileObject;
    stack.Parameters.Read.Length = sizeof(buffer);

    IRP irp;
    memset(&irp, 0, sizeof(irp));
    irp.StackLocation = &stack;
    irp.UserBuffer = buffer;
    irp.RequestorMode = KernelMode;

    ASSERT_EQ(nullptr, irp.MdlAddress) << "the point of the test is the NULL case";

    EXPECT_EQ(STATUS_SUCCESS, BlorgPrePostIrp(nullptr, &irp));

    ASSERT_NE(nullptr, irp.MdlAddress)
        << "the buffer was not locked, so a worker in another process context "
           "would dereference a raw user VA";
    EXPECT_EQ(buffer, irp.MdlAddress->Base);
    EXPECT_EQ(sizeof(buffer), irp.MdlAddress->Length);

    ShimReleaseIrpMdl(&irp);

    EXPECT_EQ(0, KmObjectsLive(KmObjectMdl)) << "the MDL outlived the request";
}

TEST(DispatchSandbox, PrePostIrpBuildsNoMdlWhenThereIsNothingToLock)
{
    FILE_OBJECT fileObject;
    memset(&fileObject, 0, sizeof(fileObject));

    IO_STACK_LOCATION stack;
    memset(&stack, 0, sizeof(stack));
    stack.MajorFunction = IRP_MJ_READ;
    stack.FileObject = &fileObject;
    stack.Parameters.Read.Length = 0;

    IRP irp;
    memset(&irp, 0, sizeof(irp));
    irp.StackLocation = &stack;
    irp.RequestorMode = KernelMode;

    EXPECT_EQ(STATUS_SUCCESS, BlorgPrePostIrp(nullptr, &irp));
    EXPECT_EQ(nullptr, irp.MdlAddress);

    unsigned char buffer[64] = {};
    PMDL existing = IoAllocateMdl(buffer, sizeof(buffer), FALSE, FALSE, nullptr);
    ASSERT_NE(nullptr, existing);

    IRP paging;
    memset(&paging, 0, sizeof(paging));
    paging.StackLocation = &stack;
    paging.MdlAddress = existing;
    paging.RequestorMode = KernelMode;
    stack.Parameters.Read.Length = sizeof(buffer);

    EXPECT_EQ(STATUS_SUCCESS, BlorgPrePostIrp(nullptr, &paging));
    EXPECT_EQ(existing, paging.MdlAddress) << "an existing MDL was replaced";

    ShimReleaseIrpMdl(&paging);

    EXPECT_EQ(0, KmObjectsLive(KmObjectMdl));
}
