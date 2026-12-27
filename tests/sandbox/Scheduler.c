#include "Scheduler.h"
#include "KernelModel.h"

#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>

// Built with /volatile:iso: volatile orders nothing here.

#define KM_SCHED_MAX_DEPTH   4096

#define KM_SCHED_ABANDONED_POLLS 64

#define KM_SCHED_NOT_STARTED (-2)

typedef enum _KM_SCHED_STATE
{
    KmSchedRunnable = 0,
    KmSchedBlocked,
    KmSchedDone
} KM_SCHED_STATE;

typedef struct __declspec(align(64)) _KM_SCHED_THREAD
{
    KM_SCHED_BODY Routine;
    void* Context;
    KM_SCHED_STATE State;

    KM_SCHED_PREDICATE Predicate;
    void* PredicateContext;
    const char* Waiting;
    int Ready;

    int Polls;
    int Changed;
} KM_SCHED_THREAD;

static KM_SCHED_THREAD Threads[KM_SCHED_MAX_THREADS];
static int ThreadCount = 0;
static int Current = -1;
static int Active = 0;

static long AtomicYields = 0;

static int RandomMode = 0;
static unsigned __int64 RngState = 0;

static int BlockedCount = 0;

#define KM_RACE_SLOTS 16384
#define KM_LOCK_SLOTS 2048
#define KM_RACE_GRANULE 64

typedef enum _KM_RACE_HOW
{
    KmRaceCompiled = 0,
    KmRaceNoted,
    KmRaceAtomic
} KM_RACE_HOW;

typedef struct _KM_RACE_ENTRY
{
    ULONG_PTR Granule;
    unsigned __int64 Run;
    unsigned __int64 Bytes;
    KM_RACE_HOW How;
    int WriteThread;
    unsigned long WriteClock;
    unsigned long ReadClock[KM_SCHED_MAX_THREADS + 1];

    const void* WriteAt;
    const void* ReadAt[KM_SCHED_MAX_THREADS + 1];
} KM_RACE_ENTRY;

typedef struct _KM_LOCK_CLOCK
{
    ULONG_PTR Name;
    unsigned long Clock[KM_SCHED_MAX_THREADS + 1];
} KM_LOCK_CLOCK;

static KM_RACE_ENTRY RaceTable[KM_RACE_SLOTS];
static unsigned __int64 RaceRun = 1;
static KM_LOCK_CLOCK LockClocks[KM_LOCK_SLOTS];
static unsigned long Vc[KM_SCHED_MAX_THREADS + 1][KM_SCHED_MAX_THREADS + 1];
static int RaceDetection = 0;
static int WeakMemory = 0;
static int Reduction = 0;
static int RaceStateDirty = 0;
static long RacesReported = 0;

#define KM_RACE_ALLOWED 16

static struct
{
    ULONG_PTR Start;
    ULONG_PTR End;
    int Writes;
} RaceAllowed[KM_RACE_ALLOWED];
static int RaceAllowedCount = 0;

static int LastClockSlot = -1;

void KmSchedSetRaceDetection(int Enabled)
{
    RaceDetection = Enabled;
}

long KmSchedRaceCount(void)
{
    return RacesReported;
}

static int NameMemory(const void* Address, ULONG_PTR* Name);

static unsigned RaceHash(ULONG_PTR Name)
{
    return (unsigned)(((unsigned __int64)Name * 0x9E3779B97F4A7C15ull) >> 40);
}

static KM_LOCK_CLOCK* LockClockFind(const void* Address)
{
    ULONG_PTR name;

    NameMemory(Address, &name);

    const unsigned start = RaceHash(name);

    for (unsigned i = 0; i < KM_LOCK_SLOTS; ++i)
    {
        KM_LOCK_CLOCK* entry = &LockClocks[(start + i) % KM_LOCK_SLOTS];

        if (!entry->Name)
        {
            entry->Name = name;
        }

        if (entry->Name == name)
        {
            return entry;
        }
    }

    KmReportViolation(KmViolationLifetime, "race detection ran out of slots");

    return NULL;
}

static unsigned long* RaceMyClock(int* SlotOut)
{
    const int me = KmSchedSelfIndex();
    const int slot = (me >= 0) ? me : KM_SCHED_MAX_THREADS;

    *SlotOut = slot;

    if (LastClockSlot != slot)
    {
        Vc[slot][slot]++;
        LastClockSlot = slot;
    }

    return Vc[slot];
}

static const char* CodeName(const void* At, char* Name, size_t Size)
{
    static int symbolsReady = 0;
    union
    {
        SYMBOL_INFO Info;
        char Room[sizeof(SYMBOL_INFO) + 128];
    } symbol = { 0 };
    IMAGEHLP_LINE64 line = { sizeof(line) };
    DWORD64 offset = 0;
    DWORD column = 0;

    const DWORD64 address = (DWORD64)(ULONG_PTR)At - 1;

    if (!symbolsReady)
    {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
        SymInitialize(GetCurrentProcess(), NULL, TRUE);
        symbolsReady = 1;
    }

    symbol.Info.SizeOfStruct = sizeof(symbol.Info);
    symbol.Info.MaxNameLen = 127;

    if (!SymFromAddr(GetCurrentProcess(), address, &offset, &symbol.Info) ||
        !SymGetLineFromAddr64(GetCurrentProcess(), address, &column, &line))
    {
        _snprintf_s(Name, Size, _TRUNCATE, "%p", At);
        return Name;
    }

    const char* file = strrchr(line.FileName, '\\');

    _snprintf_s(Name, Size, _TRUNCATE, "%s (%s:%lu)", symbol.Info.Name,
        file ? file + 1 : line.FileName, line.LineNumber);

    return Name;
}

static int RaceIsAllowed(const void* Address, int Writes)
{
    for (int i = 0; i < RaceAllowedCount; ++i)
    {
        if ((ULONG_PTR)Address >= RaceAllowed[i].Start && (ULONG_PTR)Address < RaceAllowed[i].End &&
            (RaceAllowed[i].Writes || !Writes))
        {
            return 1;
        }
    }

    return 0;
}

static void RaceReport(int OtherWrote, int Writes, const void* Address,
    int OtherSlot, const void* OtherAt, int MySlot, const void* MyAt)
{
    if (RaceIsAllowed(Address, OtherWrote && Writes))
    {
        return;
    }

    if (RacesReported < 8)
    {
        char mine[256];
        char other[256];

        fprintf(stderr,
            "[sched] RACE on %p: modelled thread %d %s in %s, then %d %s in %s\n", Address,
            OtherSlot, OtherWrote ? "wrote" : "read", CodeName(OtherAt, other, sizeof(other)),
            MySlot, Writes ? "wrote" : "read", CodeName(MyAt, mine, sizeof(mine)));
        fflush(stderr);
    }

    RacesReported++;

    KmReportViolation(KmViolationLifetime,
        "two threads' accesses to the same memory, at least one a write, that nothing orders");
}

static int RaceNoteGranule(const void* Address, ULONG_PTR Granule, unsigned __int64 Bytes,
    int IsWrite, KM_RACE_HOW How, int Slot, const unsigned long* Clock, const void* At)
{
    KM_RACE_ENTRY* own = NULL;
    KM_RACE_ENTRY* entry = NULL;
    const unsigned start = RaceHash(Granule);
    unsigned i = 0;

    for (; i < KM_RACE_SLOTS; ++i)
    {
        entry = &RaceTable[(start + i) % KM_RACE_SLOTS];

        if (entry->Run != RaceRun)
        {
            break;
        }

        if (entry->Granule != Granule || !(entry->Bytes & Bytes))
        {
            continue;
        }

        if (entry->Bytes == Bytes && entry->How == How)
        {
            own = entry;
        }

        if (KmRaceCompiled != entry->How && KmRaceCompiled != How &&
            (KmRaceAtomic == entry->How || KmRaceAtomic == How))
        {
            continue;
        }

        if (entry->WriteClock > Clock[entry->WriteThread])
        {
            RaceReport(1, IsWrite, Address,
                entry->WriteThread, entry->WriteAt, Slot, At);
        }

        for (int t = 0; IsWrite && t <= KM_SCHED_MAX_THREADS; ++t)
        {
            if (entry->ReadClock[t] > Clock[t])
            {
                RaceReport(0, 1, Address, t, entry->ReadAt[t], Slot, At);
            }
        }
    }

    if (!own)
    {
        if (KM_RACE_SLOTS == i)
        {
            return 0;
        }

        own = entry;
        ZeroMemory(own, sizeof(*own));
        own->Run = RaceRun;
        own->Granule = Granule;
        own->Bytes = Bytes;
        own->How = How;
    }

    if (IsWrite)
    {
        own->WriteThread = Slot;
        own->WriteClock = Clock[Slot];
        own->WriteAt = At;
        ZeroMemory(own->ReadClock, sizeof(own->ReadClock));
    }
    else
    {
        own->ReadClock[Slot] = Clock[Slot];
        own->ReadAt[Slot] = At;
    }

    return 1;
}

void KmSchedAllowRaces(const void* Address, size_t Length, int Writes)
{
    if (KM_RACE_ALLOWED == RaceAllowedCount)
    {
        KmReportViolation(KmViolationLifetime, "more than %d ranges allowed to race", KM_RACE_ALLOWED);
        return;
    }

    RaceAllowed[RaceAllowedCount].Start = (ULONG_PTR)Address;
    RaceAllowed[RaceAllowedCount].End = (ULONG_PTR)Address + Length;
    RaceAllowed[RaceAllowedCount].Writes = Writes;
    RaceAllowedCount++;
}

static void RaceNote(const void* Address, size_t Length, int IsWrite, KM_RACE_HOW How, const void* At)
{
    ULONG_PTR name;
    int slot;

    if (!(RaceDetection || Reduction) || Current < 0 || !Address || !Length)
    {
        return;
    }

    if (NameMemory(Address, &name))
    {
        char code[256];

        KmReportViolation(KmViolationPool, "thread %d touched a block freed earlier in this run, in %s",
            Current, CodeName(At, code, sizeof(code)));
    }

    RaceStateDirty = 1;

    const unsigned long* clock = RaceMyClock(&slot);
    const ULONG_PTR end = name + Length;

    while (name < end)
    {
        const unsigned first = (unsigned)(name % KM_RACE_GRANULE);
        const unsigned count = (unsigned)min(KM_RACE_GRANULE - first, end - name);
        const unsigned __int64 bytes = (~0ull >> (KM_RACE_GRANULE - count)) << first;

        if (!RaceNoteGranule(Address, name / KM_RACE_GRANULE, bytes, IsWrite, How, slot, clock, At))
        {
            KmReportViolation(KmViolationLifetime, "race detection ran out of slots");
            return;
        }

        name += count;
    }
}

void KmSchedTraceAccess(const void* Address, size_t Length, int IsWrite, const void* At)
{
    if (RaceIsAllowed(Address, 0))
    {
        KmSchedNoteFootprint(Address, Length, IsWrite);
    }

    RaceNote(Address, Length, IsWrite, KmRaceCompiled, At);
}

static void NoteAtomic(const volatile void* Address, size_t Length, int IsWrite, const void* At)
{
    KmSchedNoteFootprint((const void*)Address, Length, IsWrite);

    if (WeakMemory)
    {
        RaceNote((const void*)Address, Length, IsWrite, KmRaceAtomic, At);
    }
}

void KmSchedNoteAccess(const void* Address, int IsWrite)
{
    KmSchedNoteFootprint(Address, 1, IsWrite);
    RaceNote(Address, 1, IsWrite, KmRaceNoted, _ReturnAddress());
}

static void ClockJoin(unsigned long* Into, const unsigned long* From)
{
    for (int t = 0; t <= KM_SCHED_MAX_THREADS; ++t)
    {
        if (From[t] > Into[t])
        {
            Into[t] = From[t];
        }
    }
}

static void RaceAcquire(const void* Address, int Once)
{
    KM_LOCK_CLOCK* clock;
    int slot;

    if (!(RaceDetection || Reduction || WeakMemory) || !Address)
    {
        return;
    }

    RaceStateDirty = 1;

    unsigned long* const myVc = RaceMyClock(&slot);
    clock = LockClockFind(Address);

    if (!clock)
    {
        return;
    }

    ClockJoin(myVc, clock->Clock);

    if (Once)
    {
        ZeroMemory(clock->Clock, sizeof(clock->Clock));
    }
}

static void RaceRelease(const void* Address)
{
    KM_LOCK_CLOCK* clock;
    int slot;

    if (!(RaceDetection || Reduction || WeakMemory) || !Address)
    {
        return;
    }

    RaceStateDirty = 1;

    unsigned long* const myVc = RaceMyClock(&slot);
    clock = LockClockFind(Address);

    if (!clock)
    {
        return;
    }

    ClockJoin(clock->Clock, myVc);

    myVc[slot]++;
}

void KmSchedNoteAcquire(const void* LockAddress)
{
    KmSchedNoteFootprint(LockAddress, 1, 1);
    RaceAcquire(LockAddress, 0);
}

void KmSchedNoteRelease(const void* LockAddress)
{
    KmSchedNoteFootprint(LockAddress, 1, 1);
    RaceRelease(LockAddress);
}

void KmSchedNoteHandoff(const void* Object)
{
    RaceRelease(Object);
}

void KmSchedNoteReceipt(const void* Object)
{
    RaceAcquire(Object, 1);
}

static int Choice[KM_SCHED_MAX_DEPTH];
static int Options[KM_SCHED_MAX_DEPTH];

C_ASSERT(KM_SCHED_MAX_THREADS <= 8);

static unsigned short StateSnapshot[KM_SCHED_MAX_DEPTH];
static int Depth = 0;
static int RecordedDepth = 0;
static int Truncated = 0;
static int Deadlocked = 0;
static int DeadlockReported = 0;

#define KM_FOOTPRINT_SLOTS 16

typedef struct _KM_FOOTPRINT
{
    ULONG_PTR Start[KM_FOOTPRINT_SLOTS];
    ULONG_PTR End[KM_FOOTPRINT_SLOTS];
    unsigned char Write[KM_FOOTPRINT_SLOTS];
    unsigned char Count;

    unsigned char Overflow;

    unsigned char Merged;
} KM_FOOTPRINT;

static KM_FOOTPRINT Step;
static KM_FOOTPRINT StepFootprint[KM_SCHED_MAX_DEPTH][KM_SCHED_MAX_THREADS];

static unsigned char Picked[KM_SCHED_MAX_DEPTH];
static unsigned char RunnableSet[KM_SCHED_MAX_DEPTH];
static unsigned char Asleep[KM_SCHED_MAX_DEPTH];
static unsigned char Explored[KM_SCHED_MAX_DEPTH];

static unsigned char StepFresh[KM_SCHED_MAX_DEPTH];

static unsigned char ValueNode[KM_SCHED_MAX_DEPTH];
static int ValueOwner[KM_SCHED_MAX_DEPTH];

static int StepValues = 0;

static int StepNode = -1;
static int Pruned = 0;

static int SleeperCheck = 0;
static KM_FOOTPRINT SleeperFootprint;

static KM_FOOTPRINT Looked[KM_SCHED_MAX_THREADS];

static int FootprintReported = 0;

#define KM_WM_LOCATIONS 256
#define KM_WM_HISTORY 128

typedef struct _KM_WM_WRITE
{
    __int64 Value;

    unsigned long Released[KM_SCHED_MAX_THREADS + 1];
    unsigned long Clock;

    int Thread;
    int Node;
} KM_WM_WRITE;

typedef struct _KM_WM_LOCATION
{
    const volatile void* Address;
    int Size;
    int Count;

    int Seen[KM_SCHED_MAX_THREADS + 1];
    KM_WM_WRITE Writes[KM_WM_HISTORY];
} KM_WM_LOCATION;

static KM_WM_LOCATION WmLocations[KM_WM_LOCATIONS];
static int WmLocationCount = 0;

static unsigned long WmFenceClock[KM_SCHED_MAX_THREADS + 1];
static unsigned long WmFenced[KM_SCHED_MAX_THREADS + 1][KM_SCHED_MAX_THREADS + 1];
static unsigned long WmPending[KM_SCHED_MAX_THREADS + 1][KM_SCHED_MAX_THREADS + 1];

static int StaleNode = -1;
static ULONG_PTR StaleStart;
static ULONG_PTR StaleEnd;

static int ChooseValue(int Count);

void KmSchedSetWeakMemory(int Enabled)
{
    WeakMemory = Enabled;
}

static void WmFullFence(int Slot)
{
    KmSchedNoteFootprint((const void*)WmFenceClock, sizeof(WmFenceClock), 1);

    ClockJoin(Vc[Slot], WmFenceClock);
    ClockJoin(Vc[Slot], WmPending[Slot]);
    ZeroMemory(WmPending[Slot], sizeof(WmPending[Slot]));
    ClockJoin(WmFenceClock, Vc[Slot]);
    CopyMemory(WmFenced[Slot], Vc[Slot], sizeof(WmFenced[Slot]));
}

static __int64 WmLoad(const volatile void* Address, int Size)
{
    return (8 == Size) ? *(const volatile __int64*)Address : *(const volatile long*)Address;
}

static KM_WM_WRITE* WmAppend(KM_WM_LOCATION* Location, __int64 Value, int Slot)
{
    if (KM_WM_HISTORY == Location->Count)
    {
        KmReportViolation(KmViolationLifetime,
            "weak memory: more than %d writes to one location in a run", KM_WM_HISTORY);
        return NULL;
    }

    KM_WM_WRITE* write = &Location->Writes[Location->Count];

    write->Value = Value;
    write->Thread = Slot;
    write->Node = StepNode;
    ZeroMemory(write->Released, sizeof(write->Released));

    if (Slot >= 0)
    {
        write->Clock = Vc[Slot][Slot];
        Location->Seen[Slot] = Location->Count;
    }
    else
    {
        write->Clock = 0;

        for (int t = 0; t <= KM_SCHED_MAX_THREADS; ++t)
        {
            Location->Seen[t] = Location->Count;
        }
    }

    Location->Count++;

    return write;
}

static KM_WM_LOCATION* WmBegin(const volatile void* Address, int Size, int* Slot)
{
    if (!WeakMemory || Current < 0)
    {
        return NULL;
    }

    RaceStateDirty = 1;
    RaceMyClock(Slot);

    for (int i = 0; i < WmLocationCount; ++i)
    {
        KM_WM_LOCATION* location = &WmLocations[i];

        if (location->Address == Address)
        {
            const __int64 now = WmLoad(Address, Size);

            if (now != location->Writes[location->Count - 1].Value)
            {
                WmAppend(location, now, -1);
            }

            return location;
        }
    }

    if (KM_WM_LOCATIONS == WmLocationCount)
    {
        KmReportViolation(KmViolationLifetime,
            "weak memory: more than %d locations in a run", KM_WM_LOCATIONS);
        return NULL;
    }

    KM_WM_LOCATION* location = &WmLocations[WmLocationCount++];

    location->Address = Address;
    location->Size = Size;
    location->Count = 0;
    WmAppend(location, WmLoad(Address, Size), -1);

    return location;
}

static __int64 WmRead(KM_WM_LOCATION* Location, int Slot, int Order)
{
    int oldest = Location->Seen[Slot];

    for (int i = Location->Count - 1; i > oldest; --i)
    {
        const KM_WM_WRITE* write = &Location->Writes[i];

        if (write->Thread < 0 || write->Clock <= Vc[Slot][write->Thread])
        {
            oldest = i;
            break;
        }
    }

    const int read = Location->Count - 1 - ChooseValue(Location->Count - oldest);
    const KM_WM_WRITE* write = &Location->Writes[read];

    Location->Seen[Slot] = read;

    if (Reduction && StepNode >= 0 && 1 == Step.Count && !Step.Overflow)
    {
        int previous = StepNode - 1;

        while (previous >= 0 && (ValueNode[previous] || Picked[previous] != Picked[StepNode]))
        {
            previous--;
        }

        for (int i = read + 1; i < Location->Count; ++i)
        {
            if (Location->Writes[i].Node > previous)
            {
                StaleNode = Location->Writes[i].Node;
                StaleStart = Step.Start[0];
                StaleEnd = Step.End[0];
                break;
            }
        }
    }

    ClockJoin((Order & KM_ORDER_ACQUIRE) ? Vc[Slot] : WmPending[Slot], write->Released);

    return write->Value;
}

static void WmWrite(KM_WM_LOCATION* Location, int Slot, int ReadModifyWrite, int Order)
{
    unsigned long continued[KM_SCHED_MAX_THREADS + 1] = { 0 };

    if (ReadModifyWrite)
    {
        const KM_WM_WRITE* read = &Location->Writes[Location->Count - 1];

        CopyMemory(continued, read->Released, sizeof(continued));
        ClockJoin((Order & KM_ORDER_ACQUIRE) ? Vc[Slot] : WmPending[Slot], read->Released);
    }

    KM_WM_WRITE* write = WmAppend(Location, WmLoad(Location->Address, Location->Size), Slot);

    if (write)
    {
        ClockJoin(write->Released, (Order & KM_ORDER_RELEASE) ? Vc[Slot] : WmFenced[Slot]);
        ClockJoin(write->Released, continued);
    }

    Vc[Slot][Slot]++;
}

static KM_WM_LOCATION* WmBeginReadModifyWrite(const volatile void* Address, int Size, int Order, int* Slot)
{
    KM_WM_LOCATION* location = WmBegin(Address, Size, Slot);

    if (location && KM_ORDER_SEQ_CST == Order)
    {
        WmFullFence(*Slot);
    }

    return location;
}

static void WmEndReadModifyWrite(KM_WM_LOCATION* Location, int Slot, int Order)
{
    if (Location)
    {
        WmWrite(Location, Slot, 1, Order);

        if (KM_ORDER_SEQ_CST == Order)
        {
            WmFullFence(Slot);
        }
    }
}

static void WmForget(ULONG_PTR Start, ULONG_PTR End)
{
    for (int i = 0; i < WmLocationCount; )
    {
        const ULONG_PTR address = (ULONG_PTR)WmLocations[i].Address;

        if (address >= Start && address < End)
        {
            WmLocations[i] = WmLocations[--WmLocationCount];
        }
        else
        {
            ++i;
        }
    }
}

#define KM_TRACKED_BLOCKS 4096

typedef struct _KM_BLOCK
{
    ULONG_PTR Start;
    ULONG_PTR End;
    unsigned Serial;
    int Freed;
} KM_BLOCK;

static KM_BLOCK Blocks[KM_TRACKED_BLOCKS];
static int BlockCount = 0;
static unsigned BlockSerial = 0;

static int BlocksOverflowed = 0;

#define KM_BLOCK_TAG ((ULONG_PTR)1 << 63)

C_ASSERT(sizeof(ULONG_PTR) == 8);

static int ReplayedDepth = 0;

#define KM_OUTCOME_SLOTS 65536

static unsigned __int64 OutcomeSet[KM_OUTCOME_SLOTS];
static int OutcomeCount = 0;
static unsigned __int64 OutcomeDigest = 0;

static int NameMemory(const void* Address, ULONG_PTR* Name)
{
    const ULONG_PTR address = (ULONG_PTR)Address;
    int low = 0;
    int high = BlockCount - 1;

    while (low <= high)
    {
        const int middle = (low + high) / 2;
        const KM_BLOCK* block = &Blocks[middle];

        if (address < block->Start)
        {
            high = middle - 1;
        }
        else if (address >= block->End)
        {
            low = middle + 1;
        }
        else
        {
            *Name = KM_BLOCK_TAG | ((ULONG_PTR)block->Serial << 32) | (address - block->Start);
            return block->Freed;
        }
    }

    *Name = address;

    return 0;
}

void KmSchedNoteFootprint(const void* Address, size_t Length, int IsWrite)
{
    if (Current < 0 || !Address)
    {
        return;
    }

    ULONG_PTR start;

    if (NameMemory(Address, &start))
    {
        KmReportViolation(KmViolationPool,
            "thread %d touched a block freed earlier in this run, %zu bytes in (depth %d)",
            Current, (size_t)(unsigned)start, Depth);
    }

    if (!Reduction || Step.Overflow)
    {
        return;
    }

    if (BlocksOverflowed)
    {
        Step.Overflow = 1;
        return;
    }

    const ULONG_PTR end = start + (Length ? Length : 1);

    for (int i = 0; i < Step.Count; ++i)
    {
        if (Step.Start[i] == start && Step.End[i] == end)
        {
            Step.Write[i] |= (unsigned char)(IsWrite != 0);
            return;
        }
    }

    if (Step.Count == KM_FOOTPRINT_SLOTS)
    {
        Step.Overflow = 1;
        return;
    }

    Step.Start[Step.Count] = start;
    Step.End[Step.Count] = end;
    Step.Write[Step.Count] = (unsigned char)(IsWrite != 0);
    Step.Count++;
}

void KmSchedNoteAllocation(const void* Block, size_t Size)
{
    if (!Active || !Block)
    {
        return;
    }

    WmForget((ULONG_PTR)Block, (ULONG_PTR)Block + (Size ? Size : 1));

    if (BlockCount == KM_TRACKED_BLOCKS)
    {
        BlocksOverflowed = 1;
        return;
    }

    const ULONG_PTR start = (ULONG_PTR)Block;
    const ULONG_PTR end = start + (Size ? Size : 1);
    int at = 0;

    while (at < BlockCount && Blocks[at].End <= start)
    {
        at++;
    }

    int past = at;

    while (past < BlockCount && Blocks[past].Start < end)
    {
        past++;
    }

    memmove(&Blocks[at + 1], &Blocks[past], (BlockCount - past) * sizeof(Blocks[0]));
    BlockCount += 1 - (past - at);

    Blocks[at].Start = start;
    Blocks[at].End = end;
    Blocks[at].Serial = ++BlockSerial;
    Blocks[at].Freed = 0;
}

void KmSchedNoteFree(const void* Block)
{
    if (!Active || !Block)
    {
        return;
    }

    for (int i = 0; i < BlockCount; ++i)
    {
        if (Blocks[i].Start == (ULONG_PTR)Block)
        {
            Blocks[i].Freed = 1;
            return;
        }
    }
}

static int FootprintsConflict(const KM_FOOTPRINT* A, const KM_FOOTPRINT* B)
{
    if (A->Overflow || B->Overflow)
    {
        return 1;
    }

    for (int i = 0; i < A->Count; ++i)
    {
        for (int j = 0; j < B->Count; ++j)
        {
            if ((A->Write[i] | B->Write[j]) &&
                A->Start[i] < B->End[j] && B->Start[j] < A->End[i])
            {
                return 1;
            }
        }
    }

    return 0;
}

static int FootprintsEqual(const KM_FOOTPRINT* A, const KM_FOOTPRINT* B)
{
    if (A->Count != B->Count || A->Overflow != B->Overflow)
    {
        return 0;
    }

    for (int i = 0; i < A->Count; ++i)
    {
        if (A->Start[i] != B->Start[i] || A->End[i] != B->End[i] || A->Write[i] != B->Write[i])
        {
            return 0;
        }
    }

    return 1;
}

static void FootprintMerge(KM_FOOTPRINT* Into, const KM_FOOTPRINT* From)
{
    Into->Merged = 1;
    Into->Overflow |= From->Overflow;

    for (int j = 0; j < From->Count && !Into->Overflow; ++j)
    {
        int i = 0;

        while (i < Into->Count && (Into->Start[i] != From->Start[j] || Into->End[i] != From->End[j]))
        {
            i++;
        }

        if (i == Into->Count)
        {
            if (KM_FOOTPRINT_SLOTS == Into->Count)
            {
                Into->Overflow = 1;
                break;
            }

            Into->Start[i] = From->Start[j];
            Into->End[i] = From->End[j];
            Into->Write[i] = 0;
            Into->Count++;
        }

        Into->Write[i] |= From->Write[j];
    }
}

static int FootprintMatches(const KM_FOOTPRINT* Step, const KM_FOOTPRINT* Recorded)
{
    if (!Recorded->Merged)
    {
        return FootprintsEqual(Step, Recorded);
    }

    if (Recorded->Overflow)
    {
        return 1;
    }

    if (Step->Overflow)
    {
        return 0;
    }

    for (int j = 0; j < Step->Count; ++j)
    {
        int i = 0;

        while (i < Recorded->Count &&
               (Recorded->Start[i] != Step->Start[j] || Recorded->End[i] != Step->End[j]))
        {
            i++;
        }

        if (i == Recorded->Count || (Step->Write[j] && !Recorded->Write[i]))
        {
            return 0;
        }
    }

    return 1;
}

void KmSchedSetReduction(int Enabled)
{
    Reduction = Enabled;
}

void KmSchedNoteOutcome(unsigned __int64 Outcome)
{
    unsigned __int64 mixed = Outcome + 0x9E3779B97F4A7C15ull;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
    mixed ^= mixed >> 31;

    if (0 == mixed)
    {
        mixed = 1;
    }

    unsigned slot = (unsigned)mixed & (KM_OUTCOME_SLOTS - 1);

    while (OutcomeSet[slot])
    {
        if (OutcomeSet[slot] == mixed)
        {
            return;
        }

        slot = (slot + 1) & (KM_OUTCOME_SLOTS - 1);
    }

    if (OutcomeCount == KM_OUTCOME_SLOTS / 2)
    {
        KmReportViolation(KmViolationLifetime,
            "more than %d distinct outcomes in one exploration", KM_OUTCOME_SLOTS / 2);
        return;
    }

    OutcomeSet[slot] = mixed;
    OutcomeCount++;

    OutcomeDigest += mixed;
}

static void ResetOutcomes(void)
{
    if (OutcomeCount)
    {
        ZeroMemory(OutcomeSet, sizeof(OutcomeSet));
        OutcomeCount = 0;
    }

    OutcomeDigest = 0;
}

static int Abandoned = 0;

static void* MainFiber = NULL;
static void* Fibers[KM_SCHED_MAX_THREADS];
static long FiberMode = 0;

static DWORD SelfFls = FLS_OUT_OF_INDEXES;

// Not inferred from SelfFls: FlsAlloc can return index 0.
static long SelfFlsReady = 0;

#define KM_SCHED_ID_BASE 0xE0000000ul

static long KmAtomicGet(long* Target)
{
    return _InterlockedOr(Target, 0);
}

static long KmAtomicExchange(long* Target, long Value)
{
    return _InterlockedExchange(Target, Value);
}

int KmSchedActive(void)
{
    return Active;
}

int KmSchedSelfIndex(void)
{
    if (0 == KmAtomicGet(&SelfFlsReady))
    {
        return -1;
    }

    void* value = FlsGetValue(SelfFls);
    return value ? ((int)(INT_PTR)value - 1) : -1;
}

unsigned long KmSchedThreadId(void)
{
    const int me = KmSchedSelfIndex();

    if (me >= 0)
    {
        return KM_SCHED_ID_BASE + (unsigned long)me;
    }

    return GetCurrentThreadId();
}

void CALLBACK FiberTrampoline(PVOID Parameter);

static void EnsureFibers(void)
{
    if (0 == KmAtomicExchange(&FiberMode, 1))
    {
        SelfFls = FlsAlloc(NULL);

        MainFiber = ConvertThreadToFiber(NULL);

        if (!MainFiber)
        {
            fprintf(stderr, "[sched] ConvertThreadToFiber failed\n");
            exit(2);
        }

        KmAtomicExchange(&SelfFlsReady, 1);
    }

    for (int i = 0; i < KM_SCHED_MAX_THREADS; ++i)
    {
        if (!Fibers[i])
        {
            Fibers[i] = CreateFiber(0, FiberTrampoline, (LPVOID)(INT_PTR)i);
        }
    }
}

static void RefreshRunnable(void)
{
    if (0 == BlockedCount)
    {
        return;
    }

    const int stepping = Current;
    Current = -1;

    for (int i = 0; i < ThreadCount; ++i)
    {
        Threads[i].Ready = Threads[i].State == KmSchedBlocked && Threads[i].Predicate &&
            Threads[i].Predicate(Threads[i].PredicateContext);
    }

    Current = stepping;
}

static int RngNext(int Bound)
{
    RngState ^= RngState >> 12;
    RngState ^= RngState << 25;
    RngState ^= RngState >> 27;
    const unsigned __int64 value = RngState * 2685821657736338717ull;

    return (int)(value % (unsigned __int64)Bound);
}

static int ReduceFreshNode(const int* Runnable, int Count)
{
    unsigned char runnableSet = 0;
    unsigned char asleep = 0;

    for (int i = 0; i < Count; ++i)
    {
        runnableSet |= (unsigned char)(1u << Runnable[i]);
    }

    if (Depth > 0)
    {
        int parent = Depth - 1;

        while (parent > 0 && ValueNode[parent])
        {
            parent--;
        }

        const int ran = Picked[parent];
        const KM_FOOTPRINT* taken = &StepFootprint[parent][ran];
        const unsigned candidates = (Asleep[parent] | Explored[parent]) & ~(1u << ran);

        for (int t = 0; t < ThreadCount; ++t)
        {
            if ((candidates & (1u << t)) &&
                !FootprintsConflict(&StepFootprint[parent][t], taken))
            {
                asleep |= (unsigned char)(1u << t);
                StepFootprint[Depth][t] = StepFootprint[parent][t];
            }
        }
    }

    const unsigned awake = runnableSet & ~asleep;

    if (0 == awake)
    {
        return 0;
    }

    unsigned long first;
    _BitScanForward(&first, awake);

    RunnableSet[Depth] = runnableSet;
    Asleep[Depth] = asleep;
    Explored[Depth] = 0;
    Picked[Depth] = (unsigned char)first;
    StepFresh[Depth] = 1;

    return 1;
}

static int ChooseValue(int Count)
{
    if (Count <= 1)
    {
        return 0;
    }

    StepValues = 1;

    if (RandomMode && !Abandoned)
    {
        return RngNext(Count);
    }

    if (Abandoned || Pruned || RandomMode)
    {
        return 0;
    }

    if (Depth >= KM_SCHED_MAX_DEPTH)
    {
        Truncated = 1;
        return 0;
    }

    if (Depth >= RecordedDepth)
    {
        Choice[Depth] = 0;
        Options[Depth] = Count;
        StateSnapshot[Depth] = 0;
        ValueNode[Depth] = 1;
        ValueOwner[Depth] = StepNode;
        RecordedDepth = Depth + 1;
    }
    else if (!ValueNode[Depth] || Options[Depth] != Count)
    {
        KmReportViolation(KmViolationLifetime,
            "scheduler replay diverged at depth %d: a read had %d values to choose from, "
            "expected %d", Depth, Count, ValueNode[Depth] ? Options[Depth] : 0);
    }

    return Choice[Depth++];
}

static int StaleReadRepeats(void)
{
    KM_FOOTPRINT own = Step;

    for (int i = 0; i < own.Count; ++i)
    {
        if (own.Start[i] == StaleStart && own.End[i] == StaleEnd && !own.Write[i])
        {
            own.Count--;
            own.Start[i] = own.Start[own.Count];
            own.End[i] = own.End[own.Count];
            own.Write[i] = own.Write[own.Count];
            break;
        }
    }

    for (int d = StaleNode; d < StepNode; ++d)
    {
        if (!ValueNode[d] && FootprintsConflict(&own, &StepFootprint[d][Picked[d]]))
        {
            return 0;
        }
    }

    return 1;
}

static int ChooseNext(void)
{
    if (Reduction)
    {
        if (StepNode >= 0)
        {
            KM_FOOTPRINT* recorded = &StepFootprint[StepNode][Picked[StepNode]];

            if (StepNode < ReplayedDepth && !FootprintReported &&
                !FootprintMatches(&Step, recorded))
            {
                FootprintReported = 1;

                KmReportViolation(KmViolationLifetime,
                    "partial-order reduction: a replayed step touched different memory than "
                    "when it was recorded (depth %d)", StepNode);
            }

            if (StepFresh[StepNode])
            {
                *recorded = Step;
                recorded->Merged = (unsigned char)StepValues;
                StepFresh[StepNode] = 0;
            }
            else if (recorded->Merged || StepValues)
            {
                FootprintMerge(recorded, &Step);
            }
            else
            {
                *recorded = Step;
            }

            if (StaleNode >= 0 && StaleReadRepeats())
            {
                Pruned = 1;
            }

            StepNode = -1;
        }
        else if (SleeperCheck)
        {
            SleeperCheck = 0;

            if (!FootprintReported && !FootprintMatches(&Step, &SleeperFootprint))
            {
                FootprintReported = 1;

                KmReportViolation(KmViolationLifetime,
                    "partial-order reduction: a sleeping thread's step changed under steps "
                    "recorded as independent of it -- a shared access is missing from a "
                    "footprint (depth %d)", Depth);
            }
        }

        Step.Count = 0;
        Step.Overflow = 0;
        StepValues = 0;
        StaleNode = -1;
    }

    RefreshRunnable();

    int runnable[KM_SCHED_MAX_THREADS];
    int count = 0;
    unsigned short snapshot = 0;

    for (int i = 0; i < ThreadCount; ++i)
    {
        const int ready = Threads[i].State == KmSchedBlocked && Threads[i].Ready;

        if (Threads[i].State == KmSchedRunnable || ready)
        {
            runnable[count++] = i;
        }

        snapshot |= (unsigned short)((ready ? 3u : (unsigned)Threads[i].State) << (2 * i));
    }

    if (RandomMode && !Abandoned && count > 0)
    {
        Depth++;
        return runnable[RngNext(count)];
    }

    if (Abandoned)
    {
        if (count > 0)
        {
            Depth++;
            return runnable[0];
        }

        for (int i = 0; i < ThreadCount; ++i)
        {
            if (Threads[i].State == KmSchedBlocked)
            {
                Threads[i].State = KmSchedRunnable;
                Threads[i].Predicate = NULL;
                Threads[i].Waiting = NULL;
                BlockedCount--;
                Depth++;
                return i;
            }
        }

        return -1;
    }

    if (0 == count)
    {
        int blocked = -1;

        for (int i = 0; i < ThreadCount; ++i)
        {
            if (Threads[i].State == KmSchedBlocked)
            {
                blocked = i;
                break;
            }
        }

        if (blocked < 0)
        {
            return -1;
        }

        if (!DeadlockReported)
        {
            DeadlockReported = 1;

            fprintf(stderr, "\n[sched] DEADLOCK at depth %d\n", Depth);

            for (int t = 0; t < ThreadCount; ++t)
            {
                fprintf(stderr, "[sched]   thread %d state=%d waiting=%s\n",
                    t, (int)Threads[t].State,
                    Threads[t].Waiting ? Threads[t].Waiting : "-");
            }

            fprintf(stderr, "[sched]   prefix:");

            for (int d = 0; d <= Depth && d < 40; ++d)
            {
                fprintf(stderr, " %d/%d", Choice[d], Options[d]);
            }

            fprintf(stderr, "\n\n");
        }

        Deadlocked = 1;
        Abandoned = 1;

        Threads[blocked].State = KmSchedRunnable;
        Threads[blocked].Predicate = NULL;
        Threads[blocked].Waiting = NULL;
        BlockedCount--;
        Depth++;

        return blocked;
    }

    if (Depth >= KM_SCHED_MAX_DEPTH)
    {
        Truncated = 1;
        Depth++;

        return runnable[0];
    }

    if (Pruned)
    {
        Depth++;
        return runnable[0];
    }

    if (Depth >= RecordedDepth)
    {
        if (Reduction && !ReduceFreshNode(runnable, count))
        {
            Pruned = 1;
            SleeperCheck = 1;
            SleeperFootprint = StepFootprint[Depth][runnable[0]];
            Depth++;

            return runnable[0];
        }

        Choice[Depth] = 0;
        Options[Depth] = count;
        StateSnapshot[Depth] = snapshot;
        ValueNode[Depth] = 0;
        RecordedDepth = Depth + 1;
    }
    else if (ValueNode[Depth] || Options[Depth] != count || StateSnapshot[Depth] != snapshot)
    {
        fprintf(stderr, "\n[sched] DIVERGENCE at depth %d: %d runnable, state 0x%04x, expected 0x%04x (RD=%d)\n",
            Depth, count, (unsigned)snapshot, (unsigned)StateSnapshot[Depth], RecordedDepth);

        for (int i = 0; i < ThreadCount; ++i)
        {
            fprintf(stderr, "[sched]   thread %d state=%d waiting=%s\n",
                i, (int)Threads[i].State, Threads[i].Waiting ? Threads[i].Waiting : "-");
        }

        fprintf(stderr, "[sched]   prefix:");

        for (int d = 0; d <= Depth && d < 40; ++d)
        {
            fprintf(stderr, " %d/%d", Choice[d], Options[d]);
        }

        fprintf(stderr, "\n");
        fflush(stderr);

        KmReportViolation(KmViolationLifetime,
            "scheduler replay diverged at depth %d: state 0x%04x, expected 0x%04x",
            Depth, (unsigned)snapshot, (unsigned)StateSnapshot[Depth]);
    }

    const int picked = Reduction ? Picked[Depth] : runnable[Choice[Depth] % count];

    if (Reduction)
    {
        Explored[Depth] |= (unsigned char)(1u << picked);
        StepNode = Depth;
    }

    Depth++;

    return picked;
}

static void NoteStepForPollers(void)
{
    for (int t = 0; t < ThreadCount; ++t)
    {
        if (!Threads[t].Polls)
        {
            continue;
        }

        if (t == Current)
        {
            FootprintMerge(&Looked[t], &Step);
        }
        else if (!Reduction || FootprintsConflict(&Looked[t], &Step))
        {
            Threads[t].Changed = 1;
        }
    }
}

static int TakeStep(void)
{
    if (Current >= 0)
    {
        NoteStepForPollers();
    }

    const int next = ChooseNext();

    if (next >= 0 && Threads[next].State == KmSchedBlocked)
    {
        Threads[next].State = KmSchedRunnable;
        Threads[next].Predicate = NULL;
        Threads[next].Waiting = NULL;
        BlockedCount--;
    }

    return next;
}

static void HandOff(int Blocking, KM_SCHED_PREDICATE Predicate, void* PredicateContext, const char* What)
{
    const int me = KmSchedSelfIndex();

    if (me < 0 || !Active)
    {
        return;
    }

    if (Blocking)
    {
        Threads[me].State = KmSchedBlocked;
        Threads[me].Predicate = Predicate;
        Threads[me].PredicateContext = PredicateContext;
        Threads[me].Waiting = What;
        BlockedCount++;
    }

    Current = TakeStep();

    if (Current != me && Current >= 0)
    {
        SwitchToFiber(Fibers[Current]);
    }
}

void KmSchedYield(void)
{
    if (!Active)
    {
        return;
    }

    HandOff(0, NULL, NULL, NULL);
}

static int HasChanged(void* Context)
{
    return ((const KM_SCHED_THREAD*)Context)->Changed;
}

void KmSchedDelay(void)
{
    const int me = KmSchedSelfIndex();

    if (me < 0 || !Active)
    {
        return;
    }

    if (Abandoned && ++Threads[me].Polls > KM_SCHED_ABANDONED_POLLS)
    {
        KmReportViolation(KmViolationLifetime, "a poll that nothing left can satisfy");
    }

    if (!Threads[me].Polls || Threads[me].Changed || Abandoned)
    {
        HandOff(0, NULL, NULL, NULL);
    }
    else
    {
        HandOff(1, HasChanged, &Threads[me], "something it polls to change");
    }

    if (!Threads[me].Polls)
    {
        Threads[me].Polls = 1;
    }

    Threads[me].Changed = 0;
    memset(&Looked[me], 0, sizeof(Looked[me]));
}

void KmSchedWaitUntilClaim(KM_SCHED_PREDICATE Predicate, void* PredicateContext,
    KM_SCHED_CLAIM Claim, void* ClaimContext, const char* What)
{
    if (!Active)
    {
        return;
    }

    if (KmSchedSelfIndex() < 0)
    {
        if (!Predicate(PredicateContext))
        {
            KmReportViolation(KmViolationLifetime,
                "%s waited on from the exploring thread with nothing left "
                "that could satisfy it -- a replay ended holding state", What);
        }

        Claim(ClaimContext);
        return;
    }

    HandOff(1, Predicate, PredicateContext, What);

    KmSchedNoteFootprint(PredicateContext, 1, 1);

    while (!Predicate(PredicateContext))
    {
        if (Abandoned)
        {
            break;
        }

        HandOff(1, Predicate, PredicateContext, What);

        KmSchedNoteFootprint(PredicateContext, 1, 1);
    }

    Claim(ClaimContext);
}

void CALLBACK FiberTrampoline(PVOID Parameter)
{
    const int me = (int)(INT_PTR)Parameter;

    FlsSetValue(SelfFls, (PVOID)(INT_PTR)(me + 1));

    for (;;)
    {
        Threads[me].Routine(Threads[me].Context);

        Threads[me].State = KmSchedDone;
        Current = TakeStep();

        if (Current >= 0)
        {
            SwitchToFiber(Fibers[Current]);
        }
        else
        {
            SwitchToFiber(MainFiber);
        }
    }
}

void KmSchedSpawn(KM_SCHED_BODY Routine, void* Context)
{
    EnsureFibers();

    if (ThreadCount >= KM_SCHED_MAX_THREADS)
    {
        KmReportViolation(KmViolationLifetime, "more than %d scheduled threads", KM_SCHED_MAX_THREADS);
        return;
    }

    const int index = ThreadCount++;

    Threads[index].Routine = Routine;
    Threads[index].Context = Context;
    Threads[index].State = KmSchedRunnable;
    Threads[index].Predicate = NULL;
    Threads[index].Waiting = NULL;
    Threads[index].Polls = 0;
    Threads[index].Changed = 0;
    Threads[index].Ready = 0;
}

static void RunOnce(KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context)
{
    KmResetPerThreadModelState();

    ThreadCount = 0;
    BlockedCount = 0;
    Current = KM_SCHED_NOT_STARTED;

    if (RaceStateDirty)
    {
        ZeroMemory(Vc, sizeof(Vc));
        RaceRun++;
        ZeroMemory(LockClocks, sizeof(LockClocks));
        ZeroMemory(WmFenceClock, sizeof(WmFenceClock));
        ZeroMemory(WmFenced, sizeof(WmFenced));
        ZeroMemory(WmPending, sizeof(WmPending));
        LastClockSlot = -1;
        RaceStateDirty = 0;
    }

    RaceAllowedCount = 0;
    WmLocationCount = 0;
    StepValues = 0;
    StaleNode = -1;

    Depth = 0;
    Truncated = 0;
    Deadlocked = 0;
    Abandoned = 0;
    Pruned = 0;
    StepNode = -1;
    SleeperCheck = 0;
    BlockCount = 0;
    BlockSerial = 0;
    BlocksOverflowed = 0;
    Step.Count = 0;
    Step.Overflow = 0;

    Setup(Context);

    Current = TakeStep();

    if (Current >= 0)
    {
        SwitchToFiber(Fibers[Current]);

        for (int i = 0; i < ThreadCount; ++i)
        {
            if (Threads[i].State != KmSchedDone)
            {
                fprintf(stderr, "[sched] INVARIANT: thread %d not Done at replay end (state=%d)\n",
                    i, (int)Threads[i].State);
                fflush(stderr);
                exit(2);
            }
        }
    }

    if (Teardown)
    {
        Teardown(Context);
    }
}

static int NextSchedule(void)
{
    for (int d = RecordedDepth - 1; d >= 0; --d)
    {
        if (ValueNode[d])
        {
            if (Choice[d] + 1 < Options[d])
            {
                Choice[d]++;
                RecordedDepth = d + 1;
                ReplayedDepth = (ValueOwner[d] >= 0) ? ValueOwner[d] : d;
                return 1;
            }

            continue;
        }

        if (Reduction)
        {
            const unsigned untried = RunnableSet[d] & ~Asleep[d] & ~Explored[d];

            if (untried)
            {
                unsigned long next;
                _BitScanForward(&next, untried);

                Picked[d] = (unsigned char)next;
                StepFresh[d] = 1;
                RecordedDepth = d + 1;
                ReplayedDepth = d;
                return 1;
            }

            continue;
        }

        if (Choice[d] + 1 < Options[d])
        {
            Choice[d]++;
            RecordedDepth = d + 1;
            return 1;
        }
    }

    return 0;
}

KM_SCHED_RESULT KmExploreInterleavings(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context, int MaxSchedules)
{
    KM_SCHED_RESULT result = { 0 };

    EnsureFibers();

    RecordedDepth = 0;
    ReplayedDepth = 0;
    RacesReported = 0;
    FootprintReported = 0;
    ResetOutcomes();

    for (int d = 0; d < KM_SCHED_MAX_DEPTH; ++d)
    {
        Choice[d] = 0;
        Options[d] = 0;
        StateSnapshot[d] = 0;
        ValueNode[d] = 0;
    }

    KmSetLockIdRecycling(1);

    Active = 1;

    do
    {
        RunOnce(Setup, Teardown, Context);

        result.Schedules++;

        if (Depth > result.MaxDepth)
        {
            result.MaxDepth = Depth;
        }

        result.Deadlocks += Deadlocked;
        result.Truncated += Truncated;
        result.Pruned += Pruned;

        if (result.Schedules >= MaxSchedules)
        {
            break;
        }
    } while (NextSchedule());

    Active = 0;

    KmSetLockIdRecycling(0);

    result.Outcomes = OutcomeCount;
    result.OutcomeDigest = OutcomeDigest;

    return result;
}

KM_SCHED_RESULT KmExploreInterleavingsSeeded(
    KM_SCHED_BODY Setup, KM_SCHED_BODY Teardown, void* Context,
    int MaxSchedules, unsigned int Seed)
{
    KM_SCHED_RESULT result = { 0 };

    EnsureFibers();

    // Never zero: xorshift64* degenerates.
    RngState = Seed
        ? (((unsigned __int64)Seed << 32) | 0x2545F4914F6CDD1Dull)
        : 0x9E3779B97F4A7C15ull;

    RandomMode = 1;
    RecordedDepth = 0;
    ReplayedDepth = 0;
    RacesReported = 0;
    FootprintReported = 0;
    ResetOutcomes();

    KmSetLockIdRecycling(1);

    Active = 1;

    for (int i = 0; i < MaxSchedules; ++i)
    {
        RunOnce(Setup, Teardown, Context);

        result.Schedules++;

        if (Depth > result.MaxDepth)
        {
            result.MaxDepth = Depth;
        }

        result.Deadlocks += Deadlocked;
        result.Truncated += Truncated;
        result.Pruned += Pruned;
    }

    Active = 0;
    RandomMode = 0;

    KmSetLockIdRecycling(0);

    result.Outcomes = OutcomeCount;
    result.OutcomeDigest = OutcomeDigest;

    return result;
}

// Intrinsics: NtShim.h redirects the macros here.
void KmSchedSetAtomicYields(int Enabled)
{
    KmAtomicExchange(&AtomicYields, Enabled);
}

void KmSchedAtomicYield(void)
{
    if (0 != KmAtomicGet(&AtomicYields))
    {
        KmSchedYield();
    }
}

long KmSchedInterlockedIncrement(long volatile* Target, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    long result = _InterlockedIncrement(Target);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

long KmSchedInterlockedDecrement(long volatile* Target, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    long result = _InterlockedDecrement(Target);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

long KmSchedInterlockedExchange(long volatile* Target, long Value, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    long result = _InterlockedExchange(Target, Value);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

long KmSchedInterlockedCompareExchange(long volatile* Target, long Exchange, long Comparand, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    long result = _InterlockedCompareExchange(Target, Exchange, Comparand);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

__int64 KmSchedInterlockedIncrement64(__int64 volatile* Target, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    __int64 result = _InterlockedIncrement64(Target);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

__int64 KmSchedInterlockedDecrement64(__int64 volatile* Target, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    __int64 result = _InterlockedDecrement64(Target);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

long KmSchedInterlockedOr(long volatile* Target, long Value, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    long result = _InterlockedOr(Target, Value);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

__int64 KmSchedInterlockedAdd64(__int64 volatile* Target, __int64 Value, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    __int64 result = _InterlockedExchangeAdd64(Target, Value) + Value;
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

__int64 KmSchedInterlockedExchangeAdd64(__int64 volatile* Target, __int64 Value, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    __int64 result = _InterlockedExchangeAdd64(Target, Value);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

void* KmSchedInterlockedCompareExchangePointer(void* volatile* Target, void* Exchange, void* Comparand, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBeginReadModifyWrite(Target, sizeof(*Target), Order, &slot);
    void* result = _InterlockedCompareExchangePointer(Target, Exchange, Comparand);
    WmEndReadModifyWrite(location, slot, Order);

    return result;
}

long KmSchedReadLong(long volatile* Source, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Source, sizeof(*Source), 0, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBegin(Source, sizeof(*Source), &slot);

    return location ? (long)WmRead(location, slot, Order) : *Source;
}

__int64 KmSchedReadLong64(__int64 volatile* Source, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Source, sizeof(*Source), 0, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBegin(Source, sizeof(*Source), &slot);

    return location ? (__int64)WmRead(location, slot, Order) : *Source;
}

void* KmSchedReadPointer(void* volatile* Source, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Source, sizeof(*Source), 0, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBegin(Source, sizeof(*Source), &slot);

    return location ? (void*)WmRead(location, slot, Order) : *Source;
}

void KmSchedWriteLong(long volatile* Target, long Value, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBegin(Target, sizeof(*Target), &slot);
    *Target = Value;

    if (location)
    {
        WmWrite(location, slot, 0, Order);
    }
}

void KmSchedWriteLong64(__int64 volatile* Target, __int64 Value, int Order)
{
    KmSchedAtomicYield();
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    int slot = 0;
    KM_WM_LOCATION* location = WmBegin(Target, sizeof(*Target), &slot);
    *Target = Value;

    if (location)
    {
        WmWrite(location, slot, 0, Order);
    }
}

long KmSchedIndependentRelaxedLoadStore(long volatile* Source, long volatile* Target, long Value)
{
    const ULONG_PTR source = (ULONG_PTR)Source;
    const ULONG_PTR target = (ULONG_PTR)Target;

    if (!Source || !Target ||
        (source <= target ? target - source : source - target) < sizeof(*Source))
    {
        KmReportViolation(KmViolationLifetime, "independent relaxed pair has overlapping locations");
        return 0;
    }

    KmSchedAtomicYield();
    NoteAtomic(Source, sizeof(*Source), 0, _ReturnAddress());
    NoteAtomic(Target, sizeof(*Target), 1, _ReturnAddress());

    if (WeakMemory && Current >= 0 && ChooseValue(2))
    {
        KmSchedWriteLong(Target, Value, KM_ORDER_RELAXED);
        return KmSchedReadLong(Source, KM_ORDER_RELAXED);
    }

    const long value = KmSchedReadLong(Source, KM_ORDER_RELAXED);
    KmSchedWriteLong(Target, Value, KM_ORDER_RELAXED);
    return value;
}

void KmSchedMemoryBarrier(void)
{
    KmSchedAtomicYield();

    if (WeakMemory && Current >= 0)
    {
        int slot = 0;

        RaceStateDirty = 1;
        RaceMyClock(&slot);
        WmFullFence(slot);
    }
}

#define KM_ORDER_MAX_SITES 512

typedef struct _KM_ORDER_SITE
{
    const char* File;
    int Line;
} KM_ORDER_SITE;

static long OrderEnvironmentRead = 0;
static int OrderSitesTracked = 0;
static int OrderSitesPrinted = 0;
static int OrderMutant = -1;
static KM_ORDER_SITE OrderSites[KM_ORDER_MAX_SITES];
static int OrderSiteCount = 0;

static void OrderReadEnvironment(void)
{
    if (0 != KmAtomicGet(&OrderEnvironmentRead))
    {
        return;
    }

    const char* mutant = getenv("KM_ORDER_MUTANT");
    const char* sites = getenv("KM_ORDER_SITES");

    OrderMutant = mutant ? atoi(mutant) : -1;
    OrderSitesPrinted = sites && '1' == sites[0];
    OrderSitesTracked = OrderMutant >= 0 || OrderSitesPrinted;

    KmAtomicExchange(&OrderEnvironmentRead, 1);
}

static int OrderSiteInDriver(const char* File)
{
    return NULL != strstr(File, "\\src\\") || NULL != strstr(File, "/src/");
}

static int OrderSiteIndex(const char* What, const char* File, int Line)
{
    for (int i = 0; i < OrderSiteCount; i++)
    {
        if (Line == OrderSites[i].Line && 0 == strcmp(File, OrderSites[i].File))
        {
            return i;
        }
    }

    if (KM_ORDER_MAX_SITES == OrderSiteCount)
    {
        fprintf(stderr, "\n[ordering] more than %d sites\n", KM_ORDER_MAX_SITES);
        fflush(stderr);
        abort();
    }

    OrderSites[OrderSiteCount].File = File;
    OrderSites[OrderSiteCount].Line = Line;

    if (OrderSitesPrinted)
    {
        printf("[ ordering ] site %d: %s:%d %s\n", OrderSiteCount, File, Line, What);
        fflush(stdout);
    }

    return OrderSiteCount++;
}

static const char* OrderName(int Order)
{
    switch (Order)
    {
        case KM_ORDER_ACQUIRE:
        {
            return "acquire";
        }
        case KM_ORDER_RELEASE:
        {
            return "release";
        }
        case KM_ORDER_ACQ_REL:
        {
            return "acq_rel";
        }
        default:
        {
            return "seq_cst";
        }
    }
}

int KmSchedOrderAt(int Order, const char* File, int Line)
{
    OrderReadEnvironment();

    if (!OrderSitesTracked || KM_ORDER_RELAXED == Order || !OrderSiteInDriver(File))
    {
        return Order;
    }

    return (OrderMutant == OrderSiteIndex(OrderName(Order), File, Line)) ? KM_ORDER_RELAXED : Order;
}

int KmSchedFenceAt(const char* File, int Line)
{
    OrderReadEnvironment();

    if (!OrderSitesTracked || !OrderSiteInDriver(File))
    {
        return 1;
    }

    return OrderMutant != OrderSiteIndex("fence", File, Line);
}
