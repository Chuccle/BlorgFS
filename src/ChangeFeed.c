#include "Driver.h"

#define CHANGE_FEED_PRECISE_STRUCTURAL_MAX 64u

#define CHANGE_FEED_BACKOFF_MIN_MS 1000u
#define CHANGE_FEED_BACKOFF_MAX_MS 30000u

#define CHANGE_FEED_MS_TO_100NS(ms) (C_CAST(LONG64, ms) * 10LL * 1000LL)

typedef struct _CHANGE_FEED_STATE
{
    HANDLE         Thread;
    PDEVICE_OBJECT Volume;
    KEVENT         Stop;
    KEVENT         Done;
    ULONG64        Epoch;
    ULONG64        Since;
    PCHANGE_BATCH  Batch;
    NTSTATUS       Status;
    ULONG          BackoffMs;
} CHANGE_FEED_STATE;

static CHANGE_FEED_STATE ChangeFeed;

static VOID ChangeFeedNotify(const CHANGE_BATCH* Batch)
{
    if (!ChangeFeed.Volume)
    {
        return;
    }

    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(ChangeFeed.Volume);

    for (SIZE_T i = 0; i < Batch->Count; ++i)
    {
        const CHANGE_ENTRY* entry = &Batch->Entries[i];
        UNICODE_STRING name;

        if (!BlorgSplitPath(&entry->Path, NULL, &name))
        {
            continue;
        }

        ULONG filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
        ULONG action = FILE_ACTION_ADDED;

        if (ChangeModified == entry->Kind)
        {
            filter = FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
            action = FILE_ACTION_MODIFIED;
        }
        else if (ChangeRemoved == entry->Kind)
        {
            action = FILE_ACTION_REMOVED;
        }

        FsRtlNotifyFullReportChange(
            devExt->NotifySync,
            &devExt->NotifyList,
            C_CAST(PSTRING, &entry->Path),
            C_CAST(USHORT, entry->Path.Length - name.Length),
            NULL,
            NULL,
            filter,
            action,
            NULL);
    }
}

// The package keeps no sign of a loss for a handle between two watches, so its
// next watch compares counts.
static VOID ChangeFeedNotifyLoss(VOID)
{
    if (!ChangeFeed.Volume)
    {
        return;
    }

    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(ChangeFeed.Volume);

    ExAcquirePushLockExclusive(&devExt->NotifyLock);
    devExt->NotifyLosses++;
    FsRtlNotifyCleanupAll(devExt->NotifySync, &devExt->NotifyList);
    ExReleasePushLockExclusive(&devExt->NotifyLock);
}

static VOID ChangeFeedApply(const CHANGE_BATCH* Batch)
{
    SIZE_T structural = 0;

    for (SIZE_T i = 0; i < Batch->Count; ++i)
    {
        if (ChangeModified != Batch->Entries[i].Kind)
        {
            structural++;
        }
    }

    if (structural > CHANGE_FEED_PRECISE_STRUCTURAL_MAX)
    {
        BLORGFS_STAT_INC(ChangeFeedFlushes);
        BlorgPathCacheInvalidateAll();
    }
    else
    {
        for (SIZE_T i = 0; i < Batch->Count; ++i)
        {
            const CHANGE_ENTRY* entry = &Batch->Entries[i];

            if (ChangeModified == entry->Kind)
            {
                BlorgPathCacheInvalidate(&entry->Path);
            }
            else
            {
                BlorgPathCacheInvalidatePrefix(&entry->Path);
            }
        }
    }

    BLORGFS_STAT_ADD(ChangeFeedPaths, Batch->Count);

    ChangeFeedNotify(Batch);
}

VOID BlorgChangeFeedReceive(NTSTATUS Status, _In_opt_ PCHANGE_BATCH Batch)
{
    if (!NT_SUCCESS(Status) || !Batch)
    {
        BLORGFS_STAT_INC(ChangeFeedFailures);
        BlorgFreeChangeBatch(Batch);

        ChangeFeed.Epoch = 0;
        ChangeFeed.Since = 0;
        BlorgPathCacheFollowFeed(FALSE);
        return;
    }

    FsRtlEnterFileSystem();

    if (Batch->Reset || Batch->Epoch != ChangeFeed.Epoch)
    {
        BLORGFS_STAT_INC(ChangeFeedResets);
        BlorgPathCacheFollowFeed(TRUE);

        if (Batch->Epoch != ChangeFeed.Epoch)
        {
            ChangeFeedNotifyLoss();
        }
    }
    else
    {
        ChangeFeedApply(Batch);
    }

    FsRtlExitFileSystem();

    ChangeFeed.Epoch = Batch->Epoch;
    ChangeFeed.Since = Batch->Generation;

    BlorgFreeChangeBatch(Batch);
}

static VOID ChangeFeedOnAnswer(NTSTATUS Status, PCHANGE_BATCH Batch, PVOID CallerContext)
{
    UNREFERENCED_PARAMETER(CallerContext);

    ChangeFeed.Status = Status;
    ChangeFeed.Batch = Batch;

    KeSetEvent(&ChangeFeed.Done, IO_NO_INCREMENT, FALSE);
}

// A poll in flight is waited for, never abandoned: its completion writes this
// file's state.
ULONG BlorgChangeFeedPoll(VOID)
{
    KeClearEvent(&ChangeFeed.Done);
    ChangeFeed.Batch = NULL;

    BLORGFS_STAT_INC(ChangeFeedPolls);

    NTSTATUS status = BlorgHttpGetChanges(ChangeFeed.Epoch, ChangeFeed.Since, ChangeFeedOnAnswer, NULL);

    if (STATUS_PENDING == status)
    {
        KeWaitForSingleObject(&ChangeFeed.Done, Executive, KernelMode, FALSE, NULL);
        status = ChangeFeed.Status;
    }

    BlorgChangeFeedReceive(status, ChangeFeed.Batch);
    ChangeFeed.Batch = NULL;

    if (NT_SUCCESS(status))
    {
        ChangeFeed.BackoffMs = 0;
        return 0;
    }

    ULONG doubled = ChangeFeed.BackoffMs * 2;

    ChangeFeed.BackoffMs = (0 == ChangeFeed.BackoffMs)
        ? CHANGE_FEED_BACKOFF_MIN_MS
        : ((doubled > CHANGE_FEED_BACKOFF_MAX_MS) ? CHANGE_FEED_BACKOFF_MAX_MS : doubled);

    return ChangeFeed.BackoffMs;
}

static VOID ChangeFeedThread(_In_ PVOID StartContext)
{
    UNREFERENCED_PARAMETER(StartContext);

    LARGE_INTEGER backoff;
    backoff.QuadPart = 0;

    while (STATUS_TIMEOUT == KeWaitForSingleObject(&ChangeFeed.Stop, Executive, KernelMode, FALSE, &backoff))
    {
        backoff.QuadPart = -CHANGE_FEED_MS_TO_100NS(BlorgChangeFeedPoll());
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

// A kernel handle: System waits on it at unload, not the mounting process.
VOID BlorgChangeFeedStart(PDEVICE_OBJECT VolumeDeviceObject)
{
    if (!global.ChangeFeed || ChangeFeed.Thread)
    {
        return;
    }

    ChangeFeed.Volume = VolumeDeviceObject;
    ChangeFeed.Epoch = 0;
    ChangeFeed.Since = 0;
    ChangeFeed.BackoffMs = 0;

    KeInitializeEvent(&ChangeFeed.Stop, NotificationEvent, FALSE);
    KeInitializeEvent(&ChangeFeed.Done, NotificationEvent, FALSE);

    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    NTSTATUS result = PsCreateSystemThread(&ChangeFeed.Thread, DELETE | SYNCHRONIZE, &attributes, NULL, NULL, ChangeFeedThread, NULL);

    if (!NT_SUCCESS(result))
    {
        ChangeFeed.Thread = NULL;
        ChangeFeed.Volume = NULL;
    }
}

VOID BlorgChangeFeedStop(VOID)
{
    if (ChangeFeed.Thread)
    {
        KeSetEvent(&ChangeFeed.Stop, IO_NO_INCREMENT, FALSE);

        PVOID thread;

        if (NT_SUCCESS(ObReferenceObjectByHandle(ChangeFeed.Thread, SYNCHRONIZE, *PsThreadType, KernelMode, &thread, NULL)))
        {
            KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(thread);
        }

        ZwClose(ChangeFeed.Thread);
        ChangeFeed.Thread = NULL;
    }

    ChangeFeed.Volume = NULL;

    BlorgPathCacheFollowFeed(FALSE);
}
