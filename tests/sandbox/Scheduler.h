#pragma once

#include <stddef.h>

//
// Systematic interleaving exploration: run a concurrent body under EVERY
// thread schedule rather than under whichever one the OS happens to pick.
//
// This exists because the two tools either side of it cannot do this job.
// A stress test with real threads samples interleavings -- it passed a
// node table whose reap worker did not revalidate PinCount at all. CBMC
// encodes interleavings symbolically, but refuses any program with a
// shared variable of pointer type, and LIST_ENTRY.Flink is exactly that,
// so it checks nothing at all on this code.
//
// The approach here is the one CHESS used, taken to its conclusion: run
// the code concretely, but take the scheduler -- and the OS threads --
// away. Every modelled thread is a fiber on one host thread, so a
// scheduling point costs a stack-pointer swap rather than two kernel
// transitions and a context switch, and exactly one thread runs at a time,
// every lock operation and every KmJitter is a scheduling point, and the
// explorer replays the whole body once per distinct sequence of choices,
// depth-first, until the space is exhausted. Pointers cost nothing because
// they are real pointers.
//
// What it proves: for a body with a bounded number of scheduling points,
// no interleaving exists in which the assertions fail. That is a proof
// over schedules, not over input data -- the complement of what CBMC
// gives, which is why both are worth having.
//
// Memory is sequentially consistent by default: every thread sees every
// write as soon as it is made, so an exploration finds ordering bugs and
// missing mutual exclusion, not missing barriers. Weak memory is opt-in
// (KmSchedSetWeakMemory): a read through the shims may then return an
// older write than the last, as far as the orderings the driver asked for
// allow, which reaches what ARM64 and the compiler do to the counters and
// flags shared through ReadNoFence, ReadAcquire, WriteRelease and the
// weaker Interlocked forms. Store buffering and message passing are
// covered. Load buffering, which ARM64 allows for a relaxed read followed
// by an independent relaxed write, is explored only for a pair a test
// declares (KmSchedIndependentRelaxedLoadStore): a shim's read returns a
// write already made, so the driver's own reads and writes are never
// reordered that way. Plain accesses outside the shims are sequentially
// consistent in either mode.
//

#ifdef __cplusplus
extern "C" {
#endif

//
// Most modelled threads a single exploration may spawn. The executor
// keeps one fiber per slot for the life of the process and re-runs them
// each replay, so this bounds both the schedule vector's fan-out and the
// fiber pool.
//
#define KM_SCHED_MAX_THREADS 8

//
// A run of the body under one schedule. Called once per interleaving, and
// must set up and tear down all of its own state: the explorer replays it
// from scratch every time.
//
typedef void (*KM_SCHED_BODY)(void* Context);

typedef struct _KM_SCHED_RESULT
{
    unsigned __int64 OutcomeDigest; // order-independent summary of the outcome set
    int Schedules;       // distinct interleavings actually executed
    int MaxDepth;        // most scheduling points seen in any one run
    int Deadlocks;       // runs where every thread was blocked
    int Truncated;       // runs cut off at KM_SCHED_MAX_DEPTH
    int Pruned;          // runs the reduction stopped branching from
    int Outcomes;        // distinct KmSchedNoteOutcome values reported
} KM_SCHED_RESULT;

//
// Explores every interleaving of Body up to MaxSchedules. Returns when the
// space is exhausted or the cap is hit; Result->Schedules against the cap
// is how a caller tells "proved" from "sampled a lot".
//
// Setup runs first and spawns the threads; Teardown runs once every
// thread has finished. Both run on the exploring thread, outside the
// schedule, because a replay must start from the same state every time --
// state left behind by one interleaving would make the next one a
// different program.
KM_SCHED_RESULT KmExploreInterleavings(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context, int MaxSchedules);

//
// Samples MaxSchedules schedules uniformly at random instead of
// enumerating depth-first. No coverage claim -- breadth, not proof -- but
// it reaches spaces far too large to enumerate, at full scheduling
// granularity. Seeded, so a failure reproduces exactly. Deadlocks still
// unwind through the serial drain, and everything the enumeration path
// checks (violations, IRQL contracts, quiescence) is checked here too.
//
KM_SCHED_RESULT KmExploreInterleavingsSeeded(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context,
    int MaxSchedules, unsigned int Seed);

//
// Happens-before race detection over the explored schedules, FastTrack
// style: program order advances each modelled thread's vector clock, a
// lock release publishes it under the lock's identity, an acquire joins
// it, and two accesses to the same registered address race when neither
// covers the other. Opt-in per exploration; unchecked memory is whatever
// nobody registered.
//
void KmSchedSetRaceDetection(int Enabled);
long KmSchedRaceCount(void);

//
// Register one memory access by the calling modelled thread. IsWrite
// distinguishes the FastTrack epochs. Call sites today: bodies that want
// their own shared state checked. Lock words are deliberately NOT
// registered -- the model mutates SchedState non-atomically under the
// baton, so registering it would report modelling artifacts rather than
// driver bugs; the publish/join hooks still give protected accesses
// exact ordering.
//
void KmSchedNoteAccess(const void* Address, int IsWrite);

//
// Publish/join synchronization order for a lock. Acquire must be
// registered BEFORE the claiming write, release AFTER the releasing
// write -- both while the caller holds the baton, which is what makes
// the ordering exact.
//
void KmSchedNoteAcquire(const void* LockAddress);
void KmSchedNoteRelease(const void* LockAddress);

//
// Partial-order reduction, opt-in per exploration. Depth-first enumeration
// otherwise explores every order of steps that touch nothing in common,
// and those orders all end in the same state. With the reduction on, the
// explorer records which memory each step touched and skips an order once
// one equivalent to it has run (sleep sets; see Scheduler.c). Every
// reachable outcome, deadlock and violation is still reached.
//
// The footprints come from the primitives: lock operations, the
// interlocked and ReadNoFence-family shims, pool allocation and free, and
// the shim's shared queues. Memory a body shares without going through
// one of those must be registered with KmSchedNoteAccess or
// KmSchedNoteFootprint, or the reduction treats the steps touching it as
// independent. The driver's own plain accesses are not recorded: the
// reduction relies on them being protected by something that is.
//
void KmSchedSetReduction(int Enabled);

//
// Adds a range to the footprint of the calling thread's current step.
// Called by the primitives; a body calls it for shared memory it touches
// with plain accesses.
//
void KmSchedNoteFootprint(const void* Address, size_t Length, int IsWrite);

//
// Heap blocks allocated while an exploration runs, from the shim's
// allocators. Footprints name memory inside them by allocation order
// rather than address, which is what lets a footprint recorded in one
// replay be compared with steps taken in the next. Pool blocks are also
// reported when freed: their memory sits in the shim's quarantine rather
// than going back to the heap, and a step whose footprint lands in one is
// reported as a use after free, with or without the reduction.
//
void KmSchedNoteAllocation(const void* Block, size_t Size);
void KmSchedNoteFree(const void* Block);

//
// Reports what one run ended in, from Teardown. The explorer keeps the
// set of distinct values and returns its size and digest, which is how a
// reduced exploration is checked against the full one: on any space both
// can finish, the outcome sets must be identical.
//
void KmSchedNoteOutcome(unsigned __int64 Outcome);

//
// Copies the last exploration's outcome set, as the explorer stores it,
// and returns its size. A sharded search is checked one shard at a time:
// every outcome a shard reaches must also be one the reduced search
// reaches, and the reduced search reaches nothing the full one cannot,
// since each of its runs is a run of the full search.
//
int KmSchedCopyOutcomes(unsigned __int64* Outcomes, int Capacity);

//
// Splits the full search between Count processes; this one explores the
// runs of shard Index. Runs are grouped by their first few choices and the
// groups dealt out in turn, so the shards' runs together are exactly the
// unsharded search's. A run in another shard's group is still executed
// once, unrecorded, to find where the next group starts; its outcome is
// not reported and it is not counted. Ignored with the reduction on;
// KmSchedSetShard(0, 1) turns it off.
//
void KmSchedSetShard(int Index, int Count);

//
// Starts a thread that participates in the exploration. Only valid inside
// a body; the thread does not run until the scheduler picks it.
//
void KmSchedSpawn(KM_SCHED_BODY Routine, void* Context);

//
// A scheduling point. Every lock operation reaches one, and a test can
// place extra ones anywhere a preemption would be interesting.
//
void KmSchedYield(void);

//
// A sleep between two looks at something another thread will change. As
// KmSchedYield, except that a thread nothing has happened to since it last
// looked waits until another runs a step touching what it looks at (its
// footprint): looking again would see the same, and an exploration could
// otherwise poll for ever. A poll nothing is left to satisfy is therefore
// reported as a deadlock. Once a deadlocked run is being unwound a poll no
// longer waits, and one that goes on is reported, so spawn the thread that
// polls last, after those it waits for.
//
void KmSchedDelay(void);

//
// True while an exploration is running. The lock primitives consult this
// to decide between OS blocking and cooperative blocking -- an OS-blocking
// acquire would deadlock instantly here, because the thread holding the
// lock is suspended and only the scheduler can wake it.
//
int KmSchedActive(void);

//
// The calling modelled thread's index (0..KM_SCHED_MAX_THREADS-1), or -1
// when the caller is the exploring thread itself or no exploration is
// running. This is the identity primitive for everything per-thread in
// the model: the executor runs every modelled thread as a fiber on ONE
// OS thread, so OS-thread identity (TLS, GetCurrentThreadId) is shared
// by all of them and would alias their state together.
//
int KmSchedSelfIndex(void);

//
// A stable per-modelled-thread identifier for ownership checks (lock
// owner fields and the like). Under an exploration each modelled thread
// gets a distinct synthetic id in a range no real thread id occupies;
// outside one this is just GetCurrentThreadId(). Ownership comparisons
// must go through this rather than mixing the two.
//
unsigned long KmSchedThreadId(void);

//
// Cooperative lock support. Acquire spins over yields until Predicate
// holds, so a thread waiting on a held lock is simply not scheduled until
// the holder releases it.
//
typedef int (*KM_SCHED_PREDICATE)(void* Context);

//
// The claim is invoked by the scheduler, while the caller still holds the
// baton, immediately after the last successful predicate test. That
// adjacency IS the mutual-exclusion argument: no scheduling point exists
// between test and claim, so under the one-thread-at-a-time model nothing
// can invalidate the test in between. Callers must therefore claim through
// this callback rather than after return -- any yield between the two is
// a TOCTOU window, and one such window (in the spin lock) let two threads
// hold the same lock.
//
// On an abandoned schedule (see the deadlock note on
// KmExploreInterleavings) the predicate may never hold; the claim then
// runs without it once the drainer reaches this thread. The drain is
// serial, so the unearned grant still cannot race anything, and the
// caller's acquire/release bookkeeping stays consistent enough to exit.
//
// Called from Setup or Teardown -- on the exploring fiber itself -- a
// failed predicate can never be satisfied by waiting, because HandOff
// cannot park the explorer and no worker runs between two tests. That is
// a replay that ended holding state: it is reported as a violation and
// the claim runs anyway, so teardown bookkeeping stays consistent and
// the run fails loudly instead of spinning forever.
//
typedef void (*KM_SCHED_CLAIM)(void* Context);

void KmSchedWaitUntilClaim(KM_SCHED_PREDICATE Predicate, void* PredicateContext,
    KM_SCHED_CLAIM Claim, void* ClaimContext, const char* What);

//
// Interlocked operations as scheduling points.
//
// Lock-based code interleaves at its lock operations, but a refcount
// protocol has no locks -- the socket watchdog's whole arbitration is two
// threads racing an InterlockedDecrement, and the node table's pin count
// is the same shape. Without a scheduling point at the
// atomic itself the explorer can only run one thread's entire body then
// the other's, which is the two orderings a hand-written test already
// covers.
//
// The yield goes BEFORE the operation: that is the point at which the
// other thread's view of the counter can still change the outcome.
//
//
// Atomic-granularity preemption is opt-in per exploration.
//
// With it off, threads interleave at lock operations and explicit yields.
// That is enough for lock-based protocols like the node table's pin/retire
// arbitration, and it is the granularity that proof was mutation-verified
// at.
//
// With it on, every interlocked operation is also a scheduling point,
// which is required for a protocol that has no locks at all -- the socket
// watchdog's whole arbitration is two threads racing one
// InterlockedDecrement, and at lock granularity the explorer finds only
// the two orderings a hand-written test already covers.
//
// RESOLVED 2026-08-24. This used to record a known limitation: turning
// atomic yields on for the node-table proof reported replay divergence at
// depth 17, blamed on this scheduler and never tracked down.
//
// It was the lock models. Both ERESOURCE and push locks claimed the lock
// on the strength of their wait having returned, without re-testing
// the predicate. A waiter was promoted the moment its predicate held --
// not when it was next scheduled -- and the predicate discarded with it,
// so anything runnable in between could re-acquire
// and leave two threads believing they held the same lock. That makes the
// runnable set stop being a function of the schedule prefix, which is
// precisely what the divergence check reports.
//
// The first repair put re-test loops in the shim acquirers. The audit that
// followed found the class was not closed, twice over, and both are now
// fixed structurally rather than by convention:
//
// 1. KmSchedWaitUntil yielded the baton AFTER its final predicate test and
//    BEFORE returning, so a caller that claimed on return -- the spin lock
//    had no re-test loop -- still had a scheduling point between check and
//    claim. Two threads could both pass the check while the lock was free
//    and both claim afterwards; ten such interleavings exist in a trivial
//    two-thread body (SchedulerAudit.NoInterleavingDoubleGrantsTheSpinLock).
//    Claims now run inside KmSchedWaitUntilClaim, under the baton.
//
// 2. A deadlocked schedule woke every parked thread at once with "nothing
//    runnable". A shim whose acquire looped on the predicate re-tested,
//    found it false, and waited again -- forever. The join timed out, the
//    handle was closed on a live thread, and the zombie kept driving
//    scheduler state into the next replay (~7.5 s and one corrupted run
//    per deadlocked schedule:
//    SchedulerAudit.DeadlockedScheduleUnwindsPromptly). Deadlock now
//    drains the parked threads SERIALLY, in index order, recording no
//    choices: the abandoned run's bookkeeping stays consistent, its
//    threads exit promptly, and the next replay starts clean.
//
// The node-table pin proof has since run 2,000,000 atomic-granularity
// schedules to depth 42 with no divergence, no deadlock and no violation.
// That is a sample rather than a proof -- it hit the cap -- but it is
// three orders of magnitude past where the divergence used to appear.
//
// With partial-order reduction on (KmSchedSetReduction) both node-table
// bodies exhaust their atomic-granularity spaces in a few thousand runs:
// NodeTableSchedTest.NoAtomicInterleavingRetiresAPinnedNode and
// NodeTableRevivalSchedTest.NoAtomicInterleavingFreesARevivedNode.
//
void KmSchedSetAtomicYields(int Enabled);

//
// The scheduling point before a shared operation, under atomic yields; none
// otherwise. The interlocked and unlocked-access shims take it themselves.
// Every lock acquisition, timer and IRP cancellation shim calls it first,
// so that nothing read without a lock just before is one step with it: a
// check followed by the acquisition it should have been made under would
// otherwise never be seen to go stale. A release needs none, since moving
// it earlier only lets others in sooner.
//
void KmSchedAtomicYield(void);

//
// The ordering each shim below is asked for, as bits: an acquire joins
// what the write it reads released, a release publishes the writer's
// clock with its write, and a full fence also orders the access against
// every other full fence. The unsuffixed Interlocked operations are full
// fences; their Acquire, Release and NoFence forms are the weaker orders.
// They differ only under weak memory (KmSchedSetWeakMemory).
//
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

//
// The unlocked reads and writes the driver makes of memory other threads
// change: ReadNoFence, ReadAcquire, WriteRelease and their 64-bit and
// pointer forms. They are scheduling points under atomic yields for the
// same reason the interlocked operations are.
//
// Yielding only at locks and interlocked operations covers every
// interleaving only when nothing else is shared without a lock -- and
// these accesses exist precisely because something is. A node's RefCount
// and PinCount are dropped by interlocked operations under different
// locks and read back with ReadNoFence to decide whether the node is
// idle. Without a scheduling point at the read, the explorer runs each
// drop and its read as one step, and never reaches the schedule in which
// both droppers drop first and then both read.
//
long KmSchedReadLong(long volatile* Source, int Order);
__int64 KmSchedReadLong64(__int64 volatile* Source, int Order);
void* KmSchedReadPointer(void* volatile* Source, int Order);
void KmSchedWriteLong(long volatile* Target, long Value, int Order);
void KmSchedWriteLong64(__int64 volatile* Target, __int64 Value, int Order);
void KmSchedMemoryBarrier(void);

//
// Ordering mutants. Every access or fence a driver source file asks for
// with an ordering stronger than relaxed is a site, numbered in the order
// the process first reaches it. KM_ORDER_MUTANT=n in the environment
// weakens site n to relaxed for the whole process, or drops it if it is
// a fence, and KM_ORDER_SITES=1 prints each site as it is first reached.
// A proof that still passes with a site weakened does not depend on that
// ordering; verify.yml runs the weak-memory proofs once per site and
// fails on a site no proof depends on. Without either variable these
// return at once.
//
int KmSchedOrderAt(int Order, const char* File, int Line);
int KmSchedFenceAt(const char* File, int Line);

//
// A relaxed read of Source, then a relaxed write of Value to Target, which
// the caller promises are independent: neither Target nor Value comes from
// the read, and the two locations do not overlap (one that does is
// reported as a violation and nothing is accessed). Under weak memory the
// write may also take effect first; otherwise the read goes first. Returns
// what the read returned.
//
long KmSchedIndependentRelaxedLoadStore(long volatile* Source, long volatile* Target, long Value);

//
// Weak memory, opt-in per exploration: a read may return an older write
// than the last, as far as the orderings and full fences in the program
// allow, and each value it may return is a branch of the search. See the
// weak memory section of Scheduler.c for the model.
//
void KmSchedSetWeakMemory(int Enabled);

#ifdef __cplusplus
}
#endif
