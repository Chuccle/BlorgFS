//
// Implementation of the NT substitute declared in NtShim.h. Anything with
// an IRQL contract routes through the model so the contract is checked
// rather than documented.
//

//
// This is scaffolding, not driver code: its atomics must not become
// scheduling points (see NtShim.h).
//
#define BLORGFS_SHIM_INTERNAL

#include "..\..\src\Driver.h"

// Declared explicitly rather than relying on Driver.h's include order:
// some harnesses (ClientFuzz) compile this file without the full driver
// header chain, and an undeclared KmGetThreadScratch would be assumed
// to return int -- truncating a pointer on x64.
#include "KernelModel.h"
#include "Scheduler.h"

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>

#include <strsafe.h>

BOOLEAN ShimTraceEnabled = FALSE;

//
// Kernel APCs are disabled by the driver's own entry points, and a test that
// calls past them is standing in for one, so a lock taken with APCs enabled
// is reported only where nothing can have disabled them for the driver: on
// the thread of a work item or a network completion.
//
VOID KeEnterCriticalRegion(VOID)
{
    KmRequireIrqlAtMost(APC_LEVEL, "KeEnterCriticalRegion");
    KmApcState()->Disabled++;
}

VOID KeLeaveCriticalRegion(VOID)
{
    KmApcState()->Disabled--;
}

BOOLEAN KeAreApcsDisabled(VOID)
{
    const KM_APC_STATE* apc = KmApcState();

    return !apc->OnBareThread || apc->Disabled > 0;
}

VOID ShimRequireApcsDisabled(const char* Api)
{
    if (!KeAreApcsDisabled())
    {
        KmReportViolation(KmViolationIrql, "%s called with kernel APCs enabled", Api);
    }
}

KM_APC_STATE ShimEnterBareThread(VOID)
{
    KM_APC_STATE* apc = KmApcState();
    const KM_APC_STATE outer = *apc;

    apc->Disabled = 0;
    apc->OnBareThread = TRUE;

    return outer;
}

VOID ShimLeaveBareThread(KM_APC_STATE Outer)
{
    KM_APC_STATE* apc = KmApcState();

    if (0 != apc->Disabled)
    {
        KmReportViolation(KmViolationIrql, "a routine returned %ld critical regions off balance", apc->Disabled);
    }

    *apc = Outer;
}

///////////////////////////////////////////////////////////////////////////
// Pool
///////////////////////////////////////////////////////////////////////////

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

//
// Allocation and free reach shared state -- which address comes back,
// the failure-injection count, the quarantine -- so for the partial-order
// reduction every step that does either writes this token, and a free
// also writes the block it gives up. The scheduler is told about each
// block, so footprints can name memory in it the same way every replay.
//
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

//
// A crashing sandbox binary must fail the run, not stop it. Without this
// a fault raises Windows Error Reporting and the process sits on a modal
// dialog until someone dismisses it -- which in a test loop means dozens
// of dialogs and no results.
//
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
    //
    // Paged pool cannot be touched above APC_LEVEL, and allocating it at
    // DISPATCH is the bug that produces a paged-memory bugcheck later,
    // far from the cause. Checking at the allocation is what puts the
    // diagnostic on the offending line.
    //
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

    //
    // Uninitialized pool is not zeroed in the kernel. Poisoning it makes
    // code that accidentally relies on zeroing fail here rather than
    // working by luck until a machine under memory pressure hands back a
    // dirty page.
    //
    memset(body, Zero ? 0 : 0xCD, NumberOfBytes);

    //
    // The tail guard is written unaligned on purpose -- it sits exactly at
    // the end of the caller's block, so a one-byte overrun trips it.
    //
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

//
// Freed blocks are held poisoned rather than returned to the CRT, for a
// bounded window.
//
// The point is diagnosis. A use-after-free on memory the CRT has taken
// back faults, and a fault says only "something touched bad memory" from
// a stack that has already left the interesting code. Keeping the block
// mapped and full of 0xDD means the read returns a value instead, so the
// test that asserts on that value reports what actually went wrong -- a
// node used after it was freed -- at the line that used it.
//
// Bounded because an unbounded quarantine is a leak: systematic
// exploration replays a body thousands of times and would hold every
// block from every replay.
//
#define SHIM_QUARANTINE_DEPTH 512

static SHIM_POOL_HEADER* volatile Quarantine[SHIM_QUARANTINE_DEPTH];
static volatile LONG QuarantineNext = 0;

//
// Interlocked, because frees race. Claiming the slot with an atomic
// increment and swapping the occupant out with an atomic exchange is what
// stops two concurrent frees taking the same slot and both releasing the
// block they evicted -- a double free, which corrupts the CRT heap and
// surfaces as an intermittent crash somewhere else entirely.
//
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

//
// Both guards are checked on the way out, so an overrun or an underrun is
// attributed to the block it corrupted rather than to whatever allocation
// happens to fail next. The body is poisoned before the underlying free so
// a read through a stale pointer sees an obviously wrong value instead of
// the object that used to be there.
//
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

    KmReleaseSpinLocksIn(P, header->Size);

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

//
// Deliberately NOT a free list: every entry is a fresh guarded allocation.
// A real lookaside hands back recently-freed memory, which is precisely
// how a use-after-free stays invisible -- the stale pointer still points
// at a plausible object. Fresh blocks plus the guards turn that into an
// immediate, attributable failure.
//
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

///////////////////////////////////////////////////////////////////////////
// Timers and DPCs
///////////////////////////////////////////////////////////////////////////

typedef struct _SHIM_DPC_BRIDGE
{
    PKDEFERRED_ROUTINE Routine;
    PVOID Context;
} SHIM_DPC_BRIDGE;

//
// KM_DPC carries a single void* context, but a KDEFERRED_ROUTINE wants
// both its own context and the DPC pointer. The bridge is stored in the
// KM_DPC's context slot and unpacked here.
//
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
    KmSchedAtomicYield();
    KmSchedNoteFootprint(Timer, sizeof(*Timer), 1);

    return KmSetTimer((KM_TIMER*)Timer, DueTime.QuadPart, (KM_DPC*)Dpc);
}

BOOLEAN KeCancelTimer(PKTIMER Timer)
{
    KmSchedAtomicYield();
    KmSchedNoteFootprint(Timer, sizeof(*Timer), 1);

    return KmCancelTimer((KM_TIMER*)Timer);
}

///////////////////////////////////////////////////////////////////////////
// Events
///////////////////////////////////////////////////////////////////////////

static SRWLOCK EventLock = SRWLOCK_INIT;
static CONDITION_VARIABLE EventSignalled = CONDITION_VARIABLE_INIT;

VOID KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State)
{
    Event->AutoReset = (SynchronizationEvent == Type);
    Event->Signalled = State;
}

LONG KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait)
{
    (void)Increment;
    (void)Wait;

    KmSchedAtomicYield();
    KmSchedNoteFootprint(Event, 1, 1);

    AcquireSRWLockExclusive(&EventLock);
    const LONG previous = Event->Signalled;
    Event->Signalled = 1;
    ReleaseSRWLockExclusive(&EventLock);
    WakeAllConditionVariable(&EventSignalled);

    KmSchedNoteRelease(Event);

    return previous;
}

VOID KeClearEvent(PKEVENT Event)
{
    KmSchedAtomicYield();
    KmSchedNoteFootprint(Event, 1, 1);

    AcquireSRWLockExclusive(&EventLock);
    Event->Signalled = 0;
    ReleaseSRWLockExclusive(&EventLock);
}

static int EventSignalledPredicate(void* Context)
{
    return 0 != ((PKEVENT)Context)->Signalled;
}

static void EventClaim(void* Context)
{
    PKEVENT event = (PKEVENT)Context;

    KmSchedNoteAcquire(event);

    if (event->AutoReset)
    {
        event->Signalled = 0;
    }
}

//
// Object is an event, or a system thread, which starts with one
// (DispatchModel.c).
//
// A wait with a timeout polls: it is answered as things stand when it is
// reached. Under exploration that loses nothing, since the schedules where
// the signal comes first are explored too, but a body must not leave a loop
// of such waits with nothing to end it. A wait without one blocks, as a step
// of the exploration or for real.
//
NTSTATUS KeWaitForSingleObject(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    (void)Reason;
    (void)Mode;
    (void)Alertable;

    PKEVENT event = (PKEVENT)Object;

    KmRequireIrqlAtMost(PASSIVE_LEVEL, "KeWaitForSingleObject");

    if (KmSchedActive())
    {
        KmSchedAtomicYield();
        KmSchedNoteFootprint(event, 1, 1);

        if (Timeout && !event->Signalled)
        {
            return STATUS_TIMEOUT;
        }

        KmSchedWaitUntilClaim(EventSignalledPredicate, event, EventClaim, event, "event");
        return STATUS_SUCCESS;
    }

    //
    // Bounded rather than INFINITE: a driver bug that never signals
    // should fail the test with a diagnostic, not hang the suite until
    // someone kills it.
    //
    const ULONGLONG deadline = GetTickCount64() + 30000;
    NTSTATUS status = STATUS_SUCCESS;

    AcquireSRWLockExclusive(&EventLock);

    while (!event->Signalled)
    {
        const ULONGLONG now = GetTickCount64();

        if (Timeout || now >= deadline)
        {
            status = STATUS_TIMEOUT;
            break;
        }

        SleepConditionVariableSRW(&EventSignalled, &EventLock, (DWORD)(deadline - now), 0);
    }

    if (STATUS_SUCCESS == status && event->AutoReset)
    {
        event->Signalled = 0;
    }

    ReleaseSRWLockExclusive(&EventLock);

    if (STATUS_SUCCESS != status && !Timeout)
    {
        KmReportViolation(KmViolationLifetime,
            "KeWaitForSingleObject timed out -- a drain never completed");
        return STATUS_SUCCESS;
    }

    return status;
}

///////////////////////////////////////////////////////////////////////////
// MDLs
///////////////////////////////////////////////////////////////////////////

static volatile LONG MdlMappingFailPending = 0;
static volatile LONG WorkItemFailPending = 0;

static volatile LONG ShimMdlAllocationFailPending;

//
// MDLs allocate independently of pool buffers. Exercise rollback after a
// fill owns its slot and buffer but cannot allocate its final descriptor.
//
VOID ShimFailNextMdlAllocation(VOID)
{
    InterlockedExchange(&ShimMdlAllocationFailPending, 1);
}

VOID ShimFailNextMdlMapping(VOID)
{
    InterlockedExchange(&MdlMappingFailPending, 1);
}

//
// The Irp parameter is not decoration: the real IoAllocateMdl attaches the
// MDL to Irp->MdlAddress, and BlorgLockUserBuffer depends on that -- it
// never assigns MdlAddress itself, it only clears it on failure. A shim
// that ignored Irp left MdlAddress NULL, so every posted read, write and
// directory query in the sandbox ran the raw-user-pointer branch instead
// of the locked one, and leaked the MDL it had just built.
//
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

//
// Stands in for the MDL teardown IoCompleteRequest performs, for the tests
// that drive a dispatch or post path directly and so never complete the
// IRP they built.
//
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

    //
    // Deliberately not marked Locked: a partial MDL borrows the source's
    // page locks and must be freed with IoFreeMdl alone. Marking it would
    // make the free look like a leak of a locked MDL.
    //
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

VOID MmProbeAndLockPages(PMDL Mdl, KPROCESSOR_MODE AccessMode, LOCK_OPERATION Operation)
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

///////////////////////////////////////////////////////////////////////////
// IRPs
///////////////////////////////////////////////////////////////////////////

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

//
// The request this thread's dispatch routine was handed and has not yet
// returned from.
//
#define DISPATCHING_SLOT 1

//
// How much of its buffer a request lets the driver answer with, or MAXULONG
// for one whose Information is not a count of bytes returned.
//
static ULONG ReplyRoom(const IO_STACK_LOCATION* IrpSp)
{
    switch (IrpSp->MajorFunction)
    {
        case IRP_MJ_READ:                     return IrpSp->Parameters.Read.Length;
        case IRP_MJ_QUERY_INFORMATION:        return IrpSp->Parameters.QueryFile.Length;
        case IRP_MJ_QUERY_VOLUME_INFORMATION: return IrpSp->Parameters.QueryVolume.Length;
        case IRP_MJ_DIRECTORY_CONTROL:        return IrpSp->Parameters.QueryDirectory.Length;
        case IRP_MJ_DEVICE_CONTROL:           return IrpSp->Parameters.DeviceIoControl.OutputBufferLength;
        case IRP_MJ_FILE_SYSTEM_CONTROL:      return IrpSp->Parameters.FileSystemControl.OutputBufferLength;
        default:                              return MAXULONG;
    }
}

//
// What the I/O manager relies on when a driver gives a request back. One
// that outlives its dispatch routine must have been marked pending. No
// status may say it is still in progress. The bytes it claims are copied to
// the caller unless the status is an error, so more than the buffer holds
// would hand over pool past its end. No lock may be held, since a filter
// above runs its own code here, and may send another request.
//
static void RequireCompletable(PIRP Irp)
{
    if (KmLocksHeld() > 0)
    {
        KmReportViolation(KmViolationLockOrder, "IoCompleteRequest with a lock held");
    }

    if (STATUS_PENDING == Irp->IoStatus.Status)
    {
        KmReportViolation(KmViolationLifetime, "IoCompleteRequest with STATUS_PENDING in the IRP");
    }

    if (!Irp->Dispatched)
    {
        return;
    }

    if (KmGetThreadScratch(DISPATCHING_SLOT) != Irp && !BooleanFlagOn(Irp->StackLocation->Control, SL_PENDING_RETURNED))
    {
        KmReportViolation(KmViolationLifetime, "an IRP completed after its dispatch routine without being marked pending");
    }

    if (!NT_ERROR(Irp->IoStatus.Status) && Irp->IoStatus.Information > ReplyRoom(Irp->StackLocation))
    {
        KmReportViolation(KmViolationLifetime, "an IRP completed with more bytes than its buffer holds");
    }
}

//
// Only the IRPs the driver allocates have a completion routine here. It must
// keep the IRP, which has nowhere further to go, and may have freed it.
//
// The I/O manager frees any other once it is completed. The test keeps the
// IRP to look at its result, so what a driver still holding the stack
// location could follow is poisoned instead.
//
VOID IoCompleteRequest(PIRP Irp, CCHAR PriorityBoost)
{
    (void)PriorityBoost;

    KmRequireIrqlAtMost(DISPATCH_LEVEL, "IoCompleteRequest");

    Irp->CompletionCount++;

    if (Irp->Completed)
    {
        KmReportViolation(KmViolationLifetime, "IoCompleteRequest on an already-completed IRP");
        return;
    }

    RequireCompletable(Irp);

    if (Irp->Dispatched)
    {
        KmSchedNoteFootprint(Irp, sizeof(*Irp), 1);

        memset(&Irp->StackLocation->FileObject, 0xDD, sizeof(Irp->StackLocation->FileObject));
        memset(&Irp->StackLocation->DeviceObject, 0xDD, sizeof(Irp->StackLocation->DeviceObject));
        memset(&Irp->StackLocation->Parameters, 0xDD, sizeof(Irp->StackLocation->Parameters));
    }

    Irp->Completed = TRUE;
    Irp->Outstanding = FALSE;

    if (Irp->CompletionRoutine && STATUS_MORE_PROCESSING_REQUIRED != Irp->CompletionRoutine(NULL, Irp, Irp->CompletionContext))
    {
        KmReportViolation(KmViolationLifetime,
            "the completion routine of an IRP the driver allocated let the I/O manager complete it");
    }
}

//
// STATUS_PENDING and the mark go together: either without the other has the
// request finished twice or never. Any other status is the one the IRP was
// completed with, and it was completed.
//
// The IRP is the test's own, so it is there to look at however soon another
// thread completed it.
//
NTSTATUS ShimCallDriver(PDRIVER_DISPATCH Dispatch, PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    void* const outer = KmGetThreadScratch(DISPATCHING_SLOT);

    Irp->Dispatched = TRUE;
    KmSetThreadScratch(DISPATCHING_SLOT, Irp);

    const NTSTATUS status = Dispatch(DeviceObject, Irp);

    KmSetThreadScratch(DISPATCHING_SLOT, outer);

    const BOOLEAN marked = BooleanFlagOn(Irp->StackLocation->Control, SL_PENDING_RETURNED);

    if ((STATUS_PENDING == status) != marked)
    {
        KmReportViolation(KmViolationLifetime, marked ?
            "a dispatch routine marked its IRP pending and returned another status" :
            "a dispatch routine returned STATUS_PENDING for an IRP it did not mark");
    }

    if (STATUS_PENDING != status && (!Irp->Completed || status != Irp->IoStatus.Status))
    {
        KmReportViolation(KmViolationLifetime,
            "a dispatch routine returned a status its IRP was not completed with");
    }

    return status;
}

//
// Cancelling an outstanding IRP is what a watchdog does; the transport
// notices and completes it STATUS_CANCELLED. Cancelling an
// already-completed one must be harmless -- the driver's timeout DPC can
// legitimately race a real completion and lose, and the model has to let
// that happen rather than making the race look like a bug.
//
BOOLEAN IoCancelIrp(PIRP Irp)
{
    KmSchedAtomicYield();
    KmSchedNoteFootprint(Irp, sizeof(*Irp), 1);

    if (Irp->Freed)
    {
        KmReportViolation(KmViolationLifetime, "IoCancelIrp on a freed IRP -- use after free");
        return FALSE;
    }

    Irp->Cancel = TRUE;

    return TRUE;
}

//
// The mark is in the stack location, which is no longer the driver's once
// the IRP is completed.
//
VOID IoMarkIrpPending(PIRP Irp)
{
    IoGetCurrentIrpStackLocation(Irp)->Control |= SL_PENDING_RETURNED;
}

///////////////////////////////////////////////////////////////////////////
// Rtl
///////////////////////////////////////////////////////////////////////////

BOOLEAN RtlEqualString(const STRING* String1, const STRING* String2, BOOLEAN CaseInSensitive)
{
    //
    // The real one is documented PASSIVE_LEVEL only. Client.c has a local
    // case-insensitive compare precisely because of that, so enforcing it
    // here keeps anyone from "simplifying" that away.
    //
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

//
// %wZ is kernel-only, so the format is rewritten as it is walked: each
// %wZ consumes a PUNICODE_STRING and expands to its UTF-8 bytes. Client.c
// builds every request line through this, so a wrong expansion here would
// invalidate every request-shape assertion in the suite.
//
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

NTSTATUS RtlStringCbPrintfExA(char* Destination, SIZE_T DestinationBytes, char** End, SIZE_T* Remaining, ULONG Flags, const char* Format, ...)
{
    KmRequireIrqlAtMost(PASSIVE_LEVEL, "RtlStringCbPrintfExA");

    va_list args;
    va_start(args, Format);

    const HRESULT result = StringCbVPrintfExA(Destination, DestinationBytes, End, Remaining, Flags, Format, args);

    va_end(args);

    return SUCCEEDED(result) ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}

#define SHIM_DEFAULT_REMAINING_STACK (16 * 1024)

static SIZE_T RemainingStack = SHIM_DEFAULT_REMAINING_STACK;
static BOOLEAN StackExpansionFailPending = FALSE;

VOID ShimReset(VOID)
{
    RemainingStack = SHIM_DEFAULT_REMAINING_STACK;
    StackExpansionFailPending = FALSE;

    ShimSuppressCrashDialogs();

    KmReset();
    ShimPoolFailAt(-1);
    ShimWatchFree(NULL, NULL);
    InterlockedExchange(&MdlMappingFailPending, 0);
    InterlockedExchange(&ShimMdlAllocationFailPending, 0);
    InterlockedExchange(&WorkItemFailPending, 0);
    ShimUserAccessFaultAt(-1);
}

///////////////////////////////////////////////////////////////////////////
// Work items
///////////////////////////////////////////////////////////////////////////

struct _IO_WORKITEM
{
    //
    // The device object the item was allocated against. The kernel hands
    // this back to the routine as its first argument, and BlorgFS's reap
    // worker uses it to reach the volume extension -- so passing NULL here
    // faults the worker on its first line.
    //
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

//
// The kernel does not dedup work items; queueing one twice before it runs
// corrupts its list linkage. Drivers that need dedup do it themselves with
// an interlocked flag, so the model reports a double queue rather than
// silently tolerating it, which is what would let a broken dedup flag
// pass.
//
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

//
// A work item runs at PASSIVE_LEVEL whatever IRQL queued it, and the
// driver's entire bounce design depends on that. Forcing it here is what
// makes a fetch issued from a work item legal and one issued from a
// completion illegal, which is the distinction the pump exists to draw.
//
ULONG ShimDrainWorkItems(VOID)
{
    ULONG ran = 0;

    for (;;)
    {
        //
        // A work item can yield, so each pop may start a step of its own.
        //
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

        const KM_APC_STATE outer = ShimEnterBareThread();

        item->Routine(item->DeviceObject, item->Context);

        ShimLeaveBareThread(outer);
        KmSetIrql(saved);
        ran++;
    }
}

///////////////////////////////////////////////////////////////////////////
// Statistics
///////////////////////////////////////////////////////////////////////////

//
// One block stands in for the per-processor table. The sandbox's threads
// share it, which is exactly what the driver's per-CPU design avoids --
// but the counters are advisory in both, and a torn count here would fail
// no assertion that matters.
//
// The kernel's trace sink. Gated on ShimTraceEnabled so a passing run is
// quiet and a failing one can be made loud without recompiling.
//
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

///////////////////////////////////////////////////////////////////////////
// Test-built MDLs and the kernel stack budget
///////////////////////////////////////////////////////////////////////////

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

///////////////////////////////////////////////////////////////////////////
// User-mode accessors
///////////////////////////////////////////////////////////////////////////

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

//
// The contract says the callout has NOT run when expansion fails and HAS
// run to completion when it succeeds. Client.c relies on both halves, so
// the budget is raised for the duration and restored after rather than
// this being a no-op wrapper that always runs the callout.
//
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

///////////////////////////////////////////////////////////////////////////
// Cancel-safe queue
///////////////////////////////////////////////////////////////////////////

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

//
// The kernel marks the IRP pending here, inside the queue lock, before the
// driver's insert callback runs. A driver that additionally calls
// IoMarkIrpPending around this is double-marking -- which is why the model
// does it rather than leaving it to the caller to imitate.
//
// DriverContext[3] is the queue's while the IRP is in it, as the kernel's
// is: it holds the context, or the queue itself, and removal clears it.
// Anything a driver keeps there is gone by the time a worker dequeues it.
//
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
    if (Irp->Completed)
    {
        KmReportViolation(KmViolationLifetime, "an IRP was used after it was completed");
    }

    return Irp->StackLocation;
}

static OBJECT_TYPE* PsThreadTypeObject = NULL;
POBJECT_TYPE* PsThreadType = &PsThreadTypeObject;

static OBJECT_TYPE* IoFileObjectTypeObject = (OBJECT_TYPE*)&IoFileObjectTypeObject;
POBJECT_TYPE* IoFileObjectType = &IoFileObjectTypeObject;

ULONG KeGetCurrentProcessorIndex(VOID) { return 0; }
ULONG KeQueryMaximumProcessorCountEx(USHORT G) { (void)G; return 1; }

//
// A monotonic counter with a fixed frequency. Statistics.c divides by the
// frequency, so it must never be zero.
//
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

///////////////////////////////////////////////////////////////////////////
// Thread identity and top-level IRP
///////////////////////////////////////////////////////////////////////////

PETHREAD PsGetCurrentThread(VOID)
{
    return (PETHREAD)(ULONG_PTR)KmSchedThreadId();
}

PEPROCESS PsGetCurrentProcess(VOID)
{
    return (PEPROCESS)(ULONG_PTR)GetCurrentProcessId();
}

//
// Top-level IRP is per-thread in the kernel and must be per-thread here:
// the recursion guards in Util.h and Fsp.h exist to tell a
// re-entrant call apart from a fresh request, and a shared global would
// make two sandbox threads see each other's re-entrancy.
//
//
// volatile for the same reason as the model's ThreadStateSlot: the init
// handshake below spins on this from other threads, its address never
// escapes, and a release optimizer may hoist the load out of the loop.
//
//
// The top-level IRP is per-thread in NT. It lives in the model's
// per-modelled-thread scratch slot 0, which follows the active identity
// scheme -- TLS for real threads, per-fiber slots under exploration,
// where OS TLS would alias every fiber onto one value.
//

PIRP IoGetTopLevelIrp(VOID)
{
    return (PIRP)KmGetThreadScratch(0);
}

VOID IoSetTopLevelIrp(PIRP Irp)
{
    KmSetThreadScratch(0, Irp);
}

//
// No byte-range lock is ever held in the sandbox, so every fast check
// succeeds. Modelling real ranges would be modelling FsRtl, not BlorgFS.
//
BOOLEAN FsRtlFastCheckLockForRead(
    PFILE_LOCK FileLock, PLARGE_INTEGER FileOffset, PLARGE_INTEGER Length,
    ULONG Key, PFILE_OBJECT FileObject, PVOID ProcessId)
{
    (void)FileLock; (void)FileOffset; (void)Length;
    (void)Key; (void)FileObject; (void)ProcessId;
    return TRUE;
}


//
// The well-known SIDs the driver names, laid out as the kernel's are, so
// the Win32 security calls DiskCacheModel.c builds on take them as real
// ones. Room for two subauthorities, which BUILTIN\Administrators needs.
//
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
