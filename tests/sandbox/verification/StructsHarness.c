#include "Proof.h"
#include "Driver.h"

#undef RtlZeroMemory
#undef RtlCopyMemory
#define RtlZeroMemory ZeroBlock
#define RtlCopyMemory CopyName
static VOID ZeroBlock(PVOID Destination, SIZE_T Length);
static VOID CopyName(PVOID Destination, const VOID* Source, SIZE_T Length);

// Pointers into the whole table cost CBMC more memory than a machine has.
#undef NODE_TABLE_BUCKET_BITS
#define NODE_TABLE_BUCKET_BITS 1u

#include "Structs.c"

#define OTHERS 2

struct GLOBAL global;

static BLORGFS_VDO_DEVICE_EXTENSION Extension;
static DEVICE_OBJECT Volume;

// The nodes of one bucket: any others, and the one this thread may create.
static FCB OneNode, AnotherNode, FreshNode;
static NON_PAGED_NODE OneNonPaged, AnotherNonPaged, FreshNonPaged;
static WCHAR OneName, AnotherName, FreshName;

static FCB* const Node[OTHERS + 1] = { &OneNode, &AnotherNode, &FreshNode };
static NON_PAGED_NODE* const NonPaged[OTHERS + 1] = { &OneNonPaged, &AnotherNonPaged, &FreshNonPaged };
static WCHAR* const Name[OTHERS + 1] = { &OneName, &AnotherName, &FreshName };

static BOOLEAN Linked[OTHERS + 1];
static LONG Held[OTHERS + 1];
static LONG RefsBefore[OTHERS + 1];
static LONG RefsAfter[OTHERS + 1];
static ULONG Freed[OTHERS + 1];

#define FRESH OTHERS

static LONG Owed;
static BOOLEAN Allocated;
static BOOLEAN LockHeld;
static ULONG LockTaken;

BOOLEAN KeAreApcsDisabled(VOID)
{
    return TRUE;
}

VOID KmReportViolation(KM_VIOLATION Kind, const char* Format, ...)
{
    __CPROVER_assert(0, "the model reports no violation");
}

static WCHAR Fold(WCHAR Letter)
{
    return C_CAST(WCHAR, Letter | 0x20);
}

NTSTATUS RtlHashUnicodeString(const UNICODE_STRING* String, BOOLEAN CaseInSensitive, ULONG Algorithm, PULONG Value)
{
    *Value = 0;

    return STATUS_SUCCESS;
}

BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING* String1, const UNICODE_STRING* String2, BOOLEAN CaseInSensitive)
{
    __CPROVER_assert(CaseInSensitive, "paths compare as they hash, whatever their case");

    return Fold(String1->Buffer[0]) == Fold(String2->Buffer[0]);
}

static BOOLEAN AnyAllocation(void)
{
    BOOLEAN given;

    Owed += given ? 1 : 0;

    return given;
}

PVOID ExAllocateFromPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside)
{
    __CPROVER_assert(!Allocated && !LockHeld, "one node is made, outside the lock");
    Allocated = TRUE;

    return AnyAllocation() ? Node[FRESH] : NULL;
}

PVOID ExAllocateFromNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside)
{
    return AnyAllocation() ? NonPaged[FRESH] : NULL;
}

PVOID ExAllocatePoolUninitialized(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    __CPROVER_assert(sizeof(WCHAR) == NumberOfBytes, "the copy of the path is as long as the path");

    return AnyAllocation() ? Name[FRESH] : NULL;
}

static VOID ZeroBlock(PVOID Destination, SIZE_T Length)
{
    static const FCB nothing;
    static const NON_PAGED_NODE none;

    if (Destination == &FreshNonPaged)
    {
        __CPROVER_assert(sizeof(none) == Length, "all of the nonpaged half is cleared");
        FreshNonPaged = none;
        return;
    }

    __CPROVER_assert(Destination == &FreshNode && (sizeof(FCB) == Length || sizeof(DCB) == Length), "so is all of the node");
    FreshNode = nothing;
}

static VOID CopyName(PVOID Destination, const VOID* Source, SIZE_T Length)
{
    __CPROVER_assert(Destination == &FreshName && sizeof(WCHAR) == Length, "all of the path is copied");
    FreshName = *C_CAST(const WCHAR*, Source);
}

NTSTATUS ExInitializeResourceLite(PERESOURCE Resource)
{
    return AnyAllocation() ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static ULONG IndexOf(const VOID* Block)
{
    return (Block == &OneNode || Block == &OneNonPaged || Block == &OneName) ? 0 :
        (Block == &AnotherNode || Block == &AnotherNonPaged || Block == &AnotherName) ? 1 : FRESH;
}

static VOID Free(const VOID* Block)
{
    const ULONG i = IndexOf(Block);

    __CPROVER_assert(!LockHeld, "nothing is freed under the lock");
    __CPROVER_assert(!Linked[i] && 0 == RefsAfter[i], "a node is freed once nobody can reach it");

    Owed -= (FRESH == i) ? 1 : 0;
    Freed[i] += (Block == Node[i]) ? 1 : 0;
}

VOID ExFreePool(PVOID P)
{
    Free(P);
}

VOID ExFreeToPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry)
{
    Free(Entry);
}

VOID ExFreeToNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry)
{
    Free(Entry);
}

NTSTATUS ExDeleteResourceLite(PERESOURCE Resource)
{
    if (Resource == &FreshNonPaged.HdrResource || Resource == &FreshNonPaged.HdrPagingIoResource)
    {
        Owed--;
    }

    return STATUS_SUCCESS;
}

VOID ExInitializeFastMutex(PFAST_MUTEX FastMutex)
{
}

VOID FsRtlInitializeOplock(POPLOCK Oplock)
{
}

VOID FsRtlUninitializeOplock(POPLOCK Oplock)
{
}

VOID FsRtlSetupAdvancedHeader(PVOID Header, PFAST_MUTEX FastMutex)
{
}

VOID FsRtlTeardownPerStreamContexts(PFSRTL_ADVANCED_FCB_HEADER Header)
{
}

VOID FsRtlInitializeFileLock(PFILE_LOCK FileLock, PVOID CompleteLockRoutine, PVOID UnlockRoutine)
{
}

VOID FsRtlUninitializeFileLock(PFILE_LOCK FileLock)
{
}

VOID BlorgDiskCacheHashPath(const UNICODE_STRING* Path, ULONG64 Hash[2])
{
}

VOID BlorgReleaseDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    __CPROVER_assert(0, "no handle's context is freed here");
}

VOID RtlFreeUnicodeString(PUNICODE_STRING String)
{
    __CPROVER_assert(0, "nor its pattern");
}

static BOOLEAN IsDirectory(const FCB* Fcb)
{
    return BLORGFS_DCB_SIGNATURE == GET_NODE_TYPE(Fcb);
}

// Whatever other threads made of the bucket, short of taking away what this
// thread has referenced.
static void AnyBucket(void)
{
    NODE_TABLE_BUCKET* bucket = &NodeTable[0];
    BOOLEAN swapped;

    InitializeListHead(&bucket->List);

    for (ULONG i = 0; i < OTHERS; ++i)
    {
        LONG refs;
        BOOLEAN linked;

        __CPROVER_assume(1 <= refs && Held[i] <= refs && refs < MAXLONG);

        if (0 == Held[i])
        {
            BOOLEAN directory;
            WCHAR name;

            Node[i]->Header.NodeTypeCode = directory ? BLORGFS_DCB_SIGNATURE : BLORGFS_FCB_SIGNATURE;
            *Name[i] = name;
            Linked[i] = TRUE;
        }

        Linked[i] = Linked[i] && linked;
        Node[i]->FullPath.Buffer = Name[i];
        Node[i]->FullPath.Length = sizeof(WCHAR);
        Node[i]->NonPaged = NonPaged[i];
        Node[i]->VolumeDeviceObject = &Volume;
        Node[i]->TableBucketIndex = 0;
        Node[i]->RefCount = refs;
        RefsBefore[i] = refs;

        if (Linked[i])
        {
            InsertTailList(swapped ? bucket->List.Flink : &bucket->List, &Node[i]->TableLink);
        }
        else
        {
            InitializeListHead(&Node[i]->TableLink);
        }
    }

    __CPROVER_assume(!Linked[0] || !Linked[1] || Fold(*Name[0]) != Fold(*Name[1]));
}

static void BucketIsWhole(void)
{
    const NODE_TABLE_BUCKET* bucket = &NodeTable[0];
    const LIST_ENTRY* entry = &bucket->List;
    BOOLEAN linked[OTHERS + 1] = { 0 };

    for (ULONG n = 0; n <= OTHERS + 1; ++n)
    {
        __CPROVER_assert(entry == entry->Flink->Blink, "each link is matched by the one back");
        entry = entry->Flink;

        if (entry == &bucket->List)
        {
            break;
        }

        const ULONG i = IndexOf(CONTAINING_RECORD(entry, COMMON_CONTEXT, TableLink));

        __CPROVER_assert(!linked[i] && 0 < Node[i]->RefCount, "every node in the table is referenced");
        linked[i] = TRUE;
    }

    __CPROVER_assert(entry == &bucket->List, "the bucket's list ends");

    for (ULONG i = 0; i <= OTHERS; ++i)
    {
        for (ULONG j = 0; j < i; ++j)
        {
            __CPROVER_assert(!linked[i] || !linked[j] || Fold(*Name[i]) != Fold(*Name[j]), "a path has one node");
        }

        Linked[i] = linked[i];

        if (FRESH != i && !linked[i] && 0 < Node[i]->RefCount)
        {
            __CPROVER_assert(Node[i]->TableLink.Flink == &Node[i]->TableLink, "a node taken out can still be unlinked");
        }

        RefsAfter[i] = (FRESH != i || linked[i]) ? Node[i]->RefCount : 0;
    }
}

VOID ExAcquirePushLockExclusive(PEX_PUSH_LOCK Lock)
{
    __CPROVER_assert(!LockHeld && Lock == &NodeTable[0].Lock, "the bucket's own lock is taken once");

    LockHeld = TRUE;
    LockTaken++;
    AnyBucket();
}

VOID ExReleasePushLockExclusive(PEX_PUSH_LOCK Lock)
{
    __CPROVER_assert(LockHeld && Lock == &NodeTable[0].Lock, "and let go once");

    BucketIsWhole();
    LockHeld = FALSE;

    for (ULONG i = 0; i <= OTHERS; ++i)
    {
        LONG refs;

        Node[i]->RefCount = refs;
        Node[i]->TableLink.Flink = NULL;
        Node[i]->TableLink.Blink = NULL;
        Held[i] += RefsAfter[i] - RefsBefore[i];
    }
}

static void AnyTable(void)
{
    Volume.DeviceExtension = &Extension;
    Extension.NonPagedNodeLookasideList.L.Size = sizeof(NON_PAGED_NODE);
}

void NodeTableOpenHarness(void)
{
    WCHAR letter;
    const UNICODE_STRING path = { sizeof(WCHAR), sizeof(WCHAR), &letter };
    DIRECTORY_ENTRY_METADATA meta;
    PATH_CACHE_TICKET ticket;
    PCOMMON_CONTEXT node;

    __CPROVER_assume(FALSE == meta.IsDirectory || TRUE == meta.IsDirectory);
    AnyTable();

    const NTSTATUS result = BlorgNodeTableOpen(&path, &meta, &ticket, &Volume, &node);
    const ULONG got = IndexOf(node);

    __CPROVER_assert(!LockHeld, "the lock is let go");

    if (!NT_SUCCESS(result))
    {
        __CPROVER_assert(!node && 0 == Owed, "a failed open leaves nothing");
        REACHED("an open ran out of memory");
        return;
    }

    __CPROVER_assert(Linked[got] && Fold(*Name[got]) == Fold(letter), "the node is the table's for that path");
    __CPROVER_assert(meta.IsDirectory == IsDirectory(Node[got]), "it is of the kind the server has");

    for (ULONG i = 0; i <= OTHERS; ++i)
    {
        __CPROVER_assert(Held[i] == (i == got ? 1 : 0), "the caller has one reference, on that node");
    }

    if (FRESH == got)
    {
        __CPROVER_assert(5 == Owed && 0 == Freed[FRESH], "a new node is kept");
        REACHED("an open made a node");
    }
    else
    {
        __CPROVER_assert(0 == Owed, "a node another thread got in first is used instead of a new one");
        REACHED("an open found a node");

        if (1 < LockTaken)
        {
            REACHED("another thread got in first");
        }
    }
}

void NodeTableReferenceHarness(void)
{
    WCHAR letter;
    const UNICODE_STRING path = { sizeof(WCHAR), sizeof(WCHAR), &letter };

    AnyTable();

    PCOMMON_CONTEXT node = BlorgNodeTableLookup(&path);

    if (!node)
    {
        for (ULONG i = 0; i < OTHERS; ++i)
        {
            __CPROVER_assert(!Linked[i] || Fold(*Name[i]) != Fold(letter), "a path in the table is found");
            __CPROVER_assert(0 == Held[i], "a miss references nothing");
        }

        REACHED("a lookup missed");
        return;
    }

    const ULONG got = IndexOf(node);

    __CPROVER_assert(Linked[got] && Fold(*Name[got]) == Fold(letter), "the node is the table's for that path");
    __CPROVER_assert(1 == Held[got] && 0 == Held[OTHERS - 1 - got], "the caller has one reference, on that node");

    BlorgNodeDereference(node);

    __CPROVER_assert(2 == LockTaken && !LockHeld, "each step is one hold of the lock");
    __CPROVER_assert(0 == Held[0] && 0 == Held[1], "the reference is given back");
    __CPROVER_assert(Freed[got] == (0 == RefsAfter[got] ? 1 : 0), "the last reference frees the node, and only it");

    if (Freed[got])
    {
        REACHED("the last reference went");
    }
    else
    {
        REACHED("another reference was left");
    }
}
