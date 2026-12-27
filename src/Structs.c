#include "Driver.h"

static ULONG NodeTableBucketIndexFor(const UNICODE_STRING* Path);

static VOID NodeChildUnlink(PCOMMON_CONTEXT Node);

VOID BlorgInitializeNodeLookasides(PDEVICE_OBJECT VolumeDeviceObject)
{
    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);

    ExInitializeNPagedLookasideList(&devExt->NonPagedNodeLookasideList, NULL, NULL, POOL_NX_ALLOCATION, sizeof(NON_PAGED_NODE), 'NPN', 0);
    ExInitializePagedLookasideList(&devExt->FcbLookasideList, NULL, NULL, 0, sizeof(FCB), 'FCB', 0);
    ExInitializePagedLookasideList(&devExt->DcbLookasideList, NULL, NULL, 0, sizeof(DCB), 'DCB', 0);
    ExInitializePagedLookasideList(&devExt->CcbLookasideList, NULL, NULL, 0, sizeof(CCB), 'CCB', 0);
}

VOID BlorgDeleteNodeLookasides(PDEVICE_OBJECT VolumeDeviceObject)
{
    PBLORGFS_VDO_DEVICE_EXTENSION devExt = BlorgGetVolumeDeviceExtension(VolumeDeviceObject);

    ExDeleteNPagedLookasideList(&devExt->NonPagedNodeLookasideList);
    ExDeletePagedLookasideList(&devExt->FcbLookasideList);
    ExDeletePagedLookasideList(&devExt->DcbLookasideList);
    ExDeletePagedLookasideList(&devExt->CcbLookasideList);
}

static NTSTATUS NodeInitialize(PCOMMON_CONTEXT Node, CSHORT NodeType, CSHORT NodeByteSize, const UNICODE_STRING* Path, const DEVICE_OBJECT* VolumeDeviceObject)
{
    PNPAGED_LOOKASIDE_LIST lookaside = &BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList;
    PNON_PAGED_NODE nonPaged = ExAllocateFromNPagedLookasideList(lookaside);

    if (!nonPaged)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(nonPaged, lookaside->L.Size);

    NTSTATUS result = ExInitializeResourceLite(&nonPaged->HdrResource);

    if (!NT_SUCCESS(result))
    {
        ExFreeToNPagedLookasideList(lookaside, nonPaged);
        return result;
    }

    result = ExInitializeResourceLite(&nonPaged->HdrPagingIoResource);

    if (!NT_SUCCESS(result))
    {
        ExDeleteResourceLite(&nonPaged->HdrResource);
        ExFreeToNPagedLookasideList(lookaside, nonPaged);
        return result;
    }

    if (Path)
    {
        Node->FullPath.Buffer = ExAllocatePoolUninitialized(PagedPool, Path->Length, 'NODE');

        if (!Node->FullPath.Buffer)
        {
            ExDeleteResourceLite(&nonPaged->HdrPagingIoResource);
            ExDeleteResourceLite(&nonPaged->HdrResource);
            ExFreeToNPagedLookasideList(lookaside, nonPaged);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(Node->FullPath.Buffer, Path->Buffer, Path->Length);
        Node->FullPath.Length = Path->Length;
        Node->FullPath.MaximumLength = Path->Length;
    }

    InitializeListHead(&nonPaged->ReadWaiting);
    ExInitializeFastMutex(&nonPaged->HdrFastMutex);
    FsRtlInitializeOplock(&Node->Header.Oplock);
    FsRtlSetupAdvancedHeader(&Node->Header, &nonPaged->HdrFastMutex);

    Node->Header.NodeTypeCode = NodeType;
    Node->Header.NodeByteSize = NodeByteSize;
    Node->Header.IsFastIoPossible = FastIoIsQuestionable;
    Node->Header.ValidDataLength.QuadPart = MAXLONGLONG;
    Node->Header.Resource = &nonPaged->HdrResource;
    Node->Header.PagingIoResource = &nonPaged->HdrPagingIoResource;

    Node->NonPaged = nonPaged;
    Node->VolumeDeviceObject = C_CAST(PDEVICE_OBJECT, VolumeDeviceObject);
    Node->TableBucketIndex = NodeTableBucketIndexFor(&Node->FullPath);

    return STATUS_SUCCESS;
}

static VOID NodeUninitialize(PCOMMON_CONTEXT Node, const DEVICE_OBJECT* VolumeDeviceObject)
{
    if (Node->ParentDcb)
    {
        NodeChildUnlink(Node);
        RemoveEntryList(&Node->Links);
    }

    FsRtlUninitializeOplock(&Node->Header.Oplock);
    FsRtlTeardownPerStreamContexts(&Node->Header);
    ExDeleteResourceLite(&Node->NonPaged->HdrPagingIoResource);
    ExDeleteResourceLite(&Node->NonPaged->HdrResource);

    if (Node->NonPaged->FileRequest)
    {
        ExFreePool(Node->NonPaged->FileRequest);
    }

    ExFreeToNPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->NonPagedNodeLookasideList, Node->NonPaged);

    if (Node->FullPath.Buffer)
    {
        ExFreePool(Node->FullPath.Buffer);
    }
}

_Success_(return >= 0)
NTSTATUS BlorgCreateFCB(_Outptr_result_nullonfailure_ FCB** Fcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject, ULONGLONG Size)
{
    *Fcb = NULL;

    PPAGED_LOOKASIDE_LIST lookaside = &BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList;
    PFCB fcb = ExAllocateFromPagedLookasideList(lookaside);

    if (!fcb)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(fcb, sizeof(FCB));

    NTSTATUS result = NodeInitialize(C_CAST(PCOMMON_CONTEXT, fcb), NodeType, sizeof(FCB), Name, VolumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExFreeToPagedLookasideList(lookaside, fcb);
        return result;
    }

    if (Name)
    {
        BlorgDiskCacheHashPath(Name, fcb->NonPaged->DiskCacheFile);
    }

    FsRtlInitializeFileLock(&fcb->FileLock, NULL, NULL);
    fcb->Header.FileSize.QuadPart = fcb->Header.AllocationSize.QuadPart = Size;

    *Fcb = fcb;

    return STATUS_SUCCESS;
}

_Success_(return >= 0)
NTSTATUS BlorgCreateDCB(_Outptr_result_nullonfailure_ DCB** Dcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject)
{
    *Dcb = NULL;

    PPAGED_LOOKASIDE_LIST lookaside = &BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList;
    PDCB dcb = ExAllocateFromPagedLookasideList(lookaside);

    if (!dcb)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(dcb, sizeof(DCB));

    NTSTATUS result = NodeInitialize(C_CAST(PCOMMON_CONTEXT, dcb), NodeType, sizeof(DCB), Name, VolumeDeviceObject);

    if (!NT_SUCCESS(result))
    {
        ExFreeToPagedLookasideList(lookaside, dcb);
        return result;
    }

    InitializeListHead(&dcb->ChildrenList);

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
    ExInitializePushLock(&ccb->CacheMapLock);

    *Ccb = ccb;

    return STATUS_SUCCESS;
}

VOID BlorgFreeFileContext(PVOID Context, const DEVICE_OBJECT* VolumeDeviceObject)
{
    switch (GET_NODE_TYPE(Context))
    {
        case BLORGFS_FCB_SIGNATURE:
        case BLORGFS_VCB_SIGNATURE:
        {
            FsRtlUninitializeFileLock(&C_CAST(PFCB, Context)->FileLock);
            NodeUninitialize(Context, VolumeDeviceObject);
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->FcbLookasideList, Context);
            break;
        }
        case BLORGFS_DCB_SIGNATURE:
        case BLORGFS_ROOT_DCB_SIGNATURE:
        {
            NodeUninitialize(Context, VolumeDeviceObject);
            ExFreeToPagedLookasideList(&BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->DcbLookasideList, Context);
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

// A reference is taken under the bucket lock; a node is retired under the VCB
// exclusive and that lock with none held.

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
    // Not a spin lock: the list links are in paged nodes.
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

// A folder's index, taken on with a name, is the index of that path. Case is
// kept: a Linux folder can hold two names that differ only in it.
ULONG64 BlorgFileIndex(ULONG64 Index, const UNICODE_STRING* Name)
{
    for (USHORT i = 0; i < Name->Length / sizeof(WCHAR); ++i)
    {
        Index = (Index ^ Name->Buffer[i]) * 0x100000001B3ull;
    }

    return Index;
}

static ULONG NodeTableBucketIndexFor(const UNICODE_STRING* Path)
{
    return BlorgHashPath(Path) >> (32u - NODE_TABLE_BUCKET_BITS);
}

// Queued and ShuttingDown are tested under one lock, or teardown could free the
// item first.
static VOID NodeReapKick(VOID)
{
    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&NodeReap.Lock);

    if (NodeReap.Queued)
    {
        ExReleasePushLockExclusive(&NodeReap.Lock);
        return;
    }

    if (NodeReap.ShuttingDown)
    {
        ExReleasePushLockExclusive(&NodeReap.Lock);
        return;
    }

    NodeReap.Queued = TRUE;

    ExReleasePushLockExclusive(&NodeReap.Lock);

    IoQueueWorkItem(NodeReap.WorkItem, NodeReapWorker, DelayedWorkQueue, NULL);
}

static VOID NodeDeferReap(PCOMMON_CONTEXT Node)
{
    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    PushEntryList(&NodeReap.List, &Node->ReapLink);
    ExReleasePushLockExclusive(&NodeReap.Lock);

    NodeReapKick();
}

static BOOLEAN NodeTableTryRetire(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];
    BOOLEAN retired = FALSE;

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    if (0 == Node->RefCount && !Node->OnReapList)
    {
        if (Node->TableLink.Flink)
        {
            RemoveEntryList(&Node->TableLink);
            Node->TableLink.Flink = NULL;
        }

        retired = TRUE;
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    return retired;
}

VOID BlorgNodeTablePublish(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];
    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    Node->RefCount++;

    if (NULL == Node->TableLink.Flink)
    {
        InsertTailList(&bucket->List, &Node->TableLink);
    }

    ExReleasePushLockExclusive(&bucket->Lock);
}

PCOMMON_CONTEXT BlorgNodeTableLookup(const UNICODE_STRING* Path)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[NodeTableBucketIndexFor(Path)];
    PCOMMON_CONTEXT found = NULL;

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    for (PLIST_ENTRY entry = bucket->List.Flink; entry != &bucket->List; entry = entry->Flink)
    {
        PCOMMON_CONTEXT node = CONTAINING_RECORD(entry, COMMON_CONTEXT, TableLink);

        if (node->FullPath.Length == Path->Length &&
            RtlEqualUnicodeString(&node->FullPath, Path, TRUE))
        {
            node->RefCount++;
            found = node;
            break;
        }
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    return found;
}

VOID BlorgNodeDereference(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    Node->RefCount--;

    const BOOLEAN idle = (0 == Node->RefCount && !Node->OnReapList);

    if (idle)
    {
        Node->OnReapList = TRUE;
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    if (idle)
    {
        NodeDeferReap(Node);
    }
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

    LARGE_INTEGER interval = { .QuadPart = -10LL * 10 * 1000 };

    KeEnterCriticalRegion();
    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    NodeReap.ShuttingDown = TRUE;

    while (NodeReap.Queued)
    {
        ExReleasePushLockExclusive(&NodeReap.Lock);
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
        ExAcquirePushLockExclusive(&NodeReap.Lock);
    }

    PSINGLE_LIST_ENTRY entry = NodeReap.List.Next;
    NodeReap.List.Next = NULL;
    ExReleasePushLockExclusive(&NodeReap.Lock);
    KeLeaveCriticalRegion();

    while (entry)
    {
        PCOMMON_CONTEXT node = CONTAINING_RECORD(entry, COMMON_CONTEXT, ReapLink);
        entry = entry->Next;
        node->OnReapList = FALSE;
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
    NT_ASSERT(ExIsResourceAcquiredExclusiveLite(BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb->Header.Resource));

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

    FsRtlEnterFileSystem();
    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    PSINGLE_LIST_ENTRY entry = NodeReap.List.Next;
    NodeReap.List.Next = NULL;
    ExReleasePushLockExclusive(&NodeReap.Lock);

    if (entry)
    {
        ExAcquireResourceExclusiveLite(vcb->Header.Resource, TRUE);

        while (entry)
        {
            PCOMMON_CONTEXT node = CONTAINING_RECORD(entry, COMMON_CONTEXT, ReapLink);
            entry = entry->Next;

            NODE_TABLE_BUCKET* bucket = &NodeTable[node->TableBucketIndex];
            BOOLEAN freeNode = FALSE;

            NT_ASSERT(KeAreApcsDisabled());
            ExAcquirePushLockExclusive(&bucket->Lock);

            if ((0 == node->RefCount) &&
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
                node->OnReapList = FALSE;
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
    }

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&NodeReap.Lock);
    NodeReap.Queued = FALSE;
    BOOLEAN pending = (NULL != NodeReap.List.Next);
    ExReleasePushLockExclusive(&NodeReap.Lock);

    if (pending)
    {
        NodeReapKick();
    }

    FsRtlExitFileSystem();
}

_Success_(return)
BOOLEAN BlorgSplitPath(const UNICODE_STRING* Path, _Out_opt_ PUNICODE_STRING Parent, _Out_opt_ PUNICODE_STRING Leaf)
{
    const USHORT chars = Path->Length / sizeof(WCHAR);
    USHORT leafStart = chars;

    while (leafStart > 0 && L'\\' != Path->Buffer[leafStart - 1])
    {
        leafStart--;
    }

    if (leafStart == chars)
    {
        return FALSE;
    }

    if (Parent)
    {
        Parent->Buffer = Path->Buffer;
        Parent->Length = C_CAST(USHORT, ((1 < leafStart) ? leafStart - 1u : leafStart) * sizeof(WCHAR));
        Parent->MaximumLength = Parent->Length;
    }

    if (Leaf)
    {
        Leaf->Buffer = Path->Buffer + leafStart;
        Leaf->Length = C_CAST(USHORT, (chars - leafStart) * sizeof(WCHAR));
        Leaf->MaximumLength = Leaf->Length;
    }

    return TRUE;
}

BOOLEAN BlorgAppendPathComponent(PUNICODE_STRING Path, const WCHAR* Name, SIZE_T NameLength)
{
    const SIZE_T chars = Path->Length / sizeof(WCHAR);
    const SIZE_T nameStart = (0 < chars && L'\\' == Path->Buffer[chars - 1]) ? chars : chars + 1;

    if ((nameStart + NameLength) * sizeof(WCHAR) > Path->MaximumLength)
    {
        return FALSE;
    }

    Path->Buffer[nameStart - 1] = L'\\';
    RtlCopyMemory(Path->Buffer + nameStart, Name, NameLength * sizeof(WCHAR));
    Path->Length = C_CAST(USHORT, (nameStart + NameLength) * sizeof(WCHAR));

    return TRUE;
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
    UNICODE_STRING name = { 0 };
    BlorgSplitPath(&Node->FullPath, NULL, &name);
    PCOMMON_CONTEXT* bucket = &NodeChildren[BlorgNodeChildBucket(Node->ParentDcb, &name)];

    Node->ChildNext = *bucket;
    *bucket = Node;
}

static VOID NodeChildUnlink(PCOMMON_CONTEXT Node)
{
    UNICODE_STRING name = { 0 };
    BlorgSplitPath(&Node->FullPath, NULL, &name);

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

static VOID NodeUnname(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];

    NodeChildUnlink(Node);

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    if (Node->TableLink.Flink)
    {
        RemoveEntryList(&Node->TableLink);
        Node->TableLink.Flink = NULL;
    }

    ExReleasePushLockExclusive(&bucket->Lock);
}

// For a file replaced by a folder, or the reverse: no path finds the node or
// anything under it any more, and each goes with its last handle.
VOID BlorgDetachNode(PCOMMON_CONTEXT Node)
{
    PCOMMON_CONTEXT node = Node;

    NT_ASSERT(ExIsResourceAcquiredExclusiveLite(BlorgGetVolumeDeviceExtension(Node->VolumeDeviceObject)->Vcb->Header.Resource));

    for (;;)
    {
        NodeUnname(node);

        if (BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(node) && !IsListEmpty(&C_CAST(PDCB, node)->ChildrenList))
        {
            node = CONTAINING_RECORD(C_CAST(PDCB, node)->ChildrenList.Flink, COMMON_CONTEXT, Links);
            continue;
        }

        while (node != Node && node->Links.Flink == &node->ParentDcb->ChildrenList)
        {
            node = C_CAST(PCOMMON_CONTEXT, node->ParentDcb);
        }

        if (node == Node)
        {
            return;
        }

        node = CONTAINING_RECORD(node->Links.Flink, COMMON_CONTEXT, Links);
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

        UNICODE_STRING lastComponent = { 0 };
        BlorgSplitPath(&child->FullPath, NULL, &lastComponent);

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
    NT_ASSERT(ExIsResourceAcquiredExclusiveLite(BlorgGetVolumeDeviceExtension(VolumeDeviceObject)->Vcb->Header.Resource));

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

            if (BLORGFS_FCB_SIGNATURE != GET_NODE_TYPE(existing))
            {
                currentDcb = C_CAST(PDCB, existing);
                remainingPath = remainingPart;
                continue;
            }

            BlorgDetachNode(existing);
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
