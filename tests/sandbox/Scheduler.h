#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KM_SCHED_MAX_THREADS 8

typedef void (*KM_SCHED_BODY)(void* Context);

typedef struct _KM_SCHED_RESULT
{
    unsigned __int64 OutcomeDigest;
    int Schedules;
    int MaxDepth;
    int Deadlocks;
    int Truncated;
    int Pruned;
    int Outcomes;
} KM_SCHED_RESULT;

// A proof only if Schedules ends below MaxSchedules.
KM_SCHED_RESULT KmExploreInterleavings(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context, int MaxSchedules);

// A sample: it proves nothing.
KM_SCHED_RESULT KmExploreInterleavingsSeeded(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context,
    int MaxSchedules, unsigned int Seed);

void KmSchedSetRaceDetection(int Enabled);
long KmSchedRaceCount(void);

void KmSchedTraceAccess(const void* Address, size_t Length, int IsWrite, const void* At);

void KmSchedNoteAccess(const void* Address, int IsWrite);

void KmSchedNoteAcquire(const void* LockAddress);
void KmSchedNoteRelease(const void* LockAddress);

void KmSchedNoteHandoff(const void* Object);
void KmSchedNoteReceipt(const void* Object);

// Call from Setup: it lasts one replay.
void KmSchedAllowRaces(const void* Address, size_t Length, int Writes);

void KmSchedSetReduction(int Enabled);

void KmSchedNoteFootprint(const void* Address, size_t Length, int IsWrite);

void KmSchedNoteAllocation(const void* Block, size_t Size);
void KmSchedNoteFree(const void* Block);

void KmSchedNoteOutcome(unsigned __int64 Outcome);

void KmSchedSpawn(KM_SCHED_BODY Routine, void* Context);

void KmSchedYield(void);

void KmSchedDelay(void);

int KmSchedActive(void);

int KmSchedSelfIndex(void);

unsigned long KmSchedThreadId(void);

typedef int (*KM_SCHED_PREDICATE)(void* Context);

// Claim in the callback, never after the return: only there can nothing run
// between the test and the claim.
typedef void (*KM_SCHED_CLAIM)(void* Context);

void KmSchedWaitUntilClaim(KM_SCHED_PREDICATE Predicate, void* PredicateContext,
    KM_SCHED_CLAIM Claim, void* ClaimContext, const char* What);

void KmSchedSetAtomicYields(int Enabled);

void KmSchedAtomicYield(void);

#define KM_ORDER_RELAXED  0
#define KM_ORDER_ACQUIRE  1
#define KM_ORDER_RELEASE  2
#define KM_ORDER_ACQ_REL  (KM_ORDER_ACQUIRE | KM_ORDER_RELEASE)
#define KM_ORDER_SEQ_CST  (KM_ORDER_ACQ_REL | 4)

long KmSchedInterlockedIncrement(long volatile* Target, int Order);
long KmSchedInterlockedDecrement(long volatile* Target, int Order);
long KmSchedInterlockedExchange(long volatile* Target, long Value, int Order);
long KmSchedInterlockedCompareExchange(long volatile* Target, long Exchange, long Comparand, int Order);
__int64 KmSchedInterlockedIncrement64(__int64 volatile* Target, int Order);
__int64 KmSchedInterlockedDecrement64(__int64 volatile* Target, int Order);
long KmSchedInterlockedOr(long volatile* Target, long Value, int Order);
__int64 KmSchedInterlockedAdd64(__int64 volatile* Target, __int64 Value, int Order);
__int64 KmSchedInterlockedExchangeAdd64(__int64 volatile* Target, __int64 Value, int Order);
void* KmSchedInterlockedCompareExchangePointer(void* volatile* Target, void* Exchange, void* Comparand, int Order);

long KmSchedReadLong(long volatile* Source, int Order);
__int64 KmSchedReadLong64(__int64 volatile* Source, int Order);
void* KmSchedReadPointer(void* volatile* Source, int Order);
void KmSchedWriteLong(long volatile* Target, long Value, int Order);
void KmSchedWriteLong64(__int64 volatile* Target, __int64 Value, int Order);
void KmSchedMemoryBarrier(void);

int KmSchedOrderAt(int Order, const char* File, int Line);
int KmSchedFenceAt(const char* File, int Line);

long KmSchedIndependentRelaxedLoadStore(long volatile* Source, long volatile* Target, long Value);

void KmSchedSetWeakMemory(int Enabled);

#ifdef __cplusplus
}
#endif
