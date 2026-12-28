#include <gtest/gtest.h>

extern "C" {
#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
}

namespace
{

class KernelModelTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ShimReset();
        WskModelReset();
    }

    void TearDown() override
    {
        KmTakeViolation();
    }
};

TEST_F(KernelModelTest, PagedAllocationAtDispatchIsRejected)
{
    KmSetIrql(DISPATCH_LEVEL);
    KmExpectViolation(KmViolationIrql);

    PVOID block = ExAllocatePoolZero(PagedPool, 64, 'tseT');

    EXPECT_EQ(KmViolationIrql, KmTakeViolation()) << "the model failed to catch a paged allocation at DISPATCH";

    KmSetIrql(PASSIVE_LEVEL);

    if (block)
    {
        ExFreePool(block);
    }
}

TEST_F(KernelModelTest, NonPagedAllocationAtDispatchIsAllowed)
{
    KmSetIrql(DISPATCH_LEVEL);

    PVOID block = ExAllocatePoolZero(NonPagedPoolNx, 64, 'tseT');

    ASSERT_NE(nullptr, block);
    ExFreePool(block);

    KmSetIrql(PASSIVE_LEVEL);
    KmAssertQuiescent("NonPagedAllocationAtDispatchIsAllowed");
}

TEST_F(KernelModelTest, BlockingAtDispatchIsRejected)
{
    KEVENT event;
    KeInitializeEvent(&event, NotificationEvent, TRUE);

    KmSetIrql(DISPATCH_LEVEL);
    KmExpectViolation(KmViolationIrql);

    KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, nullptr);

    EXPECT_EQ(KmViolationIrql, KmTakeViolation());

    KmSetIrql(PASSIVE_LEVEL);
}

TEST_F(KernelModelTest, RecursiveSpinLockAcquisitionIsRejected)
{
    KM_LOCK lock = {};
    KmInitializeLock(&lock, "recursion-test");

    unsigned char irql = KmAcquireLock(&lock);

    KmExpectViolation(KmViolationLockRecursion);
    KmAcquireLock(&lock);

    EXPECT_EQ(KmViolationLockRecursion, KmTakeViolation());

    KmReleaseLock(&lock, irql);
}

TEST_F(KernelModelTest, LockOrderInversionIsDetected)
{
    KM_LOCK a = {};
    KM_LOCK b = {};

    KmInitializeLock(&a, "lock-A");
    KmInitializeLock(&b, "lock-B");

    unsigned char irqlA = KmAcquireLock(&a);
    unsigned char irqlB = KmAcquireLock(&b);
    KmReleaseLock(&b, irqlB);
    KmReleaseLock(&a, irqlA);

    irqlB = KmAcquireLock(&b);

    KmExpectViolation(KmViolationLockOrder);
    irqlA = KmAcquireLock(&a);

    EXPECT_EQ(KmViolationLockOrder, KmTakeViolation())
        << "the model failed to detect an AB/BA lock-order inversion";

    KmReleaseLock(&a, irqlA);
    KmReleaseLock(&b, irqlB);
}

TEST_F(KernelModelTest, ConsistentLockOrderIsNotFlagged)
{
    KM_LOCK a = {};
    KM_LOCK b = {};
    KM_LOCK c = {};

    KmInitializeLock(&a, "ordered-A");
    KmInitializeLock(&b, "ordered-B");
    KmInitializeLock(&c, "ordered-C");

    for (int i = 0; i < 50; ++i)
    {
        unsigned char irqlA = KmAcquireLock(&a);
        unsigned char irqlB = KmAcquireLock(&b);
        unsigned char irqlC = KmAcquireLock(&c);

        KmReleaseLock(&c, irqlC);
        KmReleaseLock(&b, irqlB);
        KmReleaseLock(&a, irqlA);
    }

    SUCCEED();
}

TEST_F(KernelModelTest, OutOfOrderReleaseKeepsTheStillHeldLock)
{
    EX_PUSH_LOCK a = {};
    EX_PUSH_LOCK b = {};
    EX_PUSH_LOCK c = {};

    ExInitializePushLock(&a);
    ExInitializePushLock(&b);
    ExInitializePushLock(&c);

    ExAcquirePushLockExclusive(&a);
    ExAcquirePushLockExclusive(&b);
    ExReleasePushLockExclusive(&a);

    ExAcquirePushLockExclusive(&c);
    ExReleasePushLockExclusive(&c);
    ExReleasePushLockExclusive(&b);

    ExAcquirePushLockExclusive(&c);

    KmExpectViolation(KmViolationLockOrder);
    ExAcquirePushLockExclusive(&b);

    EXPECT_EQ(KmViolationLockOrder, KmTakeViolation())
        << "the B -> C edge was recorded against A, which was no longer held";

    ExReleasePushLockExclusive(&b);
    ExReleasePushLockExclusive(&c);

    EXPECT_EQ(0, KmLocksHeld());
}

TEST_F(KernelModelTest, RecycledLockIdStartsWithNoOrderEdges)
{
    KM_LOCK a = {};
    KM_LOCK b = {};

    KmInitializeLock(&a, "recycle-A");
    KmInitializeLock(&b, "recycle-B");

    unsigned char irqlA = KmAcquireLock(&a);
    unsigned char irqlB = KmAcquireLock(&b);
    KmReleaseLock(&b, irqlB);
    KmReleaseLock(&a, irqlA);

    const int oldId = b.Id;
    KmInitializeLock(&b, "recycle-B2");
    ASSERT_EQ(oldId, b.Id) << "re-initialising did not recycle the id";

    irqlB = KmAcquireLock(&b);
    irqlA = KmAcquireLock(&a);
    KmReleaseLock(&a, irqlA);
    KmReleaseLock(&b, irqlB);

    irqlA = KmAcquireLock(&a);

    KmExpectViolation(KmViolationLockOrder);
    irqlB = KmAcquireLock(&b);

    EXPECT_EQ(KmViolationLockOrder, KmTakeViolation())
        << "an edge recorded after recycling was lost";

    KmReleaseLock(&b, irqlB);
    KmReleaseLock(&a, irqlA);
}

TEST_F(KernelModelTest, RecycledLockIdWithManyPartnersStartsWithNoOrderEdges)
{
    KM_LOCK hub = {};
    KM_LOCK spokes[48] = {};

    KmInitializeLock(&hub, "hub");

    for (KM_LOCK& spoke : spokes)
    {
        KmInitializeLock(&spoke, "spoke");
    }

    for (KM_LOCK& spoke : spokes)
    {
        unsigned char irqlHub = KmAcquireLock(&hub);
        unsigned char irqlSpoke = KmAcquireLock(&spoke);
        KmReleaseLock(&spoke, irqlSpoke);
        KmReleaseLock(&hub, irqlHub);
    }

    const int oldId = hub.Id;
    KmInitializeLock(&hub, "hub2");
    ASSERT_EQ(oldId, hub.Id) << "re-initialising did not recycle the id";

    for (KM_LOCK& spoke : spokes)
    {
        unsigned char irqlSpoke = KmAcquireLock(&spoke);
        unsigned char irqlHub = KmAcquireLock(&hub);
        KmReleaseLock(&hub, irqlHub);
        KmReleaseLock(&spoke, irqlSpoke);
    }

    unsigned char irqlHub = KmAcquireLock(&hub);

    KmExpectViolation(KmViolationLockOrder);
    unsigned char irqlSpoke = KmAcquireLock(&spokes[47]);

    EXPECT_EQ(KmViolationLockOrder, KmTakeViolation())
        << "an edge recorded after recycling was lost";

    KmReleaseLock(&spokes[47], irqlSpoke);
    KmReleaseLock(&hub, irqlHub);
}

TEST_F(KernelModelTest, FreeingABlockReleasesItsLockIds)
{
    KSPIN_LOCK* first = (KSPIN_LOCK*)ExAllocatePoolZero(NonPagedPoolNx, sizeof(KSPIN_LOCK), 'kcoL');
    KeInitializeSpinLock(first);
    const int id = first->Id;

    ExFreePool(first);

    KSPIN_LOCK* second = (KSPIN_LOCK*)ExAllocatePoolZero(NonPagedPoolNx, sizeof(KSPIN_LOCK), 'kcoL');
    KeInitializeSpinLock(second);

    EXPECT_NE(first, second);
    EXPECT_EQ(id, second->Id);

    ExFreePool(second);

    EX_PUSH_LOCK* third = (EX_PUSH_LOCK*)ExAllocatePoolZero(PagedPool, sizeof(EX_PUSH_LOCK), 'kcoL');
    ExInitializePushLock(third);

    EXPECT_EQ(id, third->Id);

    ExFreePool(third);

    EX_PUSH_LOCK* fourth = (EX_PUSH_LOCK*)ExAllocatePoolZero(PagedPool, sizeof(EX_PUSH_LOCK), 'kcoL');
    ExInitializePushLock(fourth);

    EXPECT_EQ(id, fourth->Id);

    ExFreePool(fourth);
}

TEST_F(KernelModelTest, ReinitialisingALockKeepsItsId)
{
    KM_LOCK spin = {};
    EX_PUSH_LOCK a = {};
    EX_PUSH_LOCK b = {};
    ERESOURCE resource = {};

    KmInitializeLock(&spin, "renew-spin");
    ExInitializePushLock(&a);
    ExInitializePushLock(&b);
    ASSERT_EQ(STATUS_SUCCESS, ExInitializeResourceLite(&resource));

    ExAcquirePushLockExclusive(&a);
    ExAcquirePushLockExclusive(&b);
    ExReleasePushLockExclusive(&b);
    ExReleasePushLockExclusive(&a);

    const int spinId = spin.Id;
    const int bId = b.Id;
    const int resourceId = resource.Id;

    KmInitializeLock(&spin, "renew-spin2");
    ExInitializePushLock(&b);
    ASSERT_EQ(STATUS_SUCCESS, ExInitializeResourceLite(&resource));

    EXPECT_EQ(spinId, spin.Id);
    EXPECT_EQ(bId, b.Id);
    EXPECT_EQ(resourceId, resource.Id);

    ExAcquirePushLockExclusive(&b);

    KmExpectViolation(KmViolationLockOrder);
    ExAcquirePushLockExclusive(&a);

    EXPECT_EQ(KmViolationNone, KmTakeViolation())
        << "the re-initialised lock kept the edge its id had before";

    ExReleasePushLockExclusive(&a);
    ExReleasePushLockExclusive(&b);

    ExDeleteResourceLite(&resource);
}

TEST_F(KernelModelTest, SpinLockRaisesAndRestoresIrql)
{
    KM_LOCK lock = {};
    KmInitializeLock(&lock, "irql-test");

    ASSERT_EQ(PASSIVE_LEVEL, KmGetIrql());

    unsigned char old = KmAcquireLock(&lock);

    EXPECT_EQ(DISPATCH_LEVEL, KmGetIrql()) << "a held spin lock must hold IRQL at DISPATCH";

    KmReleaseLock(&lock, old);

    EXPECT_EQ(PASSIVE_LEVEL, KmGetIrql()) << "IRQL was not restored on release";
}

TEST_F(KernelModelTest, PoolOverrunIsDetected)
{
    unsigned char* block = (unsigned char*)ExAllocatePoolUninitialized(NonPagedPoolNx, 16, 'tseT');
    ASSERT_NE(nullptr, block);

    block[16] = 0x41;

    KmExpectViolation(KmViolationPool);
    ExFreePool(block);

    EXPECT_EQ(KmViolationPool, KmTakeViolation()) << "the guard did not catch a one-byte overrun";
}

TEST_F(KernelModelTest, AnMdlBuiltOverPagedPoolIsDetected)
{
    PVOID block = ExAllocatePoolUninitialized(PagedPool, 16, 'tseT');
    ASSERT_NE(nullptr, block);

    PMDL mdl = IoAllocateMdl(block, 16, FALSE, FALSE, nullptr);
    ASSERT_NE(nullptr, mdl);

    KmExpectViolation(KmViolationPool);
    MmBuildMdlForNonPagedPool(mdl);

    EXPECT_EQ(KmViolationPool, KmTakeViolation());

    IoFreeMdl(mdl);
    ExFreePool(block);
}

TEST_F(KernelModelTest, DoubleFreeIsDetected)
{
    PVOID block = ExAllocatePoolZero(NonPagedPoolNx, 32, 'tseT');
    ASSERT_NE(nullptr, block);

    ExFreePool(block);

    KmExpectViolation(KmViolationPool);
    ExFreePool(block);

    EXPECT_EQ(KmViolationPool, KmTakeViolation());
}

TEST_F(KernelModelTest, LeakIsDetected)
{
    PVOID block = ExAllocatePoolZero(NonPagedPoolNx, 32, 'tseT');
    ASSERT_NE(nullptr, block);

    KmExpectViolation(KmViolationLifetime);
    KmAssertQuiescent("LeakIsDetected");

    EXPECT_EQ(KmViolationLifetime, KmTakeViolation()) << "quiescence check missed a leaked allocation";

    ExFreePool(block);
}

namespace
{
    int DpcRunCount = 0;
    unsigned char DpcObservedIrql = 0xFF;

    void CountingDpc(KM_DPC* Dpc, void* Context, void* Arg1, void* Arg2)
    {
        (void)Dpc; (void)Context; (void)Arg1; (void)Arg2;

        DpcRunCount++;
        DpcObservedIrql = KmGetIrql();
    }
}

TEST_F(KernelModelTest, DpcQueuesAtMostOnce)
{
    DpcRunCount = 0;

    KM_DPC dpc;
    KmInitializeDpc(&dpc, CountingDpc, nullptr);

    EXPECT_TRUE(KmInsertQueueDpc(&dpc, nullptr, nullptr));
    EXPECT_FALSE(KmInsertQueueDpc(&dpc, nullptr, nullptr)) << "a second queue of the same DPC must be refused";

    EXPECT_EQ(1, KmDrainDpcs());
    EXPECT_EQ(1, DpcRunCount);
}

TEST_F(KernelModelTest, DpcRunsAtDispatchLevel)
{
    DpcRunCount = 0;
    DpcObservedIrql = 0xFF;

    KM_DPC dpc;
    KmInitializeDpc(&dpc, CountingDpc, nullptr);

    ASSERT_EQ(PASSIVE_LEVEL, KmGetIrql());

    KmInsertQueueDpc(&dpc, nullptr, nullptr);
    KmDrainDpcs();

    EXPECT_EQ(DISPATCH_LEVEL, DpcObservedIrql);
    EXPECT_EQ(PASSIVE_LEVEL, KmGetIrql()) << "IRQL was not restored after the DPC";
}

TEST_F(KernelModelTest, TimerFiresExactlyAtItsDueTime)
{
    DpcRunCount = 0;

    KM_DPC dpc;
    KM_TIMER timer;

    KmInitializeDpc(&dpc, CountingDpc, nullptr);
    KmInitializeTimer(&timer);

    KmSetTimer(&timer, -1000LL * 10000LL, &dpc);

    EXPECT_EQ(0, KmAdvanceTime(999));
    EXPECT_EQ(0, DpcRunCount) << "timer fired early";

    EXPECT_EQ(1, KmAdvanceTime(1));
    EXPECT_EQ(1, DpcRunCount);
}

TEST_F(KernelModelTest, CancelledTimerNeverFires)
{
    DpcRunCount = 0;

    KM_DPC dpc;
    KM_TIMER timer;

    KmInitializeDpc(&dpc, CountingDpc, nullptr);
    KmInitializeTimer(&timer);

    KmSetTimer(&timer, -1000LL * 10000LL, &dpc);

    EXPECT_TRUE(KmCancelTimer(&timer)) << "cancel must report the timer was still armed";
    EXPECT_EQ(0, KmAdvanceTime(10000));
    EXPECT_EQ(0, DpcRunCount);

    EXPECT_FALSE(KmCancelTimer(&timer));
}

}
