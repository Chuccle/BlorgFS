#include "..\..\Driver.h"

static int PushLockState[64];

static int PushLockSlot(PEX_PUSH_LOCK Lock)
{
    return (int)(((ULONG_PTR)Lock >> 3) % 64);
}

VOID ExInitializePushLock(PEX_PUSH_LOCK Lock)
{
    PushLockState[PushLockSlot(Lock)] = 0;
}

VOID ExAcquirePushLockExclusive(PEX_PUSH_LOCK Lock)
{
    int slot = PushLockSlot(Lock);

    __CPROVER_atomic_begin();
    __CPROVER_assume(PushLockState[slot] == 0);
    PushLockState[slot] = -1;
    __CPROVER_atomic_end();
}

VOID ExReleasePushLockExclusive(PEX_PUSH_LOCK Lock)
{
    int slot = PushLockSlot(Lock);

    __CPROVER_atomic_begin();
    PushLockState[slot] = 0;
    __CPROVER_atomic_end();
}

VOID ExAcquirePushLockShared(PEX_PUSH_LOCK Lock)
{
    int slot = PushLockSlot(Lock);

    __CPROVER_atomic_begin();
    __CPROVER_assume(PushLockState[slot] >= 0);
    PushLockState[slot] = PushLockState[slot] + 1;
    __CPROVER_atomic_end();
}

VOID ExReleasePushLockShared(PEX_PUSH_LOCK Lock)
{
    int slot = PushLockSlot(Lock);

    __CPROVER_atomic_begin();
    PushLockState[slot] = PushLockState[slot] - 1;
    __CPROVER_atomic_end();
}

static int ResourceState[8];

static int ResourceSlot(PERESOURCE Resource)
{
    return (int)(((ULONG_PTR)Resource >> 3) % 8);
}

NTSTATUS ExInitializeResourceLite(PERESOURCE Resource)
{
    ResourceState[ResourceSlot(Resource)] = 0;
    return STATUS_SUCCESS;
}

NTSTATUS ExDeleteResourceLite(PERESOURCE Resource)
{
    (void)Resource;
    return STATUS_SUCCESS;
}

BOOLEAN ExAcquireResourceExclusiveLite(PERESOURCE Resource, BOOLEAN Wait)
{
    int slot = ResourceSlot(Resource);

    (void)Wait;

    __CPROVER_atomic_begin();
    __CPROVER_assume(ResourceState[slot] == 0);
    ResourceState[slot] = -1;
    __CPROVER_atomic_end();

    return TRUE;
}

BOOLEAN ExAcquireResourceSharedLite(PERESOURCE Resource, BOOLEAN Wait)
{
    int slot = ResourceSlot(Resource);

    (void)Wait;

    __CPROVER_atomic_begin();
    __CPROVER_assume(ResourceState[slot] >= 0);
    ResourceState[slot] = ResourceState[slot] + 1;
    __CPROVER_atomic_end();

    return TRUE;
}

VOID ExReleaseResourceLite(PERESOURCE Resource)
{
    int slot = ResourceSlot(Resource);

    __CPROVER_atomic_begin();
    ResourceState[slot] = (ResourceState[slot] < 0) ? 0 : ResourceState[slot] - 1;
    __CPROVER_atomic_end();
}

VOID KeEnterCriticalRegion(VOID) { }
VOID KeLeaveCriticalRegion(VOID) { }
VOID FsRtlEnterFileSystem(VOID) { }
VOID FsRtlExitFileSystem(VOID) { }

VOID ExInitializeFastMutex(PFAST_MUTEX FastMutex) { (void)FastMutex; }

PVOID CbmcWatchedNode = NULL;
volatile int CbmcNodeFreed = 0;

static unsigned char CbmcNodeStorage[4096];
static unsigned char CbmcNonPagedStorage[1024];
static unsigned char CbmcNameStorage[256];
static int CbmcNodeTaken = 0;
static int CbmcNonPagedTaken = 0;

PVOID ExAllocateFromPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside)
{
    (void)Lookaside;

    if (CbmcNodeTaken)
    {
        return NULL;
    }

    CbmcNodeTaken = 1;
    return CbmcNodeStorage;
}

VOID ExFreeToPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry)
{
    (void)Lookaside;

    if (Entry == CbmcWatchedNode)
    {
        CbmcNodeFreed = 1;
    }
}

PVOID ExAllocateFromNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside)
{
    (void)Lookaside;

    if (CbmcNonPagedTaken)
    {
        return NULL;
    }

    CbmcNonPagedTaken = 1;
    return CbmcNonPagedStorage;
}

VOID ExFreeToNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry)
{
    (void)Lookaside;
    (void)Entry;
}

PVOID ExAllocatePoolZero(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    (void)PoolType;
    (void)Tag;

    if (NumberOfBytes > sizeof(CbmcNameStorage))
    {
        return NULL;
    }

    for (SIZE_T i = 0; i < sizeof(CbmcNameStorage); i++)
    {
        CbmcNameStorage[i] = 0;
    }

    return CbmcNameStorage;
}

PVOID ExAllocatePoolUninitialized(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    return ExAllocatePoolZero(PoolType, NumberOfBytes, Tag);
}

VOID ExFreePool(PVOID P) { (void)P; }

VOID ExInitializeNPagedLookasideList(PNPAGED_LOOKASIDE_LIST L, PVOID A, PVOID F, ULONG Fl, SIZE_T S, ULONG T, USHORT D)
{
    (void)A; (void)F; (void)Fl; (void)D;
    L->L.Size = (ULONG)S;
    L->L.Tag = T;
}

VOID ExInitializePagedLookasideList(PPAGED_LOOKASIDE_LIST L, PVOID A, PVOID F, ULONG Fl, SIZE_T S, ULONG T, USHORT D)
{
    ExInitializeNPagedLookasideList(L, A, F, Fl, S, T, D);
}

VOID ExDeleteNPagedLookasideList(PNPAGED_LOOKASIDE_LIST L) { (void)L; }
VOID ExDeletePagedLookasideList(PPAGED_LOOKASIDE_LIST L) { (void)L; }

VOID FsRtlSetupAdvancedHeader(PVOID Header, PFAST_MUTEX FastMutex)
{
    PFSRTL_ADVANCED_FCB_HEADER header = (PFSRTL_ADVANCED_FCB_HEADER)Header;

    header->FastMutex = FastMutex;
    InitializeListHead(&header->FilterContexts);
}

VOID FsRtlTeardownPerStreamContexts(PFSRTL_ADVANCED_FCB_HEADER H) { (void)H; }
VOID FsRtlInitializeFileLock(PFILE_LOCK F, PVOID C, PVOID U) { (void)F; (void)C; (void)U; }
VOID FsRtlUninitializeFileLock(PFILE_LOCK F) { (void)F; }
VOID FsRtlInitializeOplock(POPLOCK O) { (void)O; }
VOID FsRtlUninitializeOplock(POPLOCK O) { (void)O; }

void BlorgReleaseDirectoryInfo(PDIRECTORY_INFO D) { (void)D; }

NTSTATUS RtlHashUnicodeString(const UNICODE_STRING* S, BOOLEAN C, ULONG A, PULONG Out)
{
    (void)S; (void)C; (void)A;
    *Out = 0;
    return STATUS_SUCCESS;
}

BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING* A, const UNICODE_STRING* B, BOOLEAN CaseInsensitive)
{
    (void)CaseInsensitive;
    return (BOOLEAN)(A->Length == B->Length);
}

WCHAR RtlUpcaseUnicodeChar(WCHAR C) { return C; }

PIO_WORKITEM IoAllocateWorkItem(PDEVICE_OBJECT D) { (void)D; return (PIO_WORKITEM)CbmcNameStorage; }
VOID IoFreeWorkItem(PIO_WORKITEM W) { (void)W; }

volatile int CbmcWorkItemQueued = 0;

VOID IoQueueWorkItem(PIO_WORKITEM W, PVOID R, WORK_QUEUE_TYPE Q, PVOID C)
{
    (void)W; (void)R; (void)Q; (void)C;
    CbmcWorkItemQueued = 1;
}

NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE W, BOOLEAN A, PLARGE_INTEGER I)
{
    (void)W; (void)A; (void)I;
    return STATUS_SUCCESS;
}

NTSTATUS FsRtlDissectName(UNICODE_STRING Path, PUNICODE_STRING First, PUNICODE_STRING Rest)
{
    *First = Path;
    Rest->Length = 0;
    Rest->MaximumLength = 0;
    Rest->Buffer = NULL;
    return STATUS_SUCCESS;
}

extern PLIST_ENTRY CbmcProofBucketList;

void RemoveEntryList(PLIST_ENTRY Entry)
{
    CbmcProofBucketList->Flink = CbmcProofBucketList;
    CbmcProofBucketList->Blink = CbmcProofBucketList;

    Entry->Flink = NULL;
    Entry->Blink = NULL;
}

volatile int CbmcReapDeferred = 0;

void PushEntryList(PSINGLE_LIST_ENTRY Head, PSINGLE_LIST_ENTRY Entry)
{
    (void)Head;
    (void)Entry;

    CbmcReapDeferred = 1;
}
