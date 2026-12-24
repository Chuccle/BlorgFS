#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "DeviceKindScope.h"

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

        IO_STACK_LOCATION stack = {};
        IRP irp = {};
        irp.StackLocation = &stack;

        EXPECT_EQ(STATUS_SUCCESS, ShimCallDriver(BlorgFlushBuffers, &device, &irp));
        EXPECT_EQ(STATUS_SUCCESS, irp.IoStatus.Status);
        EXPECT_EQ(1u, irp.CompletionCount) << "a flush must be completed exactly once";
    }

    IO_STACK_LOCATION foreignStack = {};
    IRP foreign = {};
    foreign.StackLocation = &foreignStack;

    EXPECT_EQ(STATUS_INVALID_DEVICE_REQUEST, ShimCallDriver(BlorgFlushBuffers, &device, &foreign))
        << "a flush on a device this driver does not own is a routing error, not a no-op";
}

namespace
{

NTSTATUS Finish(PIRP Irp, NTSTATUS Status, ULONG_PTR Information = 0)
{
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

NTSTATUS PendsWithoutMarking(PDEVICE_OBJECT, PIRP)
{
    return STATUS_PENDING;
}

NTSTATUS MarksAndReturnsAnother(PDEVICE_OBJECT, PIRP Irp)
{
    IoMarkIrpPending(Irp);
    return Finish(Irp, STATUS_UNSUCCESSFUL);
}

NTSTATUS ReturnsWithoutCompleting(PDEVICE_OBJECT, PIRP)
{
    return STATUS_SUCCESS;
}

NTSTATUS ReturnsAnotherStatus(PDEVICE_OBJECT, PIRP Irp)
{
    Finish(Irp, STATUS_UNSUCCESSFUL);
    return STATUS_SUCCESS;
}

NTSTATUS CompletesAsPending(PDEVICE_OBJECT, PIRP Irp)
{
    IoMarkIrpPending(Irp);
    return Finish(Irp, STATUS_PENDING);
}

NTSTATUS ClaimsMoreThanTheBuffer(PDEVICE_OBJECT, PIRP Irp)
{
    return Finish(Irp, STATUS_SUCCESS, 5);
}

NTSTATUS MarksTooLate(PDEVICE_OBJECT, PIRP Irp)
{
    Finish(Irp, STATUS_SUCCESS);
    IoMarkIrpPending(Irp);
    return STATUS_PENDING;
}

NTSTATUS CompletesUnderALock(PDEVICE_OBJECT, PIRP Irp)
{
    KSPIN_LOCK lock;
    KeInitializeSpinLock(&lock);

    KIRQL oldIrql;
    KeAcquireSpinLock(&lock, &oldIrql);
    const NTSTATUS status = Finish(Irp, STATUS_SUCCESS);
    KeReleaseSpinLock(&lock, oldIrql);

    return status;
}

}

TEST(IrpContract, EachBrokenRuleIsReported)
{
    const struct { const char* Name; PDRIVER_DISPATCH Routine; KM_VIOLATION Expected; } cases[] =
    {
        { "pends without marking", PendsWithoutMarking, KmViolationLifetime },
        { "marks and returns another status", MarksAndReturnsAnother, KmViolationLifetime },
        { "returns without completing", ReturnsWithoutCompleting, KmViolationLifetime },
        { "returns another status", ReturnsAnotherStatus, KmViolationLifetime },
        { "completes with STATUS_PENDING", CompletesAsPending, KmViolationLifetime },
        { "claims more than the buffer", ClaimsMoreThanTheBuffer, KmViolationLifetime },
        { "marks after completing", MarksTooLate, KmViolationLifetime },
        { "completes under a lock", CompletesUnderALock, KmViolationLockOrder }
    };

    for (const auto& broken : cases)
    {
        DEVICE_OBJECT device = {};
        IO_STACK_LOCATION stack = {};
        stack.MajorFunction = IRP_MJ_READ;
        stack.Parameters.Read.Length = 4;

        IRP irp = {};
        irp.StackLocation = &stack;

        KmExpectViolation(broken.Expected);
        ShimCallDriver(broken.Routine, &device, &irp);

        EXPECT_EQ(broken.Expected, KmTakeViolation()) << broken.Name;
    }
}

TEST(IrpContract, ALateCompletionWithoutTheMarkIsReported)
{
    DEVICE_OBJECT device = {};
    IO_STACK_LOCATION stack = {};
    IRP irp = {};
    irp.StackLocation = &stack;

    KmExpectViolation(KmViolationLifetime);
    ShimCallDriver(PendsWithoutMarking, &device, &irp);
    ASSERT_EQ(KmViolationLifetime, KmTakeViolation());

    KmExpectViolation(KmViolationLifetime);
    Finish(&irp, STATUS_SUCCESS);
    EXPECT_EQ(KmViolationLifetime, KmTakeViolation());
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
