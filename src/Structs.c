#include "Driver.h"

static ULONG NodeTableBucketIndexFor(const UNICODE_STRING* Path);

static VOID NodeDeferReapIfIdleLocked(PCOMMON_CONTEXT Node);

static VOID NodeChildUnlink(PCOMMON_CONTEXT Node);

_Success_(return >= 0)
NTSTATUS BlorgCreateFCB(_Outptr_result_nullonfailure_ FCB** Fcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject, ULONGLONG Size)
{
    *Fcb = NULL;

    PNPAGED_LOOKASIDE_LIST nonPagedLookaside = &BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList;
    PNON_PAGED_NODE nonPaged = ExAllocateFromNPagedLookasideList(nonPagedLookaside);

    if (!nonPaged)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(nonPaged, nonPagedLookaside->L.Size);

    PFCB fcb = ExAllocateFromPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList);

    if (!fcb)
    {
        ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(fcb, sizeof(FCB));

    if (Name && (0 < Name->Length))
    {
        PWCHAR nameBuffer = ExAllocatePoolZero(PagedPool, Name->Length, 'FCB');

        if (!nameBuffer)
        {
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList, fcb);
            ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(nameBuffer, Name->Buffer, Name->Length);

        fcb->FullPath.Buffer = nameBuffer;
        fcb->FullPath.Length = Name->Length;
        fcb->FullPath.MaximumLength = Name->Length;
    }

    NTSTATUS result = ExInitializeResourceLite(&nonPaged->HdrResource);

    if (!NT_SUCCESS(result))
    {
        if (fcb->FullPath.Buffer)
        {
            ExFreePool(fcb->FullPath.Buffer);
        }
        ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList, fcb);
        ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
        return result;
    }

    result = ExInitializeResourceLite(&nonPaged->HdrPagingIoResource);

    if (!NT_SUCCESS(result))
    {
        ExDeleteResourceLite(&nonPaged->HdrResource);
        if (fcb->FullPath.Buffer)
        {
            ExFreePool(fcb->FullPath.Buffer);
        }
        ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList, fcb);
        ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
        return result;
    }

    ExInitializeFastMutex(&nonPaged->HdrFastMutex);

    FsRtlInitializeFileLock(&fcb->FileLock, NULL, NULL);

    FsRtlInitializeOplock(&fcb->Header.Oplock);

    FsRtlSetupAdvancedHeader(&fcb->Header, &nonPaged->HdrFastMutex);

    fcb->Header.NodeTypeCode = NodeType;
    fcb->Header.NodeByteSize = sizeof(FCB);
    fcb->Header.FileSize.QuadPart = fcb->Header.AllocationSize.QuadPart = fcb->Header.ValidDataLength.QuadPart = Size;
    fcb->Header.IsFastIoPossible = FastIoIsQuestionable;
    fcb->Header.ValidDataLength.QuadPart = MAXLONGLONG;
    fcb->Header.Resource = &nonPaged->HdrResource;
    fcb->Header.PagingIoResource = &nonPaged->HdrPagingIoResource;

    fcb->NonPaged = nonPaged;
    fcb->VolumeDeviceObject = C_CAST(PDEVICE_OBJECT, VolumeDeviceObject);
    fcb->TableBucketIndex = NodeTableBucketIndexFor(&fcb->FullPath);

    *Fcb = fcb;

    return STATUS_SUCCESS;
}

_Success_(return >= 0)
NTSTATUS BlorgCreateDCB(_Outptr_result_nullonfailure_ DCB** Dcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject)
{
    *Dcb = NULL;

    PNPAGED_LOOKASIDE_LIST nonPagedLookaside = &BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList;
    PNON_PAGED_NODE nonPaged = ExAllocateFromNPagedLookasideList(nonPagedLookaside);

    if (!nonPaged)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(nonPaged, nonPagedLookaside->L.Size);

    PDCB dcb = ExAllocateFromPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList);

    if (!dcb)
    {
        ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(dcb, sizeof(DCB));

    InitializeListHead(&dcb->ChildrenList);

    PWCHAR nameBuffer = ExAllocatePoolUninitialized(PagedPool, Name->Length, 'DCB');

    if (!nameBuffer)
    {
        ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList, dcb);
        ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(nameBuffer, Name->Buffer, Name->Length);

    dcb->FullPath.Buffer = nameBuffer;
    dcb->FullPath.Length = Name->Length;
    dcb->FullPath.MaximumLength = Name->Length;

    NTSTATUS result = ExInitializeResourceLite(&nonPaged->HdrResource);

    if (!NT_SUCCESS(result))
    {
        if (dcb->FullPath.Buffer)
        {
            ExFreePool(dcb->FullPath.Buffer);
        }
        ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList, dcb);
        ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
        return result;
    }

    result = ExInitializeResourceLite(&nonPaged->HdrPagingIoResource);

    if (!NT_SUCCESS(result))
    {
        ExDeleteResourceLite(&nonPaged->HdrResource);
        if (dcb->FullPath.Buffer)
        {
            ExFreePool(dcb->FullPath.Buffer);
        }
        ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList, dcb);
        ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, nonPaged);
        return result;
    }

    ExInitializeFastMutex(&nonPaged->HdrFastMutex);

    FsRtlInitializeOplock(&dcb->Header.Oplock);

    FsRtlSetupAdvancedHeader(&dcb->Header, &nonPaged->HdrFastMutex);

    dcb->Header.NodeTypeCode = NodeType;
    dcb->Header.NodeByteSize = sizeof(DCB);
    dcb->Header.IsFastIoPossible = FastIoIsQuestionable;
    dcb->Header.ValidDataLength.QuadPart = MAXLONGLONG;
    dcb->Header.Resource = &nonPaged->HdrResource;
    dcb->Header.PagingIoResource = &nonPaged->HdrPagingIoResource;

    dcb->NonPaged = nonPaged;
    dcb->VolumeDeviceObject = C_CAST(PDEVICE_OBJECT, VolumeDeviceObject);
    dcb->TableBucketIndex = NodeTableBucketIndexFor(&dcb->FullPath);

    *Dcb = dcb;

    return STATUS_SUCCESS;
}

_Success_(return >= 0)
NTSTATUS BlorgCreateCCB(_Outptr_result_nullonfailure_ CCB** Ccb, const DEVICE_OBJECT* VolumeDeviceObject)
{
    *Ccb = NULL;

    PCCB ccb = ExAllocateFromPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->CcbLookasideList);

    if (!ccb)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(ccb, sizeof(CCB));

    ccb->NodeTypeCode = BLORGFS_CCB_SIGNATURE;
    ccb->NodeByteSize = sizeof(CCB);
    ccb->SearchPattern.Buffer = NULL;

    *Ccb = ccb;

    return STATUS_SUCCESS;
}

#define DEALLOCATE_COMMON_CONTEXT(ctx)                                                                                               \
do                                                                                                                                   \
{                                                                                                                                    \
    PCOMMON_CONTEXT commonContext = ctx;                                                                                             \
    FsRtlTeardownPerStreamContexts(&commonContext->Header);                                                                          \
    ExDeleteResourceLite(&commonContext->NonPaged->HdrPagingIoResource);                                                             \
    ExDeleteResourceLite(&commonContext->NonPaged->HdrResource);                                                                     \
    ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, commonContext->NonPaged);  \
}                                                                                                                                    \
while(0)

VOID BlorgFreeFileContext(PVOID Context, const DEVICE_OBJECT* VolumeDeviceObject)
{
    switch (GET_NODE_TYPE(Context))
    {
        case BLORGFS_FCB_SIGNATURE:
        {
            PFCB fcb = Context;
            FsRtlUninitializeFileLock(&fcb->FileLock);
            FsRtlUninitializeOplock(&fcb->Header.Oplock);
            DEALLOCATE_COMMON_CONTEXT(Context);
            NodeChildUnlink(C_CAST(PCOMMON_CONTEXT, fcb));
            ExFreePool(fcb->FullPath.Buffer);
            RemoveEntryList(&(fcb->Links));
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList, fcb);
            break;
        }
        case BLORGFS_DCB_SIGNATURE:
        {
            PDCB dcb = Context;
            FsRtlUninitializeOplock(&dcb->Header.Oplock);
            DEALLOCATE_COMMON_CONTEXT(Context);
            NodeChildUnlink(C_CAST(PCOMMON_CONTEXT, dcb));
            ExFreePool(dcb->FullPath.Buffer);
            RemoveEntryList(&(dcb->Links));
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList, dcb);
            break;
        }
        case BLORGFS_VCB_SIGNATURE:
        {
            PVCB vcb = Context;
            FsRtlUninitializeFileLock(&vcb->FileLock);
            FsRtlUninitializeOplock(&vcb->Header.Oplock);
            DEALLOCATE_COMMON_CONTEXT(Context);
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList, vcb);
            break;
        }
        case BLORGFS_ROOT_DCB_SIGNATURE:
        {
            PDCB dcb = Context;
            FsRtlUninitializeOplock(&dcb->Header.Oplock);
            DEALLOCATE_COMMON_CONTEXT(Context);
            ExFreePool(dcb->FullPath.Buffer);
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList, dcb);
            break;
        }
        case BLORGFS_CCB_SIGNATURE:
        {
            PCCB ccb = Context;
            if (ccb->SearchPattern.Buffer)
            {
                RtlFreeUnicodeString(&ccb->SearchPattern);
                RtlZeroMemory(&ccb->SearchPattern, sizeof(UNICODE_STRING));
            }
            BlorgReleaseDirectoryInfo(ccb->Entries);
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->CcbLookasideList, ccb);
            break;
        }
    }
}

#define NODE_TABLE_BUCKET_BITS 8u
#define NODE_TABLE_BUCKETS     (1u << NODE_TABLE_BUCKET_BITS)

typedef struct DECLSPEC_ALIGN(CACHE_LINE_SIZE) _NODE_TABLE_BUCKET
{
    EX_PUSH_LOCK Lock;
    LIST_ENTRY   List;
    UCHAR        Reserved[40];
} NODE_TABLE_BUCKET;

C_ASSERT(sizeof(EX_PUSH_LOCK) != sizeof(PVOID) ||
         CACHE_LINE_SIZE == sizeof(NODE_TABLE_BUCKET));

typedef struct _NODE_REAP_STATE
{
    EX_PUSH_LOCK      Lock;
    SINGLE_LIST_ENTRY List;
    PIO_WORKITEM      WorkItem;

    LONG              Queued;

    LONG              ShuttingDown;
} NODE_REAP_STATE;

static NODE_TABLE_BUCKET NodeTable[NODE_TABLE_BUCKETS];
static NODE_REAP_STATE NodeReap;

static IO_WORKITEM_ROUTINE NodeReapWorker;

// Mixed: the low six bits of x65599 are only an alternating sum.
ULONG BlorgHashPath(const UNICODE_STRING* Path)
{
    ULONG hash = 0;

    if (!NT_SUCCESS(RtlHashUnicodeString(Path, TRUE, HASH_STRING_ALGORITHM_DEFAULT, &hash)))
    {
        for (USHORT i = 0; i < Path->Length / sizeof(WCHAR); i++)
        {
            hash = (hash * 131u) + RtlUpcaseUnicodeChar(Path->Buffer[i]);
        }
    }

    return hash * 0x9E3779B1u;
}

static ULONG NodeTableBucketIndexFor(const UNICODE_STRING* Path)
{
    return BlorgHashPath(Path) >> (32u - NODE_TABLE_BUCKET_BITS);
}

static VOID NodeReapKick(VOID)
{
    ExAcquirePushLockExclusive(&NodeReap.Lock);

    if (NodeReap.Queued)
    {
        ExReleasePushLockExclusive(&NodeReap.Lock);
        return;
    }

    if (ReadNoFence(&NodeReap.ShuttingDown))
    {
        ExReleasePushLockExclusive(&NodeReap.Lock);
        return;
    }

    NodeReap.Queued = TRUE;

    ExReleasePushLockExclusive(&NodeReap.Lock);

    IoQueueWorkItem(NodeReap.WorkItem, NodeReapWorker, DelayedWorkQueue, NULL);
}

VOID BlorgNodeDeferReap(PCOMMON_CONTEXT Node)
{
    if (InterlockedCompareExchangeNoFence(&Node->OnReapList, TRUE, FALSE))
    {
        return;
    }

    ExAcquirePushLockExclusive(&NodeReap.Lock);
    PushEntryList(&NodeReap.List, &Node->ReapLink);
    ExReleasePushLockExclusive(&NodeReap.Lock);

    NodeReapKick();
}

VOID BlorgNodeDeferReapIfIdle(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];

    ExAcquirePushLockShared(&bucket->Lock);
    NodeDeferReapIfIdleLocked(Node);
    ExReleasePushLockShared(&bucket->Lock);
}

static VOID NodeDeferReapIfIdleLocked(PCOMMON_CONTEXT Node)
{
    if (0 == ReadNoFence64(&Node->RefCount) && 0 == ReadNoFence(&Node->PinCount))
    {
        BlorgNodeDeferReap(Node);
    }
}

static BOOLEAN NodeTableTryRetire(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];
    BOOLEAN retired = FALSE;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&bucket->Lock);

    if (0 == ReadNoFence64(&Node->RefCount) &&
        0 == ReadNoFence(&Node->PinCount) &&
        !InterlockedCompareExchangeNoFence(&Node->OnReapList, TRUE, FALSE))
    {
        if (Node->TableLink.Flink)
        {
            RemoveEntryList(&Node->TableLink);
            Node->TableLink.Flink = NULL;
        }

        retired = TRUE;
    }

    ExReleasePushLockExclusive(&bucket->Lock);
    KeLeaveCriticalRegion();

    return retired;
}

VOID BlorgNodeTablePublish(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];
    ExAcquirePushLockExclusive(&bucket->Lock);

    if (NULL == Node->TableLink.Flink)
    {
        InsertTailList(&bucket->List, &Node->TableLink);
    }

    ExReleasePushLockExclusive(&bucket->Lock);
}

PCOMMON_CONTEXT BlorgNodeTableLookupPin(const UNICODE_STRING* Path)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[NodeTableBucketIndexFor(Path)];
    PCOMMON_CONTEXT found = NULL;

    KeEnterCriticalRegion();
    ExAcquirePushLockShared(&bucket->Lock);

    for (PLIST_ENTRY entry = bucket->List.Flink; entry != &bucket->List; entry = entry->Flink)
    {
        PCOMMON_CONTEXT node = CONTAINING_RECORD(entry, COMMON_CONTEXT, TableLink);

        if (node->FullPath.Length == Path->Length &&
            RtlEqualUnicodeString(&node->FullPath, Path, TRUE))
        {
            InterlockedIncrementNoFence(&node->PinCount);
            found = node;
            break;
        }
    }

    ExReleasePushLockShared(&bucket->Lock);
    KeLeaveCriticalRegion();

    return found;
}

VOID BlorgNodeUnpin(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];

    KeEnterCriticalRegion();
    ExAcquirePushLockShared(&bucket->Lock);

    InterlockedDecrement(&Node->PinCount);
    NodeDeferReapIfIdleLocked(Node);

    ExReleasePushLockShared(&bucket->Lock);
    KeLeaveCriticalRegion();
}

VOID BlorgNodeDereference(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];

    ExAcquirePushLockShared(&bucket->Lock);

    InterlockedDecrement64(&Node->RefCount);
    NodeDeferReapIfIdleLocked(Node);

    ExReleasePushLockShared(&bucket->Lock);
}

NTSTATUS BlorgNodeTableInit(PDEVICE_OBJECT VolumeDeviceObject)
{
    for (ULONG i = 0; i < NODE_TABLE_BUCKETS; i++)
    {
        ExInitializePushLock(&NodeTable[i].Lock);
        InitializeListHead(&NodeTable[i].List);
    }

    ExInitializePushLock(&NodeReap.Lock);
    NodeReap.List.Next = NULL;
    NodeReap.Queued = 0;
    NodeReap.ShuttingDown = 0;
    NodeReap.WorkItem = IoAllocateWorkItem(VolumeDeviceObject);

    return NodeReap.WorkItem ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

VOID BlorgNodeTableTeardown(VOID)
{
    if (NodeReap.ShuttingDown)
    {
        return;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    NodeReap.ShuttingDown = TRUE;
    ExReleasePushLockExclusive(&NodeReap.Lock);
    KeLeaveCriticalRegion();

    LARGE_INTEGER interval = { .QuadPart = -10LL * 10 * 1000 };

    while (ReadNoFence(&NodeReap.Queued))
    {
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    PSINGLE_LIST_ENTRY entry = NodeReap.List.Next;
    NodeReap.List.Next = NULL;
    ExReleasePushLockExclusive(&NodeReap.Lock);
    KeLeaveCriticalRegion();

    while (entry)
    {
        PCOMMON_CONTEXT node = CONTAINING_RECORD(entry, COMMON_CONTEXT, ReapLink);
        entry = entry->Next;
        InterlockedExchangeNoFence(&node->OnReapList, FALSE);
    }

    if (NodeReap.WorkItem)
    {
        IoFreeWorkItem(NodeReap.WorkItem);
        NodeReap.WorkItem = NULL;
    }

    for (ULONG i = 0; i < NODE_TABLE_BUCKETS; i++)
    {
        InitializeListHead(&NodeTable[i].List);
    }
}

VOID BlorgReapEmptyAncestorDcbs(PDCB Dcb, const DEVICE_OBJECT* VolumeDeviceObject)
{
    while ((BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(Dcb)) &&
           IsListEmpty(&Dcb->ChildrenList) &&
           NodeTableTryRetire(C_CAST(PCOMMON_CONTEXT, Dcb)))
    {
        PDCB parentDcb = Dcb->ParentDcb;

        BlorgFreeFileContext(Dcb, VolumeDeviceObject);

        Dcb = parentDcb;
    }
}

static VOID NodeReapWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);

    PVCB vcb = BlorgGetVolumeDeviceExtension(DeviceObject)->Vcb;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    PSINGLE_LIST_ENTRY entry = NodeReap.List.Next;
    NodeReap.List.Next = NULL;
    ExReleasePushLockExclusive(&NodeReap.Lock);
    KeLeaveCriticalRegion();

    if (entry)
    {
        FsRtlEnterFileSystem();
        ExAcquireResourceExclusiveLite(vcb->Header.Resource, TRUE);

        while (entry)
        {
            PCOMMON_CONTEXT node = CONTAINING_RECORD(entry, COMMON_CONTEXT, ReapLink);
            entry = entry->Next;

            NODE_TABLE_BUCKET* bucket = &NodeTable[node->TableBucketIndex];
            BOOLEAN freeNode = FALSE;

            ExAcquirePushLockExclusive(&bucket->Lock);

            if ((0 == ReadNoFence64(&node->RefCount)) &&
                (0 == ReadNoFence(&node->PinCount)) &&
                ((BLORGFS_DCB_SIGNATURE != GET_NODE_TYPE(node)) ||
                 IsListEmpty(&C_CAST(PDCB, node)->ChildrenList)))
            {
                if (node->TableLink.Flink)
                {
                    RemoveEntryList(&node->TableLink);
                    node->TableLink.Flink = NULL;
                }

                freeNode = TRUE;
            }
            else
            {
                InterlockedExchangeNoFence(&node->OnReapList, FALSE);
            }

            ExReleasePushLockExclusive(&bucket->Lock);

            if (freeNode)
            {
                PDCB parentDcb = node->ParentDcb;
                PDEVICE_OBJECT volumeDeviceObject = node->VolumeDeviceObject;

                BlorgFreeFileContext(node, volumeDeviceObject);
                BlorgReapEmptyAncestorDcbs(parentDcb, volumeDeviceObject);
            }
        }

        ExReleaseResourceLite(vcb->Header.Resource);
        FsRtlExitFileSystem();
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    NodeReap.Queued = FALSE;
    BOOLEAN pending = (NULL != NodeReap.List.Next);
    ExReleasePushLockExclusive(&NodeReap.Lock);

    if (pending)
    {
        NodeReapKick();
    }

    KeLeaveCriticalRegion();
}

static UNICODE_STRING NodeGetLastComponent(const UNICODE_STRING* Path)
{
    UNICODE_STRING lastComponent = { 0 };

    if (Path == NULL || Path->Length == 0 || Path->Buffer == NULL)
    {
        return lastComponent;
    }

    PWCHAR pathEnd = Path->Buffer + (Path->Length / sizeof(WCHAR)) - 1;
    PWCHAR current = pathEnd;

    if (*current == L'\\' && current > Path->Buffer)
    {
        current--;
        pathEnd = current;
    }

    while (current >= Path->Buffer)
    {
        if (*current == L'\\')
        {
            break;
        }
        current--;
    }

    PWCHAR start = (current < Path->Buffer) ? Path->Buffer : current + 1;

    USHORT componentLength = C_CAST(USHORT, (pathEnd - start + 1) * sizeof(WCHAR));

    if (componentLength > 0)
    {
        lastComponent.Length = componentLength;
        lastComponent.MaximumLength = componentLength;
        lastComponent.Buffer = start;
    }

    return lastComponent;
}

static inline BOOLEAN NodeArePathComponentsEqual(const UNICODE_STRING* Component1, const UNICODE_STRING* Component2)
{
    if (Component1->Length != Component2->Length)
    {
        return FALSE;
    }

    return RtlEqualUnicodeString(Component1, Component2, TRUE);
}

static PCOMMON_CONTEXT NodeChildren[NODE_CHILD_BUCKETS];

static VOID NodeChildLink(PCOMMON_CONTEXT Node)
{
    UNICODE_STRING name = NodeGetLastComponent(&Node->FullPath);
    PCOMMON_CONTEXT* bucket = &NodeChildren[BlorgNodeChildBucket(Node->ParentDcb, &name)];

    Node->ChildNext = *bucket;
    *bucket = Node;
}

static VOID NodeChildUnlink(PCOMMON_CONTEXT Node)
{
    UNICODE_STRING name = NodeGetLastComponent(&Node->FullPath);

    for (PCOMMON_CONTEXT* link = &NodeChildren[BlorgNodeChildBucket(Node->ParentDcb, &name)]; *link; link = &(*link)->ChildNext)
    {
        if (Node == *link)
        {
            *link = Node->ChildNext;
            Node->ChildNext = NULL;
            return;
        }
    }
}

static PCOMMON_CONTEXT NodeSearchByName(const DCB* ParentDcb, const UNICODE_STRING* Name)
{
    for (PCOMMON_CONTEXT child = NodeChildren[BlorgNodeChildBucket(ParentDcb, Name)]; child; child = child->ChildNext)
    {
        if (C_CAST(const DCB*, child->ParentDcb) != ParentDcb)
        {
            continue;
        }

        UNICODE_STRING lastComponent = NodeGetLastComponent(&child->FullPath);

        if (NodeArePathComponentsEqual(Name, &lastComponent))
        {
            return child;
        }
    }

    return NULL;
}

PCOMMON_CONTEXT BlorgSearchByPath(const DCB* ParentDcb, const UNICODE_STRING* Path)
{
    const DCB* currentDcb = ParentDcb;
    UNICODE_STRING remainingPath = *Path;
    UNICODE_STRING component, nextRemainingPart;

    while (0 < remainingPath.Length)
    {
        FsRtlDissectName(remainingPath, &component, &nextRemainingPart);

        PCOMMON_CONTEXT matchingChild = NodeSearchByName(currentDcb, &component);

        if (!matchingChild)
        {
            return NULL;
        }

        if (BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(matchingChild))
        {
            return (nextRemainingPart.Length == 0) ? matchingChild : NULL;
        }

        currentDcb = C_CAST(PDCB, matchingChild);
        remainingPath = nextRemainingPart;
    }

    return C_CAST(PCOMMON_CONTEXT, currentDcb);
}

NTSTATUS BlorgInsertByPath(PDCB ParentDcb, const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* DirEntryInfo, const DEVICE_OBJECT* VolumeDeviceObject, PCOMMON_CONTEXT* Out)
{
    *Out = NULL;
    UNICODE_STRING remainingPath = *Path;
    UNICODE_STRING firstPart, remainingPart;
    PDCB currentDcb = ParentDcb;
    PCOMMON_CONTEXT lastCreated = NULL;

    while (0 < remainingPath.Length)
    {
        FsRtlDissectName(remainingPath, &firstPart, &remainingPart);

        BOOLEAN isLastComponent = (0 == remainingPart.Length);
        PCOMMON_CONTEXT existing = NodeSearchByName(currentDcb, &firstPart);

        if (existing)
        {
            if (isLastComponent)
            {
                break;
            }

            if ((BLORGFS_DCB_SIGNATURE != GET_NODE_TYPE(existing)) &&
                (BLORGFS_ROOT_DCB_SIGNATURE != GET_NODE_TYPE(existing)))
            {
                BlorgReapEmptyAncestorDcbs(currentDcb, VolumeDeviceObject);
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }

            currentDcb = C_CAST(PDCB, existing);
            remainingPath = remainingPart;
            continue;
        }

        NTSTATUS status;

        if (isLastComponent && !DirEntryInfo->IsDirectory)
        {
            PFCB newFcb;

            status = BlorgCreateFCB(&newFcb, BLORGFS_FCB_SIGNATURE, Path, VolumeDeviceObject, DirEntryInfo->Size);

            if (!NT_SUCCESS(status))
            {
                BlorgReapEmptyAncestorDcbs(currentDcb, VolumeDeviceObject);
                return status;
            }

            newFcb->LastAccessedTime = DirEntryInfo->LastAccessedTime;
            newFcb->LastModifiedTime = DirEntryInfo->LastModifiedTime;
            newFcb->CreationTime = DirEntryInfo->CreationTime;

            newFcb->ParentDcb = currentDcb;
            InsertTailList(&currentDcb->ChildrenList, &newFcb->Links);
            NodeChildLink(C_CAST(PCOMMON_CONTEXT, newFcb));

            lastCreated = C_CAST(PCOMMON_CONTEXT, newFcb);
            break;
        }

        USHORT partialLength = isLastComponent
            ? Path->Length
            : C_CAST(USHORT, Path->Length - (remainingPart.Length + sizeof(WCHAR)));

        UNICODE_STRING partialPath =
        {
            .Length = partialLength,
            .MaximumLength = partialLength,
            .Buffer = Path->Buffer
        };

        PDCB newDcb;

        status = BlorgCreateDCB(&newDcb, BLORGFS_DCB_SIGNATURE, &partialPath, VolumeDeviceObject);

        if (!NT_SUCCESS(status))
        {
            BlorgReapEmptyAncestorDcbs(currentDcb, VolumeDeviceObject);
            return status;
        }

        newDcb->ParentDcb = currentDcb;

#pragma warning(suppress: 28182)
        InsertTailList(&currentDcb->ChildrenList, &newDcb->Links);
        NodeChildLink(C_CAST(PCOMMON_CONTEXT, newDcb));

        lastCreated = C_CAST(PCOMMON_CONTEXT, newDcb);

        if (isLastComponent)
        {
            break;
        }

        currentDcb = newDcb;
        remainingPath = remainingPart;
    }

    *Out = lastCreated;
    return STATUS_SUCCESS;
}
