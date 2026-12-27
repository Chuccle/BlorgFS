#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"

#include "KernelModel.h"
#include "Scheduler.h"

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>

#include <strsafe.h>

BOOLEAN ShimTraceEnabled = FALSE;

VOID KeEnterCriticalRegion(VOID)
{
    KmRequireIrqlAtMost(APC_LEVEL, "KeEnterCriticalRegion");
}

VOID KeLeaveCriticalRegion(VOID) {}

#define SHIM_POOL_GUARD 0xA5A5A5A5A5A5A5A5ULL

typedef struct _SHIM_POOL_HEADER
{
    SIZE_T Size;
    ULONG Tag;
    ULONG Reserved;
    ULONG64 FrontGuard;
} SHIM_POOL_HEADER;

static volatile LONG PoolFailIndex = -1;
static volatile LONG PoolAllocationCounter = 0;

static PVOID WatchedBlock = NULL;
static volatile LONG* WatchedFlag = NULL;

static volatile LONG ShimHeapToken = 0;

static VOID NoteHeapAllocation(PVOID Block, SIZE_T Size)
{
    KmSchedNoteFootprint((const void*)&ShimHeapToken, sizeof(ShimHeapToken), 1);
    KmSchedNoteAllocation(Block, Size);
}

static VOID NoteHeapFree(PVOID Block, SIZE_T Size)
{
    KmSchedNoteFootprint((const void*)&ShimHeapToken, sizeof(ShimHeapToken), 1);
    KmSchedNoteFootprint(Block, Size, 1);
}

VOID ShimWatchFree(PVOID Block, volatile LONG* Flag)
{
    WatchedBlock = Block;
    WatchedFlag = Flag;
}

static VOID NoteFree(PVOID Block)
{
    if (Block && Block == WatchedBlock && WatchedFlag)
    {
        KmSchedNoteFootprint((const void*)WatchedFlag, sizeof(*WatchedFlag), 1);
        InterlockedExchange((LONG*)WatchedFlag, 1);
    }
}

static void ShimSuppressCrashDialogs(void)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
}

VOID ShimPoolFailAt(LONG Index)
{
    InterlockedExchange(&PoolFailIndex, Index);
    InterlockedExchange(&PoolAllocationCounter, 0);
}

LONG ShimPoolAllocations(VOID)
{
    return PoolAllocationCounter;
}

SIZE_T ShimPoolBlockSize(PVOID Block)
{
    return ((SHIM_POOL_HEADER*)Block - 1)->Size;
}

SIZE_T ShimPoolOutstanding(VOID)
{
    return (SIZE_T)KmObjectsLive(KmObjectPool);
}

static PVOID ShimAllocate(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag, BOOLEAN Zero)
{
    if (PagedPool == PoolType)
    {
        KmRequireIrqlAtMost(APC_LEVEL, "ExAllocatePool(PagedPool)");
    }
    else
    {
        KmRequireIrqlAtMost(DISPATCH_LEVEL, "ExAllocatePool(NonPagedPool)");
    }

    if (0 == NumberOfBytes)
    {
        return NULL;
    }

    NoteHeapAllocation(NULL, 0);

    LONG index = InterlockedIncrement(&PoolAllocationCounter) - 1;
    LONG failAt = PoolFailIndex;

    if (failAt >= 0 && index == failAt)
    {
        return NULL;
    }

    SHIM_POOL_HEADER* header =
        (SHIM_POOL_HEADER*)malloc(sizeof(SHIM_POOL_HEADER) + NumberOfBytes + sizeof(ULONG64));

    if (!header)
    {
        return NULL;
    }

    NoteHeapAllocation(header, sizeof(SHIM_POOL_HEADER) + NumberOfBytes + sizeof(ULONG64));

    header->Size = NumberOfBytes;
    header->Tag = Tag;
    header->Reserved = 0;
    header->FrontGuard = SHIM_POOL_GUARD;

    unsigned char* body = (unsigned char*)(header + 1);

    memset(body, Zero ? 0 : 0xCD, NumberOfBytes);

    const ULONG64 backGuard = SHIM_POOL_GUARD;
    memcpy(body + NumberOfBytes, &backGuard, sizeof(backGuard));

    KmObjectCreated(KmObjectPool);

    return body;
}

PVOID ExAllocatePoolZero(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    return ShimAllocate(PoolType, NumberOfBytes, Tag, TRUE);
}

PVOID ExAllocatePoolUninitialized(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag)
{
    return ShimAllocate(PoolType, NumberOfBytes, Tag, FALSE);
}

#define SHIM_QUARANTINE_DEPTH 512

static SHIM_POOL_HEADER* volatile Quarantine[SHIM_QUARANTINE_DEPTH];
static volatile LONG QuarantineNext = 0;

static void QuarantineOrFree(SHIM_POOL_HEADER* Header)
{
    const LONG slot =
        ((ULONG)InterlockedIncrement(&QuarantineNext) - 1) % SHIM_QUARANTINE_DEPTH;

    SHIM_POOL_HEADER* evicted =
        (SHIM_POOL_HEADER*)InterlockedExchangePointer((PVOID volatile*)&Quarantine[slot], Header);

    if (evicted)
    {
        free(evicted);
    }
}

VOID ExFreePool(PVOID P)
{
    if (!P)
    {
        return;
    }

    NoteFree(P);

    SHIM_POOL_HEADER* header = ((SHIM_POOL_HEADER*)P) - 1;

    NoteHeapFree(header, sizeof(*header) + header->Size + sizeof(ULONG64));
    KmSchedNoteFree(header);

    if (SHIM_POOL_GUARD != header->FrontGuard)
    {
        KmReportViolation(KmViolationPool,
            "pool block underrun or double free (tag %.4s)", (const char*)&header->Tag);
        return;
    }

    ULONG64 backGuard = 0;
    memcpy(&backGuard, ((unsigned char*)P) + header->Size, sizeof(backGuard));

    if (SHIM_POOL_GUARD != backGuard)
    {
        KmReportViolation(KmViolationPool,
            "pool block overrun past %zu bytes (tag %.4s)", header->Size, (const char*)&header->Tag);
    }

    memset(P, 0xDD, header->Size);
    header->FrontGuard = 0;

    KmObjectDestroyed(KmObjectPool);

    QuarantineOrFree(header);
}

VOID ExInitializeNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside, PVOID Allocate, PVOID Free, ULONG Flags, SIZE_T Size, ULONG Tag, USHORT Depth)
{
    (void)Allocate;
    (void)Free;
    (void)Flags;
    Lookaside->L.Size = (ULONG)Size;
    Lookaside->L.Tag = Tag;
    Lookaside->L.Depth = Depth;
    Lookaside->Outstanding = 0;
}

VOID ExDeleteNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside)
{
    if (Lookaside->Outstanding != 0)
    {
        KmReportViolation(KmViolationLifetime,
            "lookaside list deleted with %ld entries outstanding", Lookaside->Outstanding);
    }
}

// Not a free list: reuse would hide a use after free.
PVOID ExAllocateFromNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside)
{
    PVOID entry = ExAllocatePoolUninitialized(NonPagedPoolNx, Lookaside->L.Size, Lookaside->L.Tag);

    if (entry)
    {
        InterlockedIncrement(&Lookaside->Outstanding);
    }

    return entry;
}

VOID ExFreeToNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry)
{
    InterlockedDecrement(&Lookaside->Outstanding);
    ExFreePool(Entry);
}

static MM_SYSTEMSIZE ShimSystemSize = MmLargeSystem;

MM_SYSTEMSIZE MmQuerySystemSize(VOID)
{
    return ShimSystemSize;
}

typedef struct _SHIM_DPC_BRIDGE
{
    PKDEFERRED_ROUTINE Routine;
    PVOID Context;
} SHIM_DPC_BRIDGE;

static void ShimDpcTrampoline(KM_DPC* Dpc, void* Context, void* Arg1, void* Arg2)
{
    SHIM_DPC_BRIDGE* bridge = (SHIM_DPC_BRIDGE*)Context;

    bridge->Routine((PKDPC)Dpc, bridge->Context, Arg1, Arg2);
}

VOID KeInitializeDpc(PKDPC Dpc, PKDEFERRED_ROUTINE Routine, PVOID Context)
{
    SHIM_DPC_BRIDGE* bridge = (SHIM_DPC_BRIDGE*)calloc(1, sizeof(SHIM_DPC_BRIDGE));

    bridge->Routine = Routine;
    bridge->Context = Context;

    KmInitializeDpc((KM_DPC*)Dpc, ShimDpcTrampoline, bridge);
}

VOID KeInitializeTimer(PKTIMER Timer)
{
    KmInitializeTimer((KM_TIMER*)Timer);
}

BOOLEAN KeSetTimer(PKTIMER Timer, LARGE_INTEGER DueTime, PKDPC Dpc)
{
    return KmSetTimer((KM_TIMER*)Timer, DueTime.QuadPart, (KM_DPC*)Dpc);
}

BOOLEAN KeCancelTimer(PKTIMER Timer)
{
    return KmCancelTimer((KM_TIMER*)Timer);
}

VOID KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State)
{
    Event->Handle = CreateEventW(NULL, (NotificationEvent == Type), State, NULL);
}

LONG KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait)
{
    (void)Increment;
    (void)Wait;

    KmSchedNoteFootprint(Event, sizeof(*Event), 1);
    SetEvent(Event->Handle);
    return 0;
}

VOID KeClearEvent(PKEVENT Event)
{
    KmSchedNoteFootprint(Event, sizeof(*Event), 1);
    ResetEvent(Event->Handle);
}

NTSTATUS KeWaitForSingleObject(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alertable, PVOID Timeout)
{
    (void)Reason;
    (void)Mode;
    (void)Alertable;
    (void)Timeout;

    KmRequireIrqlAtMost(PASSIVE_LEVEL, "KeWaitForSingleObject");

    if (KmSchedActive())
    {
        KmReportViolation(KmViolationLifetime,
            "KeWaitForSingleObject under systematic exploration");
        return STATUS_SUCCESS;
    }

    PKEVENT event = (PKEVENT)Object;

    if (WAIT_OBJECT_0 != WaitForSingleObject(event->Handle, 30000))
    {
        KmReportViolation(KmViolationLifetime,
            "KeWaitForSingleObject timed out -- a drain never completed");
    }

    return STATUS_SUCCESS;
}

static volatile LONG MdlMappingFailPending = 0;
static volatile LONG WorkItemFailPending = 0;

static volatile LONG ShimMdlAllocationFailPending;

VOID ShimFailNextMdlAllocation(VOID)
{
    InterlockedExchange(&ShimMdlAllocationFailPending, 1);
}

VOID ShimFailNextMdlMapping(VOID)
{
    InterlockedExchange(&MdlMappingFailPending, 1);
}

PMDL IoAllocateMdl(PVOID Base, ULONG Length, BOOLEAN Secondary, BOOLEAN ChargeQuota, PVOID Irp)
{
    (void)Secondary;
    (void)ChargeQuota;

    if (InterlockedExchange(&ShimMdlAllocationFailPending, 0))
    {
        return NULL;
    }

    PMDL mdl = (PMDL)calloc(1, sizeof(MDL));

    NoteHeapAllocation(mdl, sizeof(MDL));

    if (!mdl)
    {
        return NULL;
    }

    mdl->Base = Base;
    mdl->Length = Length;

    KmObjectCreated(KmObjectMdl);

    if (Irp)
    {
        ((PIRP)Irp)->MdlAddress = mdl;
    }

    return mdl;
}

VOID ShimReleaseIrpMdl(PIRP Irp)
{
    if (!Irp || !Irp->MdlAddress)
    {
        return;
    }

    if (Irp->MdlAddress->Locked)
    {
        MmUnlockPages(Irp->MdlAddress);
    }

    IoFreeMdl(Irp->MdlAddress);
    Irp->MdlAddress = NULL;
}

VOID IoBuildPartialMdl(PMDL SourceMdl, PMDL TargetMdl, PVOID VirtualAddress, ULONG Length)
{
    if (!SourceMdl || !TargetMdl)
    {
        KmReportViolation(KmViolationLifetime, "IoBuildPartialMdl with a NULL MDL");
        return;
    }

    const unsigned char* sourceStart = (const unsigned char*)SourceMdl->Base;
    const unsigned char* sliceStart = (const unsigned char*)VirtualAddress;

    ULONG length = Length;

    if (0 == length)
    {
        length = (ULONG)(SourceMdl->Length - (SIZE_T)(sliceStart - sourceStart));
    }

    if (sliceStart < sourceStart ||
        (sliceStart + length) > (sourceStart + SourceMdl->Length))
    {
        KmReportViolation(KmViolationLifetime,
            "IoBuildPartialMdl slice falls outside the source MDL -- the partial would "
            "describe pages this request never locked");
        return;
    }

    TargetMdl->Base = VirtualAddress;
    TargetMdl->Length = length;

    // Not Locked: a partial MDL borrows the source's locks.
    TargetMdl->Locked = FALSE;
}

VOID IoFreeMdl(PMDL Mdl)
{
    if (!Mdl)
    {
        return;
    }

    if (Mdl->Locked)
    {
        KmReportViolation(KmViolationLifetime, "IoFreeMdl on an MDL whose pages are still locked");
    }

    KmObjectDestroyed(KmObjectMdl);
    NoteHeapFree(Mdl, sizeof(*Mdl));
    free(Mdl);
}

VOID MmProbeAndLockPages(PMDL Mdl, KPROCESSOR_MODE AccessMode, ULONG Operation)
{
    (void)AccessMode;
    (void)Operation;

    KmRequireIrqlAtMost(APC_LEVEL, "MmProbeAndLockPages");

    if (Mdl->Locked)
    {
        KmReportViolation(KmViolationLifetime, "MmProbeAndLockPages on an already-locked MDL");
    }

    Mdl->Locked = TRUE;
}

VOID MmUnlockPages(PMDL Mdl)
{
    if (!Mdl->Locked)
    {
        KmReportViolation(KmViolationLifetime, "MmUnlockPages on an MDL that is not locked");
        return;
    }

    Mdl->Locked = FALSE;
}

VOID MmBuildMdlForNonPagedPool(PMDL Mdl)
{
    Mdl->BuiltForNonPaged = TRUE;
}

PVOID MmGetSystemAddressForMdlSafe(PMDL Mdl, ULONG Priority)
{
    (void)Priority;

    if (InterlockedExchange(&MdlMappingFailPending, 0))
    {
        return NULL;
    }

    return Mdl ? Mdl->Base : NULL;
}

PIRP IoAllocateIrp(CCHAR StackSize, BOOLEAN ChargeQuota)
{
    (void)StackSize;
    (void)ChargeQuota;

    PIRP irp = (PIRP)calloc(1, sizeof(IRP) + sizeof(IO_STACK_LOCATION));

    NoteHeapAllocation(irp, sizeof(IRP) + sizeof(IO_STACK_LOCATION));

    if (irp)
    {
        irp->StackLocation = (PIO_STACK_LOCATION)(irp + 1);
        KmObjectCreated(KmObjectIrp);
    }

    return irp;
}

VOID IoFreeIrp(PIRP Irp)
{
    if (!Irp)
    {
        return;
    }

    if (Irp->Freed)
    {
        KmReportViolation(KmViolationLifetime, "IoFreeIrp on an already-freed IRP -- double free");
        return;
    }

    if (Irp->Outstanding)
    {
        KmReportViolation(KmViolationLifetime,
            "IoFreeIrp while the transport still owns the IRP -- use after free ahead");
    }

    Irp->Freed = TRUE;
    KmObjectDestroyed(KmObjectIrp);

    NoteHeapFree(Irp, sizeof(IRP) + sizeof(IO_STACK_LOCATION));
    free(Irp);
}

VOID IoSetCompletionRoutine(PIRP Irp, PIO_COMPLETION_ROUTINE Routine, PVOID Context, BOOLEAN Success, BOOLEAN Error, BOOLEAN Cancel)
{
    (void)Success;
    (void)Error;
    (void)Cancel;

    Irp->CompletionRoutine = Routine;
    Irp->CompletionContext = Context;
}

VOID IoCompleteRequest(PIRP Irp, CCHAR PriorityBoost)
{
    (void)PriorityBoost;

    Irp->CompletionCount++;

    if (Irp->Completed)
    {
        KmReportViolation(KmViolationLifetime, "IoCompleteRequest on an already-completed IRP");
        return;
    }

    Irp->Completed = TRUE;
    Irp->Outstanding = FALSE;

    if (Irp->CompletionRoutine)
    {
        Irp->CompletionRoutine(NULL, Irp, Irp->CompletionContext);
    }
}

BOOLEAN IoCancelIrp(PIRP Irp)
{
    if (Irp->Freed)
    {
        KmReportViolation(KmViolationLifetime, "IoCancelIrp on a freed IRP -- use after free");
        return FALSE;
    }

    Irp->Cancel = TRUE;

    return TRUE;
}

VOID IoMarkIrpPending(PIRP Irp)
{
    Irp->PendingReturned = TRUE;
}

BOOLEAN RtlEqualString(const STRING* String1, const STRING* String2, BOOLEAN CaseInSensitive)
{
    KmRequireIrqlAtMost(PASSIVE_LEVEL, "RtlEqualString");

    if (String1->Length != String2->Length)
    {
        return FALSE;
    }

    for (USHORT i = 0; i < String1->Length; ++i)
    {
        char a = String1->Buffer[i];
        char b = String2->Buffer[i];

        if (CaseInSensitive)
        {
            if (a >= 'A' && a <= 'Z') { a += 'a' - 'A'; }
            if (b >= 'A' && b <= 'Z') { b += 'a' - 'A'; }
        }

        if (a != b)
        {
            return FALSE;
        }
    }

    return TRUE;
}

NTSTATUS RtlUnicodeStringToUTF8String(PUTF8_STRING Destination, const UNICODE_STRING* Source, BOOLEAN AllocateDestination)
{
    KmRequireIrqlAtMost(PASSIVE_LEVEL, "RtlUnicodeStringToUTF8String");

    if (!AllocateDestination)
    {
        return STATUS_INVALID_PARAMETER;
    }

    int chars = (int)(Source->Length / sizeof(WCHAR));
    int needed = WideCharToMultiByte(CP_UTF8, 0, Source->Buffer, chars, NULL, 0, NULL, NULL);

    if (needed < 0 || needed > 0xFFFF)
    {
        return STATUS_INVALID_PARAMETER;
    }

    char* buffer = (char*)malloc((size_t)needed + 1);

    if (!buffer)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (needed > 0)
    {
        WideCharToMultiByte(CP_UTF8, 0, Source->Buffer, chars, buffer, needed, NULL, NULL);
    }

    buffer[needed] = '\0';

    Destination->Buffer = buffer;
    Destination->Length = (USHORT)needed;
    Destination->MaximumLength = (USHORT)(needed + 1);

    return STATUS_SUCCESS;
}

VOID RtlFreeUTF8String(PUTF8_STRING Utf8String)
{
    free(Utf8String->Buffer);
    Utf8String->Buffer = NULL;
    Utf8String->Length = 0;
    Utf8String->MaximumLength = 0;
}

NTSTATUS RtlUTF8ToUnicodeN(PWSTR Destination, ULONG MaxBytes, PULONG ActualBytes, const CHAR* Source, ULONG SourceBytes)
{
    int chars = MultiByteToWideChar(CP_UTF8, 0, Source, (int)SourceBytes, Destination, (int)(MaxBytes / sizeof(WCHAR)));

    if (0 == chars && SourceBytes > 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (ActualBytes)
    {
        *ActualBytes = (ULONG)(chars * sizeof(WCHAR));
    }

    return STATUS_SUCCESS;
}

NTSTATUS RtlStringCbLengthA(const char* Source, SIZE_T MaxLength, SIZE_T* Length)
{
    return SUCCEEDED(StringCbLengthA(Source, MaxLength, Length)) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

NTSTATUS RtlStringCbPrintfA(char* Destination, SIZE_T DestinationBytes, const char* Format, ...)
{
    KmRequireIrqlAtMost(PASSIVE_LEVEL, "RtlStringCbPrintfA(%wZ)");

    va_list args;
    va_start(args, Format);

    char* out = Destination;
    SIZE_T remaining = DestinationBytes;
    const char* cursor = Format;

    while (*cursor)
    {
        if (cursor[0] == '%' && cursor[1] == 'w' && cursor[2] == 'Z')
        {
            const UNICODE_STRING* value = va_arg(args, const UNICODE_STRING*);
            UTF8_STRING utf8;

            if (!NT_SUCCESS(RtlUnicodeStringToUTF8String(&utf8, value, TRUE)))
            {
                va_end(args);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            if (utf8.Length + 1u > remaining)
            {
                RtlFreeUTF8String(&utf8);
                va_end(args);
                return STATUS_BUFFER_OVERFLOW;
            }

            memcpy(out, utf8.Buffer, utf8.Length);
            out += utf8.Length;
            remaining -= utf8.Length;

            RtlFreeUTF8String(&utf8);
            cursor += 3;
            continue;
        }

        if (cursor[0] == '%')
        {
            char spec[16] = { 0 };
            int specLen = 0;

            spec[specLen++] = *cursor++;

            while (*cursor && specLen < 15 && !strchr("diouxXeEfgGaAcspn%", *cursor))
            {
                spec[specLen++] = *cursor++;
            }

            if (*cursor && specLen < 15)
            {
                spec[specLen++] = *cursor++;
            }

            int written = 0;

            if (0 == strcmp(spec, "%%"))
            {
                written = _snprintf_s(out, remaining, _TRUNCATE, "%%");
            }
            else if (strstr(spec, "s"))
            {
                written = _snprintf_s(out, remaining, _TRUNCATE, spec, va_arg(args, const char*));
            }
            else if (strstr(spec, "z") || strstr(spec, "I"))
            {
                written = _snprintf_s(out, remaining, _TRUNCATE, spec, va_arg(args, size_t));
            }
            else
            {
                written = _snprintf_s(out, remaining, _TRUNCATE, spec, va_arg(args, int));
            }

            if (written < 0)
            {
                va_end(args);
                return STATUS_BUFFER_OVERFLOW;
            }

            out += written;
            remaining -= (SIZE_T)written;
            continue;
        }

        if (remaining <= 1)
        {
            va_end(args);
            return STATUS_BUFFER_OVERFLOW;
        }

        *out++ = *cursor++;
        remaining--;
    }

    if (0 == remaining)
    {
        va_end(args);
        return STATUS_BUFFER_OVERFLOW;
    }

    *out = '\0';
    va_end(args);

    return STATUS_SUCCESS;
}

VOID ShimReset(VOID)
{
    ShimSuppressCrashDialogs();

    KmReset();
    ShimPoolFailAt(-1);
    ShimWatchFree(NULL, NULL);
    InterlockedExchange(&MdlMappingFailPending, 0);
    InterlockedExchange(&ShimMdlAllocationFailPending, 0);
    InterlockedExchange(&WorkItemFailPending, 0);
    ShimUserAccessFaultAt(-1);
}

struct _IO_WORKITEM
{
    PDEVICE_OBJECT DeviceObject;

    PIO_WORKITEM_ROUTINE Routine;
    PVOID Context;
    LONG Queued;
    struct _IO_WORKITEM* Next;
};

static PIO_WORKITEM WorkItemHead = NULL;
static PIO_WORKITEM WorkItemTail = NULL;
static CRITICAL_SECTION WorkItemCs;
static long WorkItemCsInit = 0;

static void EnsureWorkItemCs(void)
{
    if (0 == InterlockedCompareExchange(&WorkItemCsInit, 1, 0))
    {
        InitializeCriticalSection(&WorkItemCs);
        InterlockedExchange(&WorkItemCsInit, 2);
    }

    while (2 != InterlockedCompareExchange(&WorkItemCsInit, 2, 2))
    {
        Sleep(0);
    }
}

VOID ShimFailNextWorkItem(VOID)
{
    KmSchedNoteFootprint((const void*)&WorkItemFailPending, sizeof(WorkItemFailPending), 1);
    InterlockedExchange(&WorkItemFailPending, 1);
}

PIO_WORKITEM IoAllocateWorkItem(PDEVICE_OBJECT DeviceObject)
{
    KmSchedNoteFootprint((const void*)&WorkItemFailPending, sizeof(WorkItemFailPending), 1);

    if (InterlockedExchange(&WorkItemFailPending, 0))
    {
        return NULL;
    }

    PIO_WORKITEM item = (PIO_WORKITEM)calloc(1, sizeof(IO_WORKITEM));

    NoteHeapAllocation(item, sizeof(IO_WORKITEM));

    if (item)
    {
        item->DeviceObject = DeviceObject;
        KmObjectCreated(KmObjectWorkItem);
    }

    return item;
}

VOID IoFreeWorkItem(PIO_WORKITEM IoWorkItem)
{
    if (!IoWorkItem)
    {
        return;
    }

    if (IoWorkItem->Queued)
    {
        KmReportViolation(KmViolationLifetime,
            "IoFreeWorkItem on a still-queued work item -- the worker will run on freed memory");
    }

    KmObjectDestroyed(KmObjectWorkItem);
    NoteHeapFree(IoWorkItem, sizeof(*IoWorkItem));
    free(IoWorkItem);
}

// The kernel does not dedupe: queueing one twice corrupts its list.
VOID IoQueueWorkItem(PIO_WORKITEM IoWorkItem, PIO_WORKITEM_ROUTINE Routine, WORK_QUEUE_TYPE QueueType, PVOID Context)
{
    (void)QueueType;

    KmSchedNoteFootprint((const void*)&WorkItemHead, sizeof(WorkItemHead), 1);
    KmSchedNoteFootprint(IoWorkItem, sizeof(*IoWorkItem), 1);

    EnsureWorkItemCs();
    EnterCriticalSection(&WorkItemCs);

    if (IoWorkItem->Queued)
    {
        LeaveCriticalSection(&WorkItemCs);

        KmReportViolation(KmViolationLifetime,
            "IoQueueWorkItem on an already-queued work item -- caller's dedup is broken");
        return;
    }

    IoWorkItem->Routine = Routine;
    IoWorkItem->Context = Context;
    IoWorkItem->Queued = 1;
    IoWorkItem->Next = NULL;

    if (WorkItemTail)
    {
        WorkItemTail->Next = IoWorkItem;
    }
    else
    {
        WorkItemHead = IoWorkItem;
    }

    WorkItemTail = IoWorkItem;

    LeaveCriticalSection(&WorkItemCs);

    KmSchedNoteRelease((const void*)&WorkItemHead);
}

ULONG ShimPendingWorkItems(VOID)
{
    KmSchedNoteFootprint((const void*)&WorkItemHead, sizeof(WorkItemHead), 0);

    EnsureWorkItemCs();
    EnterCriticalSection(&WorkItemCs);

    ULONG count = 0;

    for (PIO_WORKITEM item = WorkItemHead; item; item = item->Next)
    {
        count++;
    }

    LeaveCriticalSection(&WorkItemCs);

    return count;
}

ULONG ShimDrainWorkItems(VOID)
{
    ULONG ran = 0;

    for (;;)
    {
        KmSchedNoteFootprint((const void*)&WorkItemHead, sizeof(WorkItemHead), 1);

        EnsureWorkItemCs();
        EnterCriticalSection(&WorkItemCs);

        PIO_WORKITEM item = WorkItemHead;

        if (item)
        {
            KmSchedNoteAcquire((const void*)&WorkItemHead);
            KmSchedNoteFootprint(item, sizeof(*item), 1);

            WorkItemHead = item->Next;

            if (!WorkItemHead)
            {
                WorkItemTail = NULL;
            }

            item->Queued = 0;
            item->Next = NULL;
        }

        LeaveCriticalSection(&WorkItemCs);

        if (!item)
        {
            return ran;
        }

        unsigned char saved = KmGetIrql();
        KmSetIrql(PASSIVE_LEVEL);

        item->Routine(item->DeviceObject, item->Context);

        KmSetIrql(saved);
        ran++;
    }
}

ULONG DbgPrintEx(ULONG ComponentId, ULONG Level, const char* Format, ...)
{
    (void)ComponentId;
    (void)Level;

    if (!ShimTraceEnabled)
    {
        return 0;
    }

    va_list args;
    va_start(args, Format);
    vprintf(Format, args);
    va_end(args);

    return 0;
}

PMDL ShimCreateMdl(PVOID Base, SIZE_T Length)
{
    PMDL mdl = (PMDL)calloc(1, sizeof(MDL));

    if (mdl)
    {
        mdl->Base = Base;
        mdl->Length = Length;
    }

    return mdl;
}

VOID ShimFreeMdl(PMDL Mdl)
{
    free(Mdl);
}

static volatile LONG UserAccessFaultIndex = -1;
static volatile LONG UserAccessCounter = 0;

VOID ShimUserAccessFaultAt(LONG Index)
{
    InterlockedExchange(&UserAccessFaultIndex, Index);
    InterlockedExchange(&UserAccessCounter, 0);
}

LONG ShimUserAccesses(VOID)
{
    return UserAccessCounter;
}

static VOID ShimUserAccess(KPROCESSOR_MODE Mode)
{
    if (KernelMode == Mode)
    {
        return;
    }

    LONG index = InterlockedIncrement(&UserAccessCounter) - 1;

    if (index == UserAccessFaultIndex)
    {
        RaiseException((DWORD)STATUS_ACCESS_VIOLATION, 0, 0, NULL);
    }
}

VOID CopyToMode(volatile VOID* Destination, const VOID* Source, SIZE_T Length, KPROCESSOR_MODE Mode)
{
    ShimUserAccess(Mode);
    memcpy((VOID*)Destination, Source, Length);
}

VOID WriteULongToMode(volatile ULONG* Destination, ULONG Value, KPROCESSOR_MODE Mode)
{
    ShimUserAccess(Mode);
    *Destination = Value;
}

static SIZE_T RemainingStack = 16 * 1024;
static BOOLEAN StackExpansionFailPending = FALSE;

SIZE_T IoGetRemainingStackSize(VOID)
{
    return RemainingStack;
}

VOID ShimSetRemainingStack(SIZE_T Bytes)
{
    RemainingStack = Bytes;
}

VOID ShimFailNextStackExpansion(VOID)
{
    StackExpansionFailPending = TRUE;
}

NTSTATUS KeExpandKernelStackAndCalloutEx(
    PEXPAND_STACK_CALLOUT Callout,
    PVOID Parameter,
    SIZE_T Size,
    BOOLEAN Wait,
    PVOID Context)
{
    (void)Wait;
    (void)Context;

    if (StackExpansionFailPending)
    {
        StackExpansionFailPending = FALSE;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    SIZE_T saved = RemainingStack;
    RemainingStack += Size;

    Callout(Parameter);

    RemainingStack = saved;

    return STATUS_SUCCESS;
}

NTSTATUS IoCsqInitialize(
    PIO_CSQ Csq,
    IO_CSQ_INSERT_IRP* CsqInsertIrp,
    IO_CSQ_REMOVE_IRP* CsqRemoveIrp,
    IO_CSQ_PEEK_NEXT_IRP* CsqPeekNextIrp,
    IO_CSQ_ACQUIRE_LOCK* CsqAcquireLock,
    IO_CSQ_RELEASE_LOCK* CsqReleaseLock,
    IO_CSQ_COMPLETE_CANCELED_IRP* CsqCompleteCanceledIrp)
{
    Csq->CsqInsertIrp = CsqInsertIrp;
    Csq->CsqRemoveIrp = CsqRemoveIrp;
    Csq->CsqPeekNextIrp = CsqPeekNextIrp;
    Csq->CsqAcquireLock = CsqAcquireLock;
    Csq->CsqReleaseLock = CsqReleaseLock;
    Csq->CsqCompleteCanceledIrp = CsqCompleteCanceledIrp;

    return STATUS_SUCCESS;
}

VOID IoCsqInsertIrp(PIO_CSQ Csq, PIRP Irp, PIO_CSQ_IRP_CONTEXT Context)
{
    KIRQL irql = 0;

    Csq->CsqAcquireLock(Csq, &irql);

    IoMarkIrpPending(Irp);
    Irp->Tail.Overlay.DriverContext[3] = Context ? (PVOID)Context : (PVOID)Csq;
    Csq->CsqInsertIrp(Csq, Irp);

    Csq->CsqReleaseLock(Csq, irql);
}

PIRP IoCsqRemoveNextIrp(PIO_CSQ Csq, PVOID PeekContext)
{
    KIRQL irql = 0;

    Csq->CsqAcquireLock(Csq, &irql);

    PIRP irp = Csq->CsqPeekNextIrp(Csq, NULL, PeekContext);

    if (irp)
    {
        Csq->CsqRemoveIrp(Csq, irp);
        irp->Tail.Overlay.DriverContext[3] = NULL;
    }

    Csq->CsqReleaseLock(Csq, irql);

    return irp;
}

PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP Irp)
{
    return Irp->StackLocation;
}

static OBJECT_TYPE* PsThreadTypeObject = NULL;
POBJECT_TYPE* PsThreadType = &PsThreadTypeObject;

static OBJECT_TYPE* IoFileObjectTypeObject = (OBJECT_TYPE*)&IoFileObjectTypeObject;
POBJECT_TYPE* IoFileObjectType = &IoFileObjectTypeObject;

static volatile LONG64 PerformanceTicks = 0;

LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER PerformanceFrequency)
{
    if (PerformanceFrequency)
    {
        PerformanceFrequency->QuadPart = 10000000;
    }

    LARGE_INTEGER now;
    now.QuadPart = InterlockedIncrement64(&PerformanceTicks);
    return now;
}

VOID ShimAdvancePerformanceCounter(LONG64 Ticks)
{
    InterlockedExchangeAdd64(&PerformanceTicks, Ticks);
}

PETHREAD PsGetCurrentThread(VOID)
{
    return (PETHREAD)(ULONG_PTR)KmSchedThreadId();
}

PEPROCESS PsGetCurrentProcess(VOID)
{
    return (PEPROCESS)(ULONG_PTR)GetCurrentProcessId();
}

PIRP IoGetTopLevelIrp(VOID)
{
    return (PIRP)KmGetThreadScratch(0);
}

VOID IoSetTopLevelIrp(PIRP Irp)
{
    KmSetThreadScratch(0, Irp);
}

BOOLEAN FsRtlFastCheckLockForRead(
    PFILE_LOCK FileLock, PLARGE_INTEGER FileOffset, PLARGE_INTEGER Length,
    ULONG Key, PFILE_OBJECT FileObject, PVOID ProcessId)
{
    (void)FileLock; (void)FileOffset; (void)Length;
    (void)Key; (void)FileObject; (void)ProcessId;
    return TRUE;
}

BOOLEAN FsRtlFastCheckLockForWrite(
    PFILE_LOCK FileLock, PLARGE_INTEGER FileOffset, PLARGE_INTEGER Length,
    ULONG Key, PFILE_OBJECT FileObject, PVOID ProcessId)
{
    (void)FileLock; (void)FileOffset; (void)Length;
    (void)Key; (void)FileObject; (void)ProcessId;
    return TRUE;
}

typedef struct _SHIM_SID
{
    UCHAR Revision;
    UCHAR SubAuthorityCount;
    SID_IDENTIFIER_AUTHORITY IdentifierAuthority;
    ULONG SubAuthority[2];
} SHIM_SID;

static SHIM_SID ShimLocalSystemSid = { SID_REVISION, 1, SECURITY_NT_AUTHORITY, { SECURITY_LOCAL_SYSTEM_RID } };
static SHIM_SID ShimAliasAdminsSid = { SID_REVISION, 2, SECURITY_NT_AUTHORITY, { SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS } };
static SHIM_SID ShimAliasUsersSid = { SID_REVISION, 2, SECURITY_NT_AUTHORITY, { SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_USERS } };

static SE_EXPORTS ShimSeExports =
{
    .SeLocalSystemSid = &ShimLocalSystemSid,
    .SeAliasAdminsSid = &ShimAliasAdminsSid,
    .SeAliasUsersSid = &ShimAliasUsersSid,
};

PSE_EXPORTS SeExports = &ShimSeExports;
