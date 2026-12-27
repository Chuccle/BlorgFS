#include "Driver.h"

#define FSP_THREAD_COUNT 16
#define FSP_THREAD_COUNT_MIN 8

NTSTATUS BlorgVolumeCreate(PIRP Irp, PIO_STACK_LOCATION IrpSp, PDEVICE_OBJECT VolumeDeviceObject);
NTSTATUS BlorgVolumeDirectoryControl(PIRP Irp, PIO_STACK_LOCATION IrpSp);
NTSTATUS BlorgFspRead(PIRP Irp, PIO_STACK_LOCATION IrpSp);

typedef struct _FSP_QUEUE_STATE
{
    HANDLE           ThreadHandle[FSP_THREAD_COUNT];
    IO_CSQ           Csq;
    KEVENT           TerminationEvent;
    KEVENT           WorkEvent;
    LIST_ENTRY       IrpQueue;
    KSPIN_LOCK       IrpQueueSpinLock;
    LONG             ThreadsActive;
    ULONG            ThreadCount;
} FSP_QUEUE_STATE;

static FSP_QUEUE_STATE FspQueue;

static VOID FspCsqInsertIrp(IO_CSQ* Csq, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Csq);
    InsertTailList(&FspQueue.IrpQueue, &Irp->Tail.Overlay.ListEntry);
}

static VOID FspCsqRemoveIrp(IO_CSQ* Csq, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Csq);
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
}

static PIRP FspCsqPeekNextIrp(IO_CSQ* Csq, PIRP Irp, PVOID PeekContext)
{
    UNREFERENCED_PARAMETER(Csq);
    UNREFERENCED_PARAMETER(PeekContext);

    PLIST_ENTRY nextEntry;

    if (!Irp)
    {
        nextEntry = FspQueue.IrpQueue.Flink;
    }
    else
    {
        nextEntry = Irp->Tail.Overlay.ListEntry.Flink;
    }

    if (nextEntry != &FspQueue.IrpQueue)
    {
        return CONTAINING_RECORD(nextEntry, IRP, Tail.Overlay.ListEntry);
    }
    else
    {
        return NULL;
    }
}

_IRQL_raises_(DISPATCH_LEVEL)
static VOID FspCsqAcquireLock(IO_CSQ* Csq, _At_(*Irql, _IRQL_saves_) PKIRQL Irql)
{
    UNREFERENCED_PARAMETER(Csq);
    KeAcquireSpinLock(&FspQueue.IrpQueueSpinLock, Irql);
}

_IRQL_requires_(DISPATCH_LEVEL)
static VOID FspCsqReleaseLock(IO_CSQ* Csq, _IRQL_restores_ KIRQL Irql)
{
    UNREFERENCED_PARAMETER(Csq);
    KeReleaseSpinLock(&FspQueue.IrpQueueSpinLock, Irql);
}

static VOID FspDiscardPendingIrpContext(PIRP Irp)
{
    if (!FlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_NET_DONE))
    {
        return;
    }

    BlorgClearIrpContextFlag(Irp, IRP_CONTEXT_FLAG_NET_DONE);

    PVOID stash = Irp->Tail.Overlay.DriverContext[1];

    if (stash)
    {
        ExFreePool(stash);
        Irp->Tail.Overlay.DriverContext[1] = NULL;
    }
}

static VOID FspCompleteRequest(PIRP Irp, NTSTATUS Status, CCHAR PriorityBoost)
{
    if (IRP_MJ_CREATE == IoGetCurrentIrpStackLocation(Irp)->MajorFunction)
    {
        BlorgCountCreate(Status);
    }

    BlorgCompleteRequest(Irp, Status, PriorityBoost);
}

static VOID FspCsqCompleteCanceledIrp(IO_CSQ* Csq, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Csq);

    FspDiscardPendingIrpContext(Irp);

    FspCompleteRequest(Irp, STATUS_CANCELLED, IO_NO_INCREMENT);
}

VOID BlorgFspDispatch(_In_ PVOID StartContext)
{
    UNREFERENCED_PARAMETER(StartContext);

    KeSetBasePriorityThread(KeGetCurrentThread(), -1);

    while (TRUE)
    {
        PVOID waitObjectArray[2] = { &FspQueue.WorkEvent, &FspQueue.TerminationEvent };

        if (STATUS_WAIT_1 == KeWaitForMultipleObjects(2,
            waitObjectArray,
            WaitAny,
            Executive,
            KernelMode,
            FALSE,
            NULL,
            NULL))
        {
            break;
        }

        PIRP irp = IoCsqRemoveNextIrp(&FspQueue.Csq, NULL);

        if (irp)
        {
            BLORGFS_STAT_INC(FspDispatches);
        }

        while (irp)
        {
            NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

            ULONG_PTR flags = C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[0]);

            SetFlag(flags, IRP_CONTEXT_FLAG_WAIT | IRP_CONTEXT_FLAG_IN_FSP);

            irp->Tail.Overlay.DriverContext[0] = C_CAST(PVOID, flags);

            PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(irp);

            BLORGFS_PRINT("BlorgFspDispatch: Irp = %p\n", irp);

            if (FlagOn(C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_RECURSIVE_CALL))
            {
                IoSetTopLevelIrp(C_CAST(PIRP, FSRTL_FSP_TOP_LEVEL_IRP));
            }
            else
            {
                IoSetTopLevelIrp(irp);
            }

            switch (irpSp->MajorFunction)
            {
                case IRP_MJ_CREATE:
                {
                    result = BlorgVolumeCreate(irp, irpSp, irpSp->DeviceObject);
                    break;
                }
                case IRP_MJ_READ:
                {
                    irp->Tail.Overlay.DriverContext[3] = irp->Tail.Overlay.DriverContext[1];
                    irp->Tail.Overlay.DriverContext[1] = NULL;

                    result = BlorgFspRead(irp, irpSp);
                    break;
                }
                case IRP_MJ_DIRECTORY_CONTROL:
                {
                    result = BlorgVolumeDirectoryControl(irp, irpSp);
                    break;
                }
                default:
                {
                    break;
                }
            }

            if (STATUS_PENDING != result)
            {
                FspCompleteRequest(irp, result, IO_DISK_INCREMENT);
            }

            IoSetTopLevelIrp(NULL);

            irp = IoCsqRemoveNextIrp(&FspQueue.Csq, NULL);

            if (irp)
            {
                BLORGFS_STAT_INC(FspDispatches);
            }
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID FspAddToWorkQueue(
    PIRP Irp
)
{
    NT_ASSERT(NULL != IoGetCurrentIrpStackLocation(Irp)->FileObject);

    if (IRP_MJ_READ == IoGetCurrentIrpStackLocation(Irp)->MajorFunction)
    {
        Irp->Tail.Overlay.DriverContext[1] = Irp->Tail.Overlay.DriverContext[3];
    }

    IoCsqInsertIrp(&FspQueue.Csq, Irp, NULL);
    KeSetEvent(&FspQueue.WorkEvent, EVENT_INCREMENT, FALSE);

    BLORGFS_STAT_INC(FspPosts);
}

NTSTATUS BlorgPrePostIrp(
    PVOID Context,
    PIRP Irp
)
{
    UNREFERENCED_PARAMETER(Context);

    if (!Irp)
    {
        return STATUS_SUCCESS;
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);

    switch (irpSp->MajorFunction)
    {
        case IRP_MJ_READ:
        case IRP_MJ_WRITE:
        {
            if (!FlagOn(irpSp->MinorFunction, IRP_MN_MDL))
            {
                return BlorgLockUserBuffer(Irp,
                    (IRP_MJ_READ == irpSp->MajorFunction) ?
                    IoWriteAccess : IoReadAccess,
                    (IRP_MJ_READ == irpSp->MajorFunction) ?
                    irpSp->Parameters.Read.Length : irpSp->Parameters.Write.Length);
            }
            break;
        }
        case IRP_MJ_DIRECTORY_CONTROL:
        {
            if (IRP_MN_QUERY_DIRECTORY == irpSp->MinorFunction)
            {
                return BlorgLockUserBuffer(Irp,
                    IoWriteAccess,
                    irpSp->Parameters.QueryDirectory.Length);
            }
            break;
        }
        case IRP_MJ_QUERY_EA:
        {
            return BlorgLockUserBuffer(Irp,
                IoWriteAccess,
                irpSp->Parameters.QueryEa.Length);
        }
        case IRP_MJ_SET_EA:
        {
            return BlorgLockUserBuffer(Irp,
                IoReadAccess,
                irpSp->Parameters.SetEa.Length);
        }
        default:
        {
            break;
        }
    }

    return STATUS_SUCCESS;
}

VOID BlorgOplockPrePostIrp(PVOID Context, PIRP Irp)
{
    BlorgPrePostIrp(Context, Irp);

    if (Irp)
    {
        IoMarkIrpPending(Irp);
    }
}

NTSTATUS BlorgFsdPostRequest(
    PIRP Irp,
    PIO_STACK_LOCATION IrpSp
)
{
    NT_ASSERT(ARGUMENT_PRESENT(Irp));
    UNREFERENCED_PARAMETER(IrpSp);

    if (!ReadAcquire(&FspQueue.ThreadsActive))
    {
        return STATUS_DEVICE_REMOVED;
    }

    NTSTATUS prePostStatus = BlorgPrePostIrp(NULL, Irp);

    if (!NT_SUCCESS(prePostStatus))
    {
        return prePostStatus;
    }

    FspAddToWorkQueue(Irp);

    return STATUS_PENDING;
}

NTSTATUS BlorgFsdRequeueRequest(
    PIRP Irp
)
{
    NT_ASSERT(ARGUMENT_PRESENT(Irp));

    if (!ReadAcquire(&FspQueue.ThreadsActive))
    {
        return STATUS_DEVICE_REMOVED;
    }

    FspAddToWorkQueue(Irp);

    return STATUS_PENDING;
}

VOID BlorgOplockComplete(PVOID Context, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Context);

    if (STATUS_SUCCESS == Irp->IoStatus.Status && ReadAcquire(&FspQueue.ThreadsActive))
    {
        FspAddToWorkQueue(Irp);
        return;
    }

    NTSTATUS result = NT_SUCCESS(Irp->IoStatus.Status) ? STATUS_DEVICE_REMOVED : Irp->IoStatus.Status;

    FspCompleteRequest(Irp, result, IO_DISK_INCREMENT);
}

static VOID FspStopWorkQueueThreads(ULONG ThreadCount)
{
    if (!InterlockedCompareExchange(&FspQueue.ThreadsActive, FALSE, TRUE))
    {
        return;
    }

    KeSetEvent(&FspQueue.TerminationEvent, EVENT_INCREMENT, FALSE);

    for (ULONG i = 0; i < ThreadCount; ++i)
    {
        PVOID thread;

        if (NT_SUCCESS(ObReferenceObjectByHandle(FspQueue.ThreadHandle[i], SYNCHRONIZE, *PsThreadType, KernelMode, &thread, NULL)))
        {
            KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(thread);
        }

        ZwClose(FspQueue.ThreadHandle[i]);
        FspQueue.ThreadHandle[i] = NULL;
    }
}

NTSTATUS BlorgCreateWorkQueue(VOID)
{
    if (InterlockedCompareExchange(&FspQueue.ThreadsActive, TRUE, FALSE))
    {
        return STATUS_SUCCESS;
    }

    KeInitializeSpinLock(&FspQueue.IrpQueueSpinLock);
    InitializeListHead(&FspQueue.IrpQueue);

    KeInitializeEvent(&FspQueue.WorkEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&FspQueue.TerminationEvent, NotificationEvent, FALSE);

    NTSTATUS result = IoCsqInitialize(&FspQueue.Csq,
        FspCsqInsertIrp,
        FspCsqRemoveIrp,
        FspCsqPeekNextIrp,
        FspCsqAcquireLock,
        FspCsqReleaseLock,
        FspCsqCompleteCanceledIrp);

    if (!NT_SUCCESS(result))
    {
        InterlockedExchange(&FspQueue.ThreadsActive, FALSE);
        return result;
    }

    ULONG threadCount = 4 * KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);

    if (threadCount < FSP_THREAD_COUNT_MIN)
    {
        threadCount = FSP_THREAD_COUNT_MIN;
    }

    if (threadCount > FSP_THREAD_COUNT)
    {
        threadCount = FSP_THREAD_COUNT;
    }

    FspQueue.ThreadCount = threadCount;

    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    for (ULONG i = 0; i < threadCount; ++i)
    {
        result = PsCreateSystemThread(&FspQueue.ThreadHandle[i], DELETE | SYNCHRONIZE, &attributes, NULL, NULL, BlorgFspDispatch, NULL);

        if (!NT_SUCCESS(result))
        {
            BLORGFS_PRINT("BlorgCreateWorkQueue: PsCreateSystemThread failed for worker %lu: %8lx\n", i, result);
            FspStopWorkQueueThreads(i);
            return result;
        }
    }

    return STATUS_SUCCESS;
}

VOID BlorgDestroyWorkQueue(VOID)
{
    FspStopWorkQueueThreads(FspQueue.ThreadCount);

    PIRP irp = IoCsqRemoveNextIrp(&FspQueue.Csq, NULL);

    if (irp)
    {
        BLORGFS_STAT_INC(FspDispatches);
    }

    while (irp)
    {
        FspDiscardPendingIrpContext(irp);

        FspCompleteRequest(irp, STATUS_CANCELLED, IO_NO_INCREMENT);
        irp = IoCsqRemoveNextIrp(&FspQueue.Csq, NULL);

        if (irp)
        {
            BLORGFS_STAT_INC(FspDispatches);
        }
    }
}
