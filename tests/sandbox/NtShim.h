#pragma once

#include "KernelModel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef C_CAST
#define C_CAST(T, expr) ((T)(expr))
#endif

typedef long NTSTATUS;

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (C_CAST(NTSTATUS, Status) >= 0)
#define NT_ERROR(Status)   ((C_CAST(ULONG, Status) >> 30) == 3)

#define RTL_CONSTANT_STRING(s)     { sizeof(s) - sizeof((s)[0]), sizeof(s), (PWSTR)(s) }

#define FlagOn(F, SF)        ((F) & (SF))
#define BooleanFlagOn(F, SF) ((BOOLEAN)(((F) & (SF)) != 0))
#define SetFlag(F, SF)       ((F) |= (SF))
#define ClearFlag(F, SF)     ((F) &= ~(SF))

#define NT_ASSERT(Expr) ((Expr) ? (void)0 : KmReportViolation(KmViolationLifetime, "NT_ASSERT failed: %s", #Expr))
#define ASSERT(Expr)    NT_ASSERT(Expr)
#endif

#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS                   C_CAST(NTSTATUS, 0x00000000L)
#endif
#ifndef STATUS_INVALID_PARAMETER
#define STATUS_INVALID_PARAMETER         C_CAST(NTSTATUS, 0xC000000DL)
#endif
#ifndef STATUS_PENDING
#define STATUS_PENDING                   C_CAST(NTSTATUS, 0x00000103L)
#endif
#define STATUS_BUFFER_TOO_SMALL          C_CAST(NTSTATUS, 0xC0000023L)
#define STATUS_INSUFFICIENT_RESOURCES    C_CAST(NTSTATUS, 0xC000009AL)
#define STATUS_OBJECT_NAME_NOT_FOUND     C_CAST(NTSTATUS, 0xC0000034L)
#define STATUS_CONNECTION_DISCONNECTED   C_CAST(NTSTATUS, 0xC000020CL)
#define STATUS_CONNECTION_RESET          C_CAST(NTSTATUS, 0xC000020DL)
#define STATUS_IO_TIMEOUT                C_CAST(NTSTATUS, 0xC00000B5L)
#define STATUS_NOT_FOUND                 C_CAST(NTSTATUS, 0xC0000225L)
#define STATUS_UNSUCCESSFUL              C_CAST(NTSTATUS, 0xC0000001L)
#define STATUS_NAME_TOO_LONG             C_CAST(NTSTATUS, 0xC0000106L)
#define STATUS_BUFFER_OVERFLOW           C_CAST(NTSTATUS, 0x80000005L)
#define STATUS_CANCELLED                 C_CAST(NTSTATUS, 0xC0000120L)
#define STATUS_MORE_PROCESSING_REQUIRED  C_CAST(NTSTATUS, 0xC0000016L)
#define STATUS_DEVICE_NOT_READY          C_CAST(NTSTATUS, 0xC00000A3L)
#define STATUS_REVISION_MISMATCH         C_CAST(NTSTATUS, 0xC0000059L)
#define STATUS_CONNECTION_REFUSED        C_CAST(NTSTATUS, 0xC0000236L)
#define STATUS_INVALID_NETWORK_RESPONSE  C_CAST(NTSTATUS, 0xC00000C3L)
#define STATUS_RETRY                     C_CAST(NTSTATUS, 0xC000022DL)
#define STATUS_TRUST_FAILURE             C_CAST(NTSTATUS, 0xC0000190L)

typedef unsigned char  UCHAR;
typedef unsigned short USHORT;
typedef char*          PCHAR;
typedef void*          PVOID;
typedef unsigned __int64 ULONG64;
typedef __int64          LONG64;

#ifndef VOID
#define VOID void
#endif

#ifndef MAXUSHORT
#define MAXUSHORT 0xffff
#endif
#ifndef MAXULONG
#define MAXULONG 0xffffffffUL
#endif
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
#ifndef RTL_NUMBER_OF
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#endif

#define PASSIVE_LEVEL  0
#define APC_LEVEL      1
#define DISPATCH_LEVEL 2

typedef short CSHORT;

typedef ULONG DEVICE_TYPE;

typedef UCHAR KIRQL;
typedef KIRQL* PKIRQL;

typedef struct _UNICODE_STRING
{
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} UNICODE_STRING, * PUNICODE_STRING;

typedef const UNICODE_STRING* PCUNICODE_STRING;
typedef const WCHAR* PCWCH;

typedef struct _UTF8_STRING
{
    USHORT Length;
    USHORT MaximumLength;
    PCHAR  Buffer;
} UTF8_STRING, * PUTF8_STRING;

typedef struct _STRING
{
    USHORT Length;
    USHORT MaximumLength;
    PCHAR  Buffer;
} STRING, * PSTRING;

typedef STRING ANSI_STRING;
typedef PSTRING PANSI_STRING;

#ifndef RtlCopyMemory
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#endif
#ifndef RtlMoveMemory
#define RtlMoveMemory(d, s, n) memmove((d), (s), (n))
#endif
#ifndef RtlZeroMemory
#define RtlZeroMemory(d, n)    memset((d), 0, (n))
#endif
#define RtlSecureZeroMemory(d, n) SecureZeroMemory((d), (n))

#define KeGetCurrentIrql()   KmGetIrql()
#define KeRaiseIrql(n, old)  (*(old) = KmRaiseIrql(n))
#define KeLowerIrql(old)     KmLowerIrql(old)

VOID KeEnterCriticalRegion(VOID);
VOID KeLeaveCriticalRegion(VOID);
BOOLEAN KeAreApcsDisabled(VOID);

VOID ShimRequireApcsDisabled(const char* Api);
KM_APC_STATE ShimEnterBareThread(VOID);
VOID ShimLeaveBareThread(KM_APC_STATE Outer);

typedef enum _POOL_TYPE
{
    NonPagedPool = 0,
    PagedPool = 1,
    NonPagedPoolNx = 512
} POOL_TYPE;

#define POOL_NX_ALLOCATION 0x1

PVOID ExAllocatePoolZero(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag);
PVOID ExAllocatePoolUninitialized(POOL_TYPE PoolType, SIZE_T NumberOfBytes, ULONG Tag);
VOID  ExFreePool(PVOID P);

SIZE_T ShimPoolOutstanding(VOID);

VOID ShimPoolFailAt(LONG Index);

LONG ShimPoolAllocations(VOID);
SIZE_T ShimPoolBlockSize(PVOID Block);

VOID ShimWatchFree(PVOID Block, volatile LONG* Flag);

typedef struct _GENERAL_LOOKASIDE
{
    ULONG Size;
    ULONG Tag;
    ULONG Depth;
} GENERAL_LOOKASIDE, * PGENERAL_LOOKASIDE;

typedef struct _NPAGED_LOOKASIDE_LIST
{
    GENERAL_LOOKASIDE L;
    LONG Outstanding;
} NPAGED_LOOKASIDE_LIST, * PNPAGED_LOOKASIDE_LIST;

VOID ExInitializeNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside, PVOID Allocate, PVOID Free, ULONG Flags, SIZE_T Size, ULONG Tag, USHORT Depth);
VOID ExDeleteNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside);
PVOID ExAllocateFromNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside);
VOID ExFreeToNPagedLookasideList(PNPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry);

typedef enum _MM_SYSTEMSIZE { MmSmallSystem = 0, MmMediumSystem = 1, MmLargeSystem = 2 } MM_SYSTEMSIZE;

MM_SYSTEMSIZE MmQuerySystemSize(VOID);

typedef struct _LIST_ENTRY_SHIM
{
    struct _LIST_ENTRY_SHIM* Flink;
    struct _LIST_ENTRY_SHIM* Blink;
} LIST_ENTRY_SHIM, * PLIST_ENTRY_SHIM;

#define LIST_ENTRY  LIST_ENTRY_SHIM
#define PLIST_ENTRY PLIST_ENTRY_SHIM

#ifndef CONTAINING_RECORD
#define CONTAINING_RECORD(address, type, field) \
    ((type*)((char*)(address) - (SIZE_T)(&((type*)0)->field)))
#endif

static __inline void InitializeListHead(PLIST_ENTRY Head)
{
    Head->Flink = Head;
    Head->Blink = Head;
}

static __inline BOOLEAN IsListEmpty(const LIST_ENTRY* Head)
{
    return (BOOLEAN)(Head->Flink == Head);
}

static __inline void InsertHeadList(PLIST_ENTRY Head, PLIST_ENTRY Entry)
{
    PLIST_ENTRY first = Head->Flink;
    Entry->Flink = first;
    Entry->Blink = Head;
    first->Blink = Entry;
    Head->Flink = Entry;
}

static __inline PLIST_ENTRY RemoveHeadList(PLIST_ENTRY Head)
{
    PLIST_ENTRY entry = Head->Flink;
    PLIST_ENTRY next = entry->Flink;
    Head->Flink = next;
    next->Blink = Head;
    return entry;
}

#define KSPIN_LOCK  KM_LOCK

#define KeInitializeSpinLock(lock)          KmInitializeLock((lock), #lock)
#define KeAcquireSpinLock(lock, oldIrql)    (*(oldIrql) = KmAcquireLock(lock))
#define KeReleaseSpinLock(lock, oldIrql)    KmReleaseLock((lock), (oldIrql))

typedef struct _EX_PUSH_LOCK
{
    SRWLOCK Lock;
    LONG Initialized;
    int Id;
    const char* Name;

    unsigned long ExclusiveOwner;

    int SchedState;

    int SchedExclusiveWaiters;
} EX_PUSH_LOCK, * PEX_PUSH_LOCK;

VOID ExInitializePushLock(PEX_PUSH_LOCK Lock);
VOID ExAcquirePushLockExclusive(PEX_PUSH_LOCK Lock);
VOID ExReleasePushLockExclusive(PEX_PUSH_LOCK Lock);
VOID ExAcquirePushLockShared(PEX_PUSH_LOCK Lock);
VOID ExReleasePushLockShared(PEX_PUSH_LOCK Lock);

typedef struct _ERESOURCE
{
    SRWLOCK Lock;
    LONG Initialized;
    int Id;
    unsigned long ExclusiveOwner;

    int SchedState;
    int SchedExclusiveWaiters;
} ERESOURCE, * PERESOURCE;

NTSTATUS ExInitializeResourceLite(PERESOURCE Resource);
NTSTATUS ExDeleteResourceLite(PERESOURCE Resource);
BOOLEAN ExAcquireResourceExclusiveLite(PERESOURCE Resource, BOOLEAN Wait);
BOOLEAN ExAcquireResourceSharedLite(PERESOURCE Resource, BOOLEAN Wait);
VOID ExReleaseResourceLite(PERESOURCE Resource);
BOOLEAN ExIsResourceAcquiredExclusiveLite(PERESOURCE Resource);

typedef struct _FAST_MUTEX { SRWLOCK Lock; } FAST_MUTEX, * PFAST_MUTEX;

VOID ExInitializeFastMutex(PFAST_MUTEX Mutex);

VOID FsRtlEnterFileSystem(VOID);
VOID FsRtlExitFileSystem(VOID);

typedef struct _SINGLE_LIST_ENTRY_SHIM
{
    struct _SINGLE_LIST_ENTRY_SHIM* Next;
} SINGLE_LIST_ENTRY_SHIM, * PSINGLE_LIST_ENTRY_SHIM;

#define SINGLE_LIST_ENTRY  SINGLE_LIST_ENTRY_SHIM
#define PSINGLE_LIST_ENTRY PSINGLE_LIST_ENTRY_SHIM

static __inline void PushEntryList(PSINGLE_LIST_ENTRY Head, PSINGLE_LIST_ENTRY Entry)
{
    Entry->Next = Head->Next;
    Head->Next = Entry;
}

static __inline void InsertTailList(PLIST_ENTRY Head, PLIST_ENTRY Entry)
{
    PLIST_ENTRY last = Head->Blink;
    Entry->Flink = Head;
    Entry->Blink = last;
    last->Flink = Entry;
    Head->Blink = Entry;
}

static __inline void RemoveEntryList(PLIST_ENTRY Entry)
{
    PLIST_ENTRY flink = Entry->Flink;
    PLIST_ENTRY blink = Entry->Blink;

    if (!flink || !blink)
    {
        KmReportViolation(KmViolationLifetime, "RemoveEntryList on an unlinked entry");
        return;
    }

    blink->Flink = flink;
    flink->Blink = blink;

    Entry->Flink = NULL;
    Entry->Blink = NULL;
}

typedef NPAGED_LOOKASIDE_LIST PAGED_LOOKASIDE_LIST, * PPAGED_LOOKASIDE_LIST;

VOID ExInitializePagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside, PVOID Allocate, PVOID Free, ULONG Flags, SIZE_T Size, ULONG Tag, USHORT Depth);
VOID ExDeletePagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside);
PVOID ExAllocateFromPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside);
VOID ExFreeToPagedLookasideList(PPAGED_LOOKASIDE_LIST Lookaside, PVOID Entry);

#define HASH_STRING_ALGORITHM_DEFAULT 0

NTSTATUS RtlHashUnicodeString(const UNICODE_STRING* String, BOOLEAN CaseInSensitive, ULONG Algorithm, PULONG Value);
WCHAR RtlUpcaseUnicodeChar(WCHAR Source);
BOOLEAN RtlEqualUnicodeString(const UNICODE_STRING* String1, const UNICODE_STRING* String2, BOOLEAN CaseInSensitive);
VOID RtlFreeUnicodeString(PUNICODE_STRING String);

typedef KM_DPC KDPC, * PKDPC;
typedef KM_TIMER KTIMER, * PKTIMER;

typedef VOID KDEFERRED_ROUTINE(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2);
typedef KDEFERRED_ROUTINE* PKDEFERRED_ROUTINE;

VOID KeInitializeDpc(PKDPC Dpc, PKDEFERRED_ROUTINE Routine, PVOID Context);
VOID KeInitializeTimer(PKTIMER Timer);
BOOLEAN KeSetTimer(PKTIMER Timer, LARGE_INTEGER DueTime, PKDPC Dpc);
BOOLEAN KeCancelTimer(PKTIMER Timer);

typedef struct _KEVENT
{
    volatile LONG Signalled;
    BOOLEAN AutoReset;
} KEVENT, * PKEVENT;

typedef enum _EVENT_TYPE { NotificationEvent = 0, SynchronizationEvent = 1 } EVENT_TYPE;
typedef enum _KWAIT_REASON { Executive = 0 } KWAIT_REASON;
typedef enum _KPROCESSOR_MODE { KernelMode = 0, UserMode = 1 } KPROCESSOR_MODE;

VOID KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State);
LONG KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait);
VOID KeClearEvent(PKEVENT Event);
NTSTATUS KeWaitForSingleObject(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout);

NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Interval);

ULONG KeGetCurrentProcessorIndex(VOID);
ULONG KeQueryMaximumProcessorCountEx(USHORT Group);

#define IO_NO_INCREMENT   0
#define EVENT_INCREMENT   1
#define IO_DISK_INCREMENT 1

typedef struct _MDL
{
    PVOID  Base;
    SIZE_T Length;
    BOOLEAN Locked;
    BOOLEAN BuiltForNonPaged;
} MDL, * PMDL;

#define NormalPagePriority  16
#define MdlMappingNoExecute 0x40000000

typedef enum _LOCK_OPERATION
{
    IoReadAccess,
    IoWriteAccess,
    IoModifyAccess
} LOCK_OPERATION;

PMDL IoAllocateMdl(PVOID Base, ULONG Length, BOOLEAN Secondary, BOOLEAN ChargeQuota, PVOID Irp);
VOID IoFreeMdl(PMDL Mdl);
VOID MmProbeAndLockPages(PMDL Mdl, KPROCESSOR_MODE AccessMode, LOCK_OPERATION Operation);
VOID MmUnlockPages(PMDL Mdl);
VOID MmBuildMdlForNonPagedPool(PMDL Mdl);
PVOID MmGetSystemAddressForMdlSafe(PMDL Mdl, ULONG Priority);

#define MmGetMdlVirtualAddress(Mdl) ((Mdl)->Base)
#define MmGetMdlByteOffset(Mdl) ((ULONG)((ULONG_PTR)(Mdl)->Base & (PAGE_SIZE - 1)))
#define MmGetMdlByteCount(Mdl)  ((ULONG)(Mdl)->Length)

VOID IoBuildPartialMdl(PMDL SourceMdl, PMDL TargetMdl, PVOID VirtualAddress, ULONG Length);

VOID ShimFailNextMdlMapping(VOID);
VOID ShimFailNextMdlAllocation(VOID);

PMDL ShimCreateMdl(PVOID Base, SIZE_T Length);
VOID ShimFreeMdl(PMDL Mdl);

VOID CopyToMode(volatile VOID* Destination, const VOID* Source, SIZE_T Length, KPROCESSOR_MODE Mode);
VOID WriteULongToMode(volatile ULONG* Destination, ULONG Value, KPROCESSOR_MODE Mode);

VOID ShimUserAccessFaultAt(LONG Index);
LONG ShimUserAccesses(VOID);

typedef VOID (*PEXPAND_STACK_CALLOUT)(PVOID Parameter);

SIZE_T IoGetRemainingStackSize(VOID);

NTSTATUS KeExpandKernelStackAndCalloutEx(
    PEXPAND_STACK_CALLOUT Callout,
    PVOID Parameter,
    SIZE_T Size,
    BOOLEAN Wait,
    PVOID Context);

VOID ShimSetRemainingStack(SIZE_T Bytes);
VOID ShimFailNextStackExpansion(VOID);

typedef struct _OBJECT_TYPE OBJECT_TYPE, * POBJECT_TYPE;
extern POBJECT_TYPE* PsThreadType;

extern POBJECT_TYPE* IoFileObjectType;

typedef struct _ETHREAD ETHREAD, * PETHREAD;
typedef struct _EPROCESS EPROCESS, * PEPROCESS;

PETHREAD PsGetCurrentThread(VOID);
PEPROCESS PsGetCurrentProcess(VOID);

typedef struct _IRP IRP, * PIRP;
typedef struct _DEVICE_OBJECT DEVICE_OBJECT, * PDEVICE_OBJECT;

struct _DEVICE_OBJECT
{
    PVOID DeviceExtension;
    ULONG Flags;
    ULONG SectorSize;
    DEVICE_TYPE DeviceType;
    ULONG Characteristics;
    struct _VPB* Vpb;
    CCHAR StackSize;
    ULONG AlignmentRequirement;
};

#define MAXIMUM_VOLUME_LABEL_LENGTH (32 * sizeof(WCHAR))

typedef struct _VPB
{
    CSHORT Type;
    CSHORT Size;
    USHORT Flags;
    USHORT VolumeLabelLength;
    PDEVICE_OBJECT DeviceObject;
    PDEVICE_OBJECT RealDevice;
    ULONG SerialNumber;
    ULONG ReferenceCount;
    WCHAR VolumeLabel[MAXIMUM_VOLUME_LABEL_LENGTH / sizeof(WCHAR)];
} VPB, * PVPB;

typedef struct _FILE_OBJECT
{
    PDEVICE_OBJECT DeviceObject;
    PVPB Vpb;
    PVOID FsContext;
    PVOID FsContext2;
    struct _SECTION_OBJECT_POINTERS* SectionObjectPointer;
    PVOID PrivateCacheMap;
    UNICODE_STRING FileName;
    LARGE_INTEGER CurrentByteOffset;
    ULONG Flags;
    struct _FILE_OBJECT* RelatedFileObject;
} FILE_OBJECT, * PFILE_OBJECT;

struct _IO_STACK_LOCATION;
typedef struct _IO_STACK_LOCATION IO_STACK_LOCATION, * PIO_STACK_LOCATION;

PIRP IoGetTopLevelIrp(VOID);
VOID IoSetTopLevelIrp(PIRP Irp);

typedef BOOLEAN CACHE_ACQUIRE_ROUTINE(PVOID Context, BOOLEAN Wait);
typedef VOID CACHE_RELEASE_ROUTINE(PVOID Context);

typedef struct _CACHE_MANAGER_CALLBACKS
{
    CACHE_ACQUIRE_ROUTINE* AcquireForLazyWrite;
    CACHE_RELEASE_ROUTINE* ReleaseFromLazyWrite;
    CACHE_ACQUIRE_ROUTINE* AcquireForReadAhead;
    CACHE_RELEASE_ROUTINE* ReleaseFromReadAhead;
} CACHE_MANAGER_CALLBACKS, * PCACHE_MANAGER_CALLBACKS;

typedef struct _IO_CSQ IO_CSQ, * PIO_CSQ;
typedef struct _IO_CSQ_IRP_CONTEXT IO_CSQ_IRP_CONTEXT, * PIO_CSQ_IRP_CONTEXT;

typedef VOID IO_CSQ_INSERT_IRP(PIO_CSQ Csq, PIRP Irp);
typedef VOID IO_CSQ_REMOVE_IRP(PIO_CSQ Csq, PIRP Irp);
typedef PIRP IO_CSQ_PEEK_NEXT_IRP(PIO_CSQ Csq, PIRP Irp, PVOID PeekContext);
typedef VOID IO_CSQ_ACQUIRE_LOCK(PIO_CSQ Csq, PKIRQL Irql);
typedef VOID IO_CSQ_RELEASE_LOCK(PIO_CSQ Csq, KIRQL Irql);
typedef VOID IO_CSQ_COMPLETE_CANCELED_IRP(PIO_CSQ Csq, PIRP Irp);

struct _IO_CSQ
{
    IO_CSQ_INSERT_IRP* CsqInsertIrp;
    IO_CSQ_REMOVE_IRP* CsqRemoveIrp;
    IO_CSQ_PEEK_NEXT_IRP* CsqPeekNextIrp;
    IO_CSQ_ACQUIRE_LOCK* CsqAcquireLock;
    IO_CSQ_RELEASE_LOCK* CsqReleaseLock;
    IO_CSQ_COMPLETE_CANCELED_IRP* CsqCompleteCanceledIrp;
};

NTSTATUS IoCsqInitialize(
    PIO_CSQ Csq,
    IO_CSQ_INSERT_IRP* CsqInsertIrp,
    IO_CSQ_REMOVE_IRP* CsqRemoveIrp,
    IO_CSQ_PEEK_NEXT_IRP* CsqPeekNextIrp,
    IO_CSQ_ACQUIRE_LOCK* CsqAcquireLock,
    IO_CSQ_RELEASE_LOCK* CsqReleaseLock,
    IO_CSQ_COMPLETE_CANCELED_IRP* CsqCompleteCanceledIrp);

VOID IoCsqInsertIrp(PIO_CSQ Csq, PIRP Irp, PIO_CSQ_IRP_CONTEXT Context);
PIRP IoCsqRemoveNextIrp(PIO_CSQ Csq, PVOID PeekContext);

#define FSRTL_FSP_TOP_LEVEL_IRP      C_CAST(PIRP, 0x01)
#define FSRTL_CACHE_TOP_LEVEL_IRP    C_CAST(PIRP, 0x02)

typedef NTSTATUS DRIVER_DISPATCH(PDEVICE_OBJECT DeviceObject, PIRP Irp);
typedef DRIVER_DISPATCH* PDRIVER_DISPATCH;

struct _DRIVER_OBJECT;
typedef VOID DRIVER_UNLOAD(struct _DRIVER_OBJECT* DriverObject);
typedef DRIVER_UNLOAD* PDRIVER_UNLOAD;

typedef NTSTATUS DRIVER_INITIALIZE(struct _DRIVER_OBJECT* DriverObject, PUNICODE_STRING RegistryPath);

#define IRP_MJ_MAXIMUM_FUNCTION 0x1b

typedef struct _DRIVER_OBJECT
{
    PDRIVER_UNLOAD DriverUnload;
    struct _FAST_IO_DISPATCH* FastIoDispatch;
    PDRIVER_DISPATCH MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1];
} DRIVER_OBJECT, * PDRIVER_OBJECT;

#define IRP_NOCACHE          0x00000001
#define IRP_PAGING_IO        0x00000002
#define IRP_SYNCHRONOUS_API  0x00000004
#define IRP_INPUT_OPERATION  0x00000040
#define IRP_WRITE_OPERATION  0x00000400
#define IRP_READ_OPERATION   0x00000800

typedef NTSTATUS IO_COMPLETION_ROUTINE(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context);
typedef IO_COMPLETION_ROUTINE* PIO_COMPLETION_ROUTINE;

typedef struct _IO_STATUS_BLOCK
{
    NTSTATUS Status;
    ULONG_PTR Information;
} IO_STATUS_BLOCK, * PIO_STATUS_BLOCK;

struct _IRP
{
    IO_STATUS_BLOCK IoStatus;

    PMDL MdlAddress;

    PIO_COMPLETION_ROUTINE CompletionRoutine;
    PVOID CompletionContext;

    BOOLEAN Cancel;
    BOOLEAN Completed;

    ULONG CompletionCount;
    BOOLEAN Freed;

    BOOLEAN Dispatched;

    BOOLEAN Outstanding;

    PVOID TransportContext;

    union
    {
        PVOID SystemBuffer;
    } AssociatedIrp;

    ULONG Flags;
    PVOID UserBuffer;
    KPROCESSOR_MODE RequestorMode;

    struct _IO_STACK_LOCATION* StackLocation;

    struct
    {
        struct
        {
            // Not a union: in the IRP these do not overlap.
            PVOID DriverContext[4];
            LIST_ENTRY ListEntry;

            PVOID Thread;
            PIRP  CurrentStackLocation;
            PFILE_OBJECT OriginalFileObject;
        } Overlay;
    } Tail;
};

PIRP IoAllocateIrp(CCHAR StackSize, BOOLEAN ChargeQuota);
VOID IoFreeIrp(PIRP Irp);
VOID IoSetCompletionRoutine(PIRP Irp, PIO_COMPLETION_ROUTINE Routine, PVOID Context, BOOLEAN Success, BOOLEAN Error, BOOLEAN Cancel);
VOID IoCompleteRequest(PIRP Irp, CCHAR PriorityBoost);
BOOLEAN IoCancelIrp(PIRP Irp);
VOID IoMarkIrpPending(PIRP Irp);

NTSTATUS ShimCallDriver(PDRIVER_DISPATCH Dispatch, PDEVICE_OBJECT DeviceObject, PIRP Irp);

VOID ShimReleaseIrpMdl(PIRP Irp);

typedef char CCHAR;

typedef struct _IO_WORKITEM IO_WORKITEM, * PIO_WORKITEM;

typedef VOID IO_WORKITEM_ROUTINE(PDEVICE_OBJECT DeviceObject, PVOID Context);
typedef IO_WORKITEM_ROUTINE* PIO_WORKITEM_ROUTINE;

typedef enum _WORK_QUEUE_TYPE
{
    CriticalWorkQueue = 0,
    DelayedWorkQueue = 1
} WORK_QUEUE_TYPE;

PIO_WORKITEM IoAllocateWorkItem(PDEVICE_OBJECT DeviceObject);
VOID IoFreeWorkItem(PIO_WORKITEM IoWorkItem);
VOID IoQueueWorkItem(PIO_WORKITEM IoWorkItem, PIO_WORKITEM_ROUTINE Routine, WORK_QUEUE_TYPE QueueType, PVOID Context);

VOID ShimFailNextWorkItem(VOID);

ULONG ShimDrainWorkItems(VOID);
ULONG ShimPendingWorkItems(VOID);

BOOLEAN RtlEqualString(const STRING* String1, const STRING* String2, BOOLEAN CaseInSensitive);
NTSTATUS RtlUnicodeStringToUTF8String(PUTF8_STRING Destination, const UNICODE_STRING* Source, BOOLEAN AllocateDestination);
VOID RtlFreeUTF8String(PUTF8_STRING Utf8String);
NTSTATUS RtlUTF8ToUnicodeN(PWSTR Destination, ULONG MaxBytes, PULONG ActualBytes, const CHAR* Source, ULONG SourceBytes);
NTSTATUS RtlStringCbLengthA(const char* Source, SIZE_T MaxLength, SIZE_T* Length);
NTSTATUS RtlStringCbPrintfA(char* Destination, SIZE_T DestinationBytes, const char* Format, ...);
NTSTATUS RtlStringCbPrintfExA(char* Destination, SIZE_T DestinationBytes, char** End, SIZE_T* Remaining, ULONG Flags, const char* Format, ...);

extern BOOLEAN ShimTraceEnabled;

#define DPFLTR_DEFAULT_ID 0
#define DPFLTR_INFO_LEVEL 3

ULONG DbgPrintEx(ULONG ComponentId, ULONG Level, const char* Format, ...);

LONG64 BlorgStatisticsNow(VOID);

VOID ShimReset(VOID);

#ifdef __cplusplus
}
#endif

// Last: everything above uses the real macros.
#include "Scheduler.h"

// A shim defines BLORGFS_SHIM_INTERNAL first: its own atomics must not be
// scheduling points, or replays differ.
#ifndef BLORGFS_SHIM_INTERNAL

#undef InterlockedIncrement
#undef InterlockedIncrementAcquire
#undef InterlockedIncrementRelease
#undef InterlockedIncrementNoFence
#undef InterlockedDecrement
#undef InterlockedDecrementAcquire
#undef InterlockedDecrementRelease
#undef InterlockedDecrementNoFence
#undef InterlockedExchange
#undef InterlockedExchangeAcquire
#undef InterlockedExchangeNoFence
#undef InterlockedCompareExchange
#undef InterlockedCompareExchangeAcquire
#undef InterlockedCompareExchangeRelease
#undef InterlockedCompareExchangeNoFence
#undef InterlockedIncrement64
#undef InterlockedIncrementAcquire64
#undef InterlockedIncrementRelease64
#undef InterlockedIncrementNoFence64
#undef InterlockedDecrement64
#undef InterlockedDecrementAcquire64
#undef InterlockedDecrementRelease64
#undef InterlockedDecrementNoFence64
#undef InterlockedOr
#undef InterlockedOrAcquire
#undef InterlockedOrRelease
#undef InterlockedOrNoFence
#undef InterlockedAdd64
#undef InterlockedAddAcquire64
#undef InterlockedAddRelease64
#undef InterlockedAddNoFence64
#undef InterlockedExchangeAdd64
#undef InterlockedExchangeAddAcquire64
#undef InterlockedExchangeAddRelease64
#undef InterlockedExchangeAddNoFence64
#undef InterlockedCompareExchangePointer
#undef InterlockedCompareExchangePointerAcquire
#undef InterlockedCompareExchangePointerRelease
#undef InterlockedCompareExchangePointerNoFence

#define InterlockedIncrement(p)                           KmSchedInterlockedIncrement((p), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedIncrementAcquire(p)                    KmSchedInterlockedIncrement((p), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedIncrementRelease(p)                    KmSchedInterlockedIncrement((p), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedIncrementNoFence(p)                    KmSchedInterlockedIncrement((p), KM_ORDER_RELAXED)
#define InterlockedDecrement(p)                           KmSchedInterlockedDecrement((p), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedDecrementAcquire(p)                    KmSchedInterlockedDecrement((p), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedDecrementRelease(p)                    KmSchedInterlockedDecrement((p), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedDecrementNoFence(p)                    KmSchedInterlockedDecrement((p), KM_ORDER_RELAXED)
#define InterlockedExchange(p, v)                         KmSchedInterlockedExchange((p), (v), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedExchangeAcquire(p, v)                  KmSchedInterlockedExchange((p), (v), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedExchangeNoFence(p, v)                  KmSchedInterlockedExchange((p), (v), KM_ORDER_RELAXED)
#define InterlockedCompareExchange(p, e, c)               KmSchedInterlockedCompareExchange((p), (e), (c), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedCompareExchangeAcquire(p, e, c)        KmSchedInterlockedCompareExchange((p), (e), (c), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedCompareExchangeRelease(p, e, c)        KmSchedInterlockedCompareExchange((p), (e), (c), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedCompareExchangeNoFence(p, e, c)        KmSchedInterlockedCompareExchange((p), (e), (c), KM_ORDER_RELAXED)
#define InterlockedIncrement64(p)                         KmSchedInterlockedIncrement64((p), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedIncrementAcquire64(p)                  KmSchedInterlockedIncrement64((p), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedIncrementRelease64(p)                  KmSchedInterlockedIncrement64((p), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedIncrementNoFence64(p)                  KmSchedInterlockedIncrement64((p), KM_ORDER_RELAXED)
#define InterlockedDecrement64(p)                         KmSchedInterlockedDecrement64((p), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedDecrementAcquire64(p)                  KmSchedInterlockedDecrement64((p), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedDecrementRelease64(p)                  KmSchedInterlockedDecrement64((p), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedDecrementNoFence64(p)                  KmSchedInterlockedDecrement64((p), KM_ORDER_RELAXED)
#define InterlockedOr(p, v)                               KmSchedInterlockedOr((p), (v), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedOrAcquire(p, v)                        KmSchedInterlockedOr((p), (v), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedOrRelease(p, v)                        KmSchedInterlockedOr((p), (v), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedOrNoFence(p, v)                        KmSchedInterlockedOr((p), (v), KM_ORDER_RELAXED)
#define InterlockedAdd64(p, v)                            KmSchedInterlockedAdd64((p), (v), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedAddAcquire64(p, v)                     KmSchedInterlockedAdd64((p), (v), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedAddRelease64(p, v)                     KmSchedInterlockedAdd64((p), (v), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedAddNoFence64(p, v)                     KmSchedInterlockedAdd64((p), (v), KM_ORDER_RELAXED)
#define InterlockedExchangeAdd64(p, v)                    KmSchedInterlockedExchangeAdd64((p), (v), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedExchangeAddAcquire64(p, v)             KmSchedInterlockedExchangeAdd64((p), (v), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedExchangeAddRelease64(p, v)             KmSchedInterlockedExchangeAdd64((p), (v), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedExchangeAddNoFence64(p, v)             KmSchedInterlockedExchangeAdd64((p), (v), KM_ORDER_RELAXED)
#define InterlockedCompareExchangePointer(p, e, c)        KmSchedInterlockedCompareExchangePointer((p), (e), (c), KmSchedOrderAt(KM_ORDER_SEQ_CST, __FILE__, __LINE__))
#define InterlockedCompareExchangePointerAcquire(p, e, c) KmSchedInterlockedCompareExchangePointer((p), (e), (c), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define InterlockedCompareExchangePointerRelease(p, e, c) KmSchedInterlockedCompareExchangePointer((p), (e), (c), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define InterlockedCompareExchangePointerNoFence(p, e, c) KmSchedInterlockedCompareExchangePointer((p), (e), (c), KM_ORDER_RELAXED)

#undef ReadNoFence
#undef ReadAcquire
#undef ReadNoFence64
#undef ReadAcquire64
#undef ReadPointerNoFence
#undef ReadPointerAcquire
#undef WriteNoFence
#undef WriteRelease
#undef WriteNoFence64
#undef WriteRelease64
#undef KeMemoryBarrier
#undef MemoryBarrier

#define ReadNoFence(p)                                    KmSchedReadLong((volatile LONG*)(p), KM_ORDER_RELAXED)
#define ReadAcquire(p)                                    KmSchedReadLong((volatile LONG*)(p), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define ReadNoFence64(p)                                  KmSchedReadLong64((volatile LONG64*)(p), KM_ORDER_RELAXED)
#define ReadAcquire64(p)                                  KmSchedReadLong64((volatile LONG64*)(p), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define ReadPointerNoFence(p)                             KmSchedReadPointer((PVOID volatile*)(p), KM_ORDER_RELAXED)
#define ReadPointerAcquire(p)                             KmSchedReadPointer((PVOID volatile*)(p), KmSchedOrderAt(KM_ORDER_ACQUIRE, __FILE__, __LINE__))
#define WriteNoFence(p, v)                                KmSchedWriteLong((volatile LONG*)(p), (v), KM_ORDER_RELAXED)
#define WriteRelease(p, v)                                KmSchedWriteLong((volatile LONG*)(p), (v), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define WriteNoFence64(p, v)                              KmSchedWriteLong64((volatile LONG64*)(p), (v), KM_ORDER_RELAXED)
#define WriteRelease64(p, v)                              KmSchedWriteLong64((volatile LONG64*)(p), (v), KmSchedOrderAt(KM_ORDER_RELEASE, __FILE__, __LINE__))
#define KeMemoryBarrier()                                 (KmSchedFenceAt(__FILE__, __LINE__) ? KmSchedMemoryBarrier() : (void)0)
#define MemoryBarrier()                                   (KmSchedFenceAt(__FILE__, __LINE__) ? KmSchedMemoryBarrier() : (void)0)

#endif
