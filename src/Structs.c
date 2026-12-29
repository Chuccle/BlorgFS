#include "Driver.h"

static ULONG NodeTableBucketIndexFor(const UNICODE_STRING* Path);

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

#define NODE_TABLE_BUCKETS     (1u << NODE_TABLE_BUCKET_BITS)

typedef struct DECLSPEC_ALIGN(CACHE_LINE_SIZE) _NODE_TABLE_BUCKET
{
    EX_PUSH_LOCK Lock;
    LIST_ENTRY   List;
    UCHAR        Reserved[40];
} NODE_TABLE_BUCKET;

C_ASSERT(sizeof(EX_PUSH_LOCK) != sizeof(PVOID) ||
         CACHE_LINE_SIZE == sizeof(NODE_TABLE_BUCKET));

static NODE_TABLE_BUCKET NodeTable[NODE_TABLE_BUCKETS];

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

VOID BlorgNodeTableInit(VOID)
{
    for (ULONG i = 0; i < NODE_TABLE_BUCKETS; i++)
    {
        ExInitializePushLock(&NodeTable[i].Lock);
        InitializeListHead(&NodeTable[i].List);
    }
}

static PCOMMON_CONTEXT NodeTableFind(const NODE_TABLE_BUCKET* Bucket, const UNICODE_STRING* Path)
{
    for (PLIST_ENTRY entry = Bucket->List.Flink; entry != &Bucket->List; entry = entry->Flink)
    {
        PCOMMON_CONTEXT node = CONTAINING_RECORD(entry, COMMON_CONTEXT, TableLink);

        if (node->FullPath.Length == Path->Length &&
            RtlEqualUnicodeString(&node->FullPath, Path, TRUE))
        {
            return node;
        }
    }

    return NULL;
}

PCOMMON_CONTEXT BlorgNodeTableLookup(const UNICODE_STRING* Path)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[NodeTableBucketIndexFor(Path)];

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    PCOMMON_CONTEXT found = NodeTableFind(bucket, Path);

    if (found)
    {
        found->RefCount++;
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    return found;
}

// A node of the other kind lives on for its open handles only.
static PCOMMON_CONTEXT NodeTableFindOrInsert(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    PCOMMON_CONTEXT found = NodeTableFind(bucket, &Node->FullPath);

    if (found && GET_NODE_TYPE(found) != GET_NODE_TYPE(Node))
    {
        RemoveEntryList(&found->TableLink);
        InitializeListHead(&found->TableLink);
        found = NULL;
    }

    if (!found)
    {
        InsertTailList(&bucket->List, &Node->TableLink);
        found = Node;
    }

    found->RefCount++;

    ExReleasePushLockExclusive(&bucket->Lock);

    return found;
}

_Success_(return >= 0)
NTSTATUS BlorgNodeTableOpen(const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, const PATH_CACHE_TICKET* Ticket, const DEVICE_OBJECT* VolumeDeviceObject, _Outptr_result_nullonfailure_ PCOMMON_CONTEXT* Node)
{
    PCOMMON_CONTEXT node = BlorgNodeTableLookup(Path);

    if (node)
    {
        if (Meta->IsDirectory == (BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(node)))
        {
            *Node = node;
            return STATUS_SUCCESS;
        }

        BlorgNodeDereference(node);
    }

    *Node = NULL;

    NTSTATUS result;

    if (Meta->IsDirectory)
    {
        PDCB dcb;

        result = BlorgCreateDCB(&dcb, BLORGFS_DCB_SIGNATURE, Path, VolumeDeviceObject);
        node = C_CAST(PCOMMON_CONTEXT, dcb);
    }
    else
    {
        PFCB fcb;

        result = BlorgCreateFCB(&fcb, BLORGFS_FCB_SIGNATURE, Path, VolumeDeviceObject, Meta->Size);
        node = C_CAST(PCOMMON_CONTEXT, fcb);

        if (NT_SUCCESS(result))
        {
            fcb->MetaTicket = *Ticket;
        }
    }

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    node->CreationTime = Meta->CreationTime;
    node->LastAccessedTime = Meta->LastAccessedTime;
    node->LastModifiedTime = Meta->LastModifiedTime;

    *Node = NodeTableFindOrInsert(node);

    if (node != *Node)
    {
        BlorgFreeFileContext(node, VolumeDeviceObject);
    }

    return STATUS_SUCCESS;
}

VOID BlorgNodeDereference(PCOMMON_CONTEXT Node)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[Node->TableBucketIndex];

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquirePushLockExclusive(&bucket->Lock);

    Node->RefCount--;

    const BOOLEAN last = (0 == Node->RefCount);

    if (last)
    {
        RemoveEntryList(&Node->TableLink);
    }

    ExReleasePushLockExclusive(&bucket->Lock);

    if (last)
    {
        BlorgFreeFileContext(Node, Node->VolumeDeviceObject);
    }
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
