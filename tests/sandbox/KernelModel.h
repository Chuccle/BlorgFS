#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

unsigned char KmGetIrql(void);
void KmSetIrql(unsigned char Irql);

unsigned char KmRaiseIrql(unsigned char NewIrql);
void KmLowerIrql(unsigned char OldIrql);

void KmRequireIrqlAtMost(unsigned char Max, const char* Api);

typedef enum _KM_VIOLATION
{
    KmViolationNone = 0,
    KmViolationIrql,
    KmViolationLockOrder,
    KmViolationLockRecursion,
    KmViolationLockOwner,
    KmViolationPool,
    KmViolationDpc,
    KmViolationLifetime
} KM_VIOLATION;

void KmReportViolation(KM_VIOLATION Kind, const char* Format, ...);

void KmExpectViolation(KM_VIOLATION Kind);
KM_VIOLATION KmTakeViolation(void);

typedef struct _KM_LOCK
{
    int Id;

    const char* Name;

    CRITICAL_SECTION Cs;
    long Initialized;

    unsigned long OwnerThread;
    unsigned char OwnerPreviousIrql;

    int SchedState;
} KM_LOCK;

void KmInitializeLock(KM_LOCK* Lock, const char* Name);
unsigned char KmAcquireLock(KM_LOCK* Lock);

void KmRetireLocks(void);

void KmReleaseLock(KM_LOCK* Lock, unsigned char OldIrql);

void KmAcquireLockShared(KM_LOCK* Lock);
void KmReleaseLockShared(KM_LOCK* Lock);

int KmLocksHeld(void);

int KmHoldsLock(int Id);

void KmNoteLockAcquire(int Id, const char* Name);
void KmNoteLockRelease(int Id);

int KmAllocateLockId(void);

void KmReleaseLockId(int Id);

void KmReleaseLocksIn(const void* Block, size_t Size);

// For a block just allocated, not one being freed: only the first replay would
// give up the ids.
void KmForgetLocksIn(const void* Block, size_t Size);

int KmRenewLockId(const void* Lock, int Id);

void KmSetLockIdRecycling(int Enabled);

void KmResetLockOrder(void);

typedef struct _KM_DPC KM_DPC;

typedef void (*PKM_DPC_ROUTINE)(KM_DPC* Dpc, void* Context, void* Arg1, void* Arg2);

struct _KM_DPC
{
    PKM_DPC_ROUTINE Routine;
    void* Context;
    long Queued;
    struct _KM_DPC* Next;
};

void KmInitializeDpc(KM_DPC* Dpc, PKM_DPC_ROUTINE Routine, void* Context);
BOOLEAN KmInsertQueueDpc(KM_DPC* Dpc, void* Arg1, void* Arg2);

int KmDrainDpcs(void);

void KmFlushDpcs(void);

typedef struct _KM_TIMER
{
    KM_DPC* Dpc;
    long long DueTime;
    long Armed;
    struct _KM_TIMER* Next;
} KM_TIMER;

void KmInitializeTimer(KM_TIMER* Timer);

BOOLEAN KmSetTimer(KM_TIMER* Timer, long long DueTime, KM_DPC* Dpc);

BOOLEAN KmCancelTimer(KM_TIMER* Timer);

int KmAdvanceTime(long long Milliseconds);

void KmResetClock(void);

typedef enum _KM_OBJECT
{
    KmObjectPool = 0,
    KmObjectIrp,
    KmObjectWorkItem,
    KmObjectMdl,
    KmObjectSocket,
    KmObjectMax
} KM_OBJECT;

void KmObjectCreated(KM_OBJECT Kind);
void KmObjectDestroyed(KM_OBJECT Kind);
long KmObjectsLive(KM_OBJECT Kind);

void KmAssertQuiescent(const char* Where);

void KmResetObjects(void);

void KmAbsorbBaseline(void);

typedef void (*PKM_THREAD_ROUTINE)(void* Context);

typedef struct _KM_THREAD KM_THREAD;

KM_THREAD* KmStartThread(PKM_THREAD_ROUTINE Routine, void* Context);
void KmJoinThread(KM_THREAD* Thread);

void* KmGetThreadScratch(int Slot);
void KmSetThreadScratch(int Slot, void* Value);

typedef struct _KM_APC_STATE
{
    long Disabled;
    int OnBareThread;
} KM_APC_STATE;

KM_APC_STATE* KmApcState(void);

void KmResetPerThreadModelState(void);

typedef struct _KM_BARRIER
{
    volatile long Count;
    long Target;
} KM_BARRIER;

void KmInitializeBarrier(KM_BARRIER* Barrier, long Target);
void KmBarrierWait(KM_BARRIER* Barrier);

void KmJitter(void);

void KmReset(void);

#ifdef __cplusplus
}
#endif
