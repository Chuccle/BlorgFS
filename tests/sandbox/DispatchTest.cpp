//
// IRP dispatch tests over the real dispatch translation units.
//
// The point of this target is coverage of the files nothing else compiles:
// every IRP_MJ handler, second passes, the path cache, the statistics
// counters and the cache-manager callbacks. Getting them to build and link
// against the kernel model is the prerequisite -- a handler that does not
// compile here cannot be tested here -- and is worth having on its own,
// because it is what stops these files drifting away from the shim.
//
#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
}

#include "DeviceKindScope.h"

//
// Proves the three shim hooks actually flip the branch they claim to,
// rather than existing as decoration. This does not yet drive them
// through a real IRP_MJ_CREATE/IRP_MJ_READ dispatch -- OpenExistingFcb
// and the read cache-miss path are static inline, reachable only from
// inside Create.c/Read.c's own translation units -- so it checks the
// model surface those dispatch paths call directly. Wiring a full
// end-to-end dispatch test through BlorgCreate/BlorgRead is follow-on
// work, not done here.
//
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
    EXPECT_FALSE(CcCopyReadEx(nullptr, nullptr, 0, FALSE, nullptr, &ios, nullptr))
        << "the forced miss did not come back out -- the "
           "asynchronous path is still structurally unreachable";
    EXPECT_TRUE(CcCopyReadEx(nullptr, nullptr, 0, FALSE, nullptr, &ios, nullptr))
        << "the force did not reset";
}

//
// A flush on a read-only volume has nothing to write back, so the honest
// answer is success. It used to return STATUS_INVALID_DEVICE_REQUEST, which
// reaches an application as "Incorrect function" -- the same misleading
// error that hid the statistics IOCTL routing bug -- and some applications
// treat a failed flush as fatal rather than as "this volume needs no
// flushing".
//
// All three of the driver's device objects, because BlorgFlushBuffers is
// reached on any of them and the old stub answered identically for each.
// The unknown device is the control: a flush arriving on a device this
// driver does not own is a routing error, and turning that into success
// would hide it.
//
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

//
// The rules every request is held to, each broken by a routine that is
// otherwise well behaved. A rule nothing here breaks is one no other test
// can be trusted to be checking.
//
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

//
// Completing after the dispatch routine has returned is what marking is for,
// so it is caught there too, whatever the routine returned.
//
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

//
// BlorgPrePostIrp must leave every posted IRP describing its user buffer
// with a locked MDL, because the worker that picks the IRP up runs in a
// different process context and a raw user VA means nothing there.
//
// This is the only test that drives BlorgLockUserBuffer into actually
// allocating. Everything else either pre-sets MdlAddress so it no-ops
// (FspTest) or never posts at all, which is how the shim's
// IoAllocateMdl came to ignore its Irp parameter unnoticed: the real one
// attaches the MDL to Irp->MdlAddress and BlorgLockUserBuffer relies on
// that, so with the parameter dropped every posted request in the sandbox
// silently took the unlocked branch and leaked the MDL it had just built.
// Reverting that one line must fail this test.
//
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

//
// A zero-length buffer has nothing to lock, and an IRP that already carries
// an MDL -- paging I/O, or a second post of the same request -- must not
// have a second one built over the top of it.
//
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
