#include "Driver.h"

//
//  This file implements the volume read dispatch path: cached reads
//  (via Cc) and non-cached/paging reads (direct async HTTP fetch), plus
//  their completions and the end-of-file trim shared by both paths.
//

//
//  READ_AHEAD_GRANULARITY (Driver.h) is where Cc's read-ahead granularity
//  starts for a cached file; ReadAdaptGranularity below moves it per handle
//  from what the reader turns out to be doing. Left unset entirely, Cc's
//  own default is PAGE_SIZE -- a constant, not a policy -- which
//  under-fetches badly against a backend where every miss is an HTTP round
//  trip. See Driver.h for why the starting value is what it is.
//

//
// Finds the tracker whose last read ended exactly at Offset -- this
// reader's own trail -- or claims the coldest tracker for a new or seeked
// stream. One unconditional pass over the FCB's single-cache-line tracker
// array: the match test and the coldest scan share the loop, with no early
// exit to mispredict.
//
static ULONG ReadClaimStream(const FCB* Fcb, ULONG64 Offset)
{
    ULONG match = READ_STREAM_TRACKER_COUNT;
    ULONG coldest = 0;

    for (ULONG i = 0; i < READ_STREAM_TRACKER_COUNT; ++i)
    {
        match = (Offset == Fcb->Streams[i].End) ? i : match;
        coldest = (Fcb->Streams[i].Streak < Fcb->Streams[coldest].Streak) ? i : coldest;
    }

    return (READ_STREAM_TRACKER_COUNT != match) ? match : coldest;
}

//
// Advances this reader's tracker past the read being dispatched, and says
// whether the read continued a tracked stream.
//
// PASSIVE_LEVEL only (the FCB is paged), and deliberately unlocked --
// concurrent readers of one file can lose an update here, which costs
// detection accuracy and nothing else.
//
static BOOLEAN ReadTrackStream(FCB* Fcb, ULONG64 Offset, ULONG Length)
{
    const ULONG index = ReadClaimStream(Fcb, Offset);
    READ_STREAM_TRACKER* stream = &Fcb->Streams[index];
    const BOOLEAN sequential = (Offset == stream->End);

    stream->Streak = sequential ? stream->Streak + 1 : 1;
    stream->End = Offset + Length;

    Fcb->ReadLastStreamIndex = index;

    return sequential;
}

//
// How long a run the stream this file is CURRENTLY on has managed.
//
// This used to be the maximum across all trackers, which is a different
// question and the wrong one. ReadClaimStream replaces the coldest tracker,
// so a long streak left behind by a finished sequential phase is the last
// thing ever evicted, and a reader that had turned bursty went on measuring
// as sequential for the rest of the file -- which kept the growth arm true
// and, because it is tested first, stopped the shrink rule from ever being
// evaluated.
//
// Asking about the current stream reacts on the first read of a new
// pattern, and a demuxer's bursts of four never approach the sixteen that
// growth requires.
//
static ULONG64 ReadCurrentStreak(const FCB* Fcb)
{
    return Fcb->Streams[Fcb->ReadLastStreamIndex].Streak;
}

//
// Read-ahead runs ahead of consumption by construction, so a window's
// fetched total always includes some bytes whose reads have not happened
// yet. That lead is bounded by a small multiple of the granule, and the
// two versions of this policy that got it wrong are worth recording,
// because they failed in opposite directions.
//
// The first compared fetched against consumed with no allowance at all,
// over a fixed 256 KB window. At a 512 KB granule the lead is twice the
// window, so on a sequential read -- true ratio 1.0 -- the measurement was
// pure noise and the policy flapped 170 times, shrinking and growing in
// equal numbers on a pattern that never changed.
//
// The second scaled the window to eight granules to drown the lead. At 512
// KB that is a 4 MB window, which is larger than the entire demux run
// consumes, so the policy never completed a window and never fired at all.
//
// The lead only distorts the comparison when the ratio is near one. At 27x
// amplification a 1 MB lead against 99 MB fetched changes nothing; at 1.0x
// it is the whole signal. So the window stays small enough to act within a
// realistic run, and the lead is subtracted explicitly instead.
//
// The lead is one granule, not two, and the difference is a defect it was
// hiding. At two the allowance equals a whole window -- the window floor
// is two granules of consumed bytes -- so shrinking needed 3x
// amplification before it could conclude anything. A reader that inherits
// a grown granule and starts seeking measured 2.80x and cast ZERO shrink
// votes across 90 completed windows, wasting about 170 MB while the policy
// watched. The counters that showed this are ReadAdapt* in Statistics.h.
//
// At one granule the trigger is 2.5x, and a sequential reader is still
// clear of it by a whole granule: its fetched is at most consumed plus the
// two granules read-ahead can be running ahead by, which is four granules
// at the window floor, against a threshold of five.
//
#define READ_AHEAD_ADAPT_WINDOW_GRANULES 2
#define READ_AHEAD_ADAPT_WINDOW_FLOOR    (256ull * 1024ull)
#define READ_AHEAD_ADAPT_LEAD_GRANULES   1

//
// Consecutive windows that must agree before the granule moves. One
// window's ratio is not evidence -- see the flapping above -- and two
// costs at most one extra window of the wrong granularity.
//
#define READ_AHEAD_ADAPT_AGREEMENT 2

//
// Amplification above which read-ahead is judged to be wasted. Measured: a
// dense sequential reader runs at about 1.0 whatever the granularity, while
// the demux pattern measures 27.5x at 512 KB, 10.7x at 64 KB and 1.4x at
// PAGE_SIZE.
//
// There was a second threshold below which read-ahead was judged to be
// earning its keep, and growth was gated on it. It is gone: the only reader
// that grows now is a greedy sequential one, whose amplification is 1.0 by
// construction, so the comparison could only ever detect read-ahead's own
// lead overshooting the window and stall the growth it was gating.
//
#define READ_AHEAD_ADAPT_WASTE_RATIO  2

//
// Adjacent reads a single stream must string together before the policy
// will grow the granule. Amplification alone cannot justify growth: once
// the granule is small BOTH a sequential reader and a demuxer measure
// close to 1.0, so growing on that signal alone would push the demuxer
// straight back to 27x. The burst length is what tells them apart, and the
// captured trace bursts about four reads before jumping.
//
#define READ_AHEAD_ADAPT_GROW_STREAK  16

//
// Percent of a window a consumer must spend NOT asking before it is taken
// to have a deadline. Below this it is treated as greedy, and greedy is the
// case growth is safe for: a file copy has no frame to miss and wants every
// byte per second it can get.
//
// The measured separation is not close. Every workload that reads flat out
// lands between 0.02% and 2.07% idle; every paced one between 92.06% and
// 99.91%, the low end of that being eight players already missing 6.57% of
// their deadlines at the link ceiling. Anything from 10 to 90 classifies
// all of them correctly, so this sits low in the empty band rather than in
// the middle: misreading a player as greedy costs a visible stutter, and
// misreading a copy as a player costs throughput nobody is waiting on.
//
#define READ_AHEAD_ADAPT_GREEDY_IDLE_PERCENT 25

//
// Largest fetch received into a buffer of the client's while the disk cache
// is live (ReadIssueFetch). A larger one, which only a non-cached read asks
// for, goes straight into the IRP's pages and is not offered to the cache,
// rather than make the client find that much nonpaged pool at once.
//
#define READ_BUFFERED_FETCH_MAX (4ul * 1024ul * 1024ul)

//
// Fetches in flight below which a greedy consumer is taken to be alone on
// the transport, and above which slack is not consulted at all.
//
// Slack exists to catch the lone reader that is a file copy. On a busy
// transport it misleads: a stream starving at the link ceiling stops
// idling, so it reads as greedy exactly when it is a player that can least
// afford a larger granule. Measured, that is not hypothetical -- with slack
// ungated the paced eight-stream case grew 13.2 times a run against 5.8
// with it off.
//
// Sized from the measured depths: a single stream puts about 4 fetches in
// flight and averages 2.7, while sixteen concurrent streams put 21-28. Six
// separates those with room on both sides.
//
#define READ_AHEAD_ADAPT_QUIET_DEPTH 6

//
// Transport load is not a reason to grow. There used to be a rule that said
// it was, and it was wrong. The policy grew whenever the transport was busy,
// on the argument that a saturated link makes a small granule's extra waits
// visible while a large one makes fewer reads wait at all -- measured as
// 28.9% of reads over a frame at 128 KB against 13.7% at 512 KB, eight
// streams.
//
// Those numbers came from readers going flat out, which have no deadline
// and sit permanently at the read-ahead frontier. Pinning the granule and
// measuring against consumers that read to a schedule reverses it, over two
// sweeps of two rounds each:
//
//                            pin 128 KB      pin 512 KB
//   play 3072                0.00% missed    0.04%
//   demux paced 3072         0.39%           4.76%
//   streams x8 paced 1536    0.33%           1.73%
//
// The large granule is twelve times worse on the demux pattern and five
// times worse on eight paced streams at half the link. The load rule was
// answering a question no consumer with a deadline was asking, so it is
// gone: growth now happens only for a reader with no deadline at all, on a
// quiet transport, which is the case it was ever right for.
//
// One row is deliberately absent. Eight paced streams demanding the whole
// link miss between 0.5% and 33% of their deadlines in EVERY arm, pinned or
// adaptive, small granule or large -- a workload sitting at 100% of a link
// is unstable however it is fetched, and no granularity policy controls it.
// An earlier reading of two runs per arm made it look like the large
// granule was eight times worse there; a second sweep put the same arm at
// 2.56% and it does not replicate. Nothing here is tuned for that case.
//

//
// Whether this window's consumer never stopped asking.
//
// A player reading a frame every 41.67 ms spends nearly all of that
// interval idle, because a read served from cache costs microseconds. A
// file copy issues its next read the instant the last returns. That is the
// only signal measured here which separates them: they match on
// sequentiality, on amplification, and on transport load.
//
// A window with no idle sample at all is not greedy by default -- it is
// unmeasured, and the first read after an open always is.
//
static BOOLEAN ReadIsGreedy(const FCB* Fcb)
{
    const ULONG64 total = Fcb->ReadIdleTicks + Fcb->ReadBusyTicks;

    if (0 == total || 0 == Fcb->ReadIdleTicks)
    {
        return FALSE;
    }

    return (Fcb->ReadIdleTicks * 100) < (total * READ_AHEAD_ADAPT_GREEDY_IDLE_PERCENT);
}

//
// Read-ahead takes turns on the link, file by file, by bytes.
//
// Every fetch shares one link, and TCP splits it per connection, so a file
// gets bandwidth in proportion to the bytes it has in flight. A file copy
// keeps one or two large read-ahead fetches open at all times; a player
// keeps a smaller one open, and its throughput is that fetch's size over
// its latency. Beside three copies on the reference link a 6 MB/s player
// got 3.2-4.3 MiB/s and missed about 29% of its 40 ms deadlines: each of
// its fetches waited 116-151 ms for a first byte, queued behind the copies'
// bytes at the bottleneck.
//
// Telling the player from the copies does not work. The one signal that
// separates them, whether the consumer ever idles (ReadIsGreedy), is lost
// exactly when it matters: a player that falls behind reads back to back
// to catch up, and from here it is then a copy. Holding greedy read-ahead
// behind everyone else's fetches was built and measured that way: it
// halved the four-stream tail, and the player beside copies still missed
// 29-30%, because by then it was being held too.
//
// So nothing is classified. While the bytes in flight are under
// ReadFairBudget every fetch is issued at once, which is every fetch a
// lone reader or a quiet link ever makes. Past it, read-ahead from a file
// that already has a fetch in flight is held, and
// each completion releases held reads in start-time fair order (SFQ): a
// fetch's start tag is the later of the link's virtual time and the finish
// tag of its file's previous fetch, and its finish tag adds its length. A
// file that has fetched less recently than the others starts at the
// current virtual time and goes to the front; a file with fetches queued
// is charged for every byte of them. Every backlogged file therefore gets
// the same bytes, however large its fetches are, and a reader that asks
// for less than an equal share gets all of it.
//
// A file with nothing in flight is never held. Cc keeps a player to one
// read-ahead at a time, so fair order alone still made it wait for a
// completion before every fetch: at a 2 MB budget its fetches waited 3-6 ms
// for a first byte instead of 97, and it still missed 31% of its deadlines,
// because each 409 KB fetch first waited for a slot. A file's first fetch
// costs the others at most one fetch's worth of queue, and it is the one a
// reader that asks for less than its share is always waiting on.
//
// A fetch an application is blocked on, a demand fault or an uncached
// read, is never held for the budget. It is charged to its file and
// counted in flight, so a file that faults does not also get extra
// read-ahead.
//
// A file with a fetch in flight sends no more, demand included, once
// ReadFairFetches are, and what waits for that goes out in
// the same fair order. One with none in flight still goes at once. Without
// that, eight overlapped reads of one file held every slot, and the player
// beside them on a 250 Mbit link missed every deadline.
// Nothing else bounds demand: after a few buffered reads of a 40 MB file,
// the guest's mapped read of it faulted a page at a time and issued
// 10,100 4 KB fetches at once. Their connects overran the server's accept
// queue, up to 3,267 at a time, then timed out and failed the reads, and
// PrefetchVirtualMemory with them.
//
// Held, not waited for: Cc issues read-ahead from its own worker threads,
// which every file on the system shares, and blocking one there would
// stall the player's read-ahead behind the copy's. A held IRP is already
// marked pending and costs nothing until it is released. The fetch
// completion that makes room for it sends it (ReadFairIssueHeld).
//
// Nothing is held for the budget unless its own file has something in
// flight, so a completion on that file is always coming to release it,
// and nothing waits for the fetch limit unless something is in flight.
// The budget alone cannot be what releases it: demand is never held for
// it, and other files faulting can keep the link past the budget for as
// long as they run. Beside two copies on the reference link that stranded
// a player's read-ahead for 25 s, and its next read with it, on fetches
// that never took more than 417 ms. So when a file's last fetch settles,
// its earliest held read goes out whatever the budget, which is the rule
// admission already keeps. Admission and release both decide under the lock:
// holding after the last fetch has already settled would strand the IRP.
// The bytes counted are the IRP's own Parameters.Read.Length, not the
// trimmed length, so admission and settlement always agree.
//
static struct
{
    KSPIN_LOCK Lock;
    ULONG64 InFlightBytes;      // Bytes of admitted fetches not yet settled
    ULONG64 VirtualTime;        // Start tag of the latest fetch admitted
    ULONG InFlightFetches;      // Admitted fetches not yet settled
    LIST_ENTRY Held;            // Held read-ahead IRPs, in arrival order
    LIST_ENTRY Waiting;         // Files with demand held for the fetch limit (NON_PAGED_NODE.ReadWaiting)
} ReadFair;

VOID BlorgReadInit(VOID)
{
    KeInitializeSpinLock(&ReadFair.Lock);
    ReadFair.InFlightBytes = 0;
    ReadFair.VirtualTime = 0;
    ReadFair.InFlightFetches = 0;
    InitializeListHead(&ReadFair.Held);
    InitializeListHead(&ReadFair.Waiting);
}

ULONG BlorgReadFetchesInFlight(VOID)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    const ULONG fetches = ReadFair.InFlightFetches;

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    return fetches;
}

static IO_WORKITEM_ROUTINE ReadFairWorker;
static IO_WORKITEM_ROUTINE ReadRefetchWorker;
static VOID ReadFairSend(PIRP Irp, ULONG Length);

//
// The nonpaged node of the file a read is for. A file object's
// SectionObjectPointer is the address of its node's SectionObjectPointers
// (Create.c), so this needs nothing from the paged FCB and is safe at
// DISPATCH_LEVEL; the IRP holds the file object, and the file object the
// node, for as long as the read is outstanding.
//
static PNON_PAGED_NODE ReadFairNode(PIRP Irp)
{
    return CONTAINING_RECORD(IoGetCurrentIrpStackLocation(Irp)->FileObject->SectionObjectPointer,
        NON_PAGED_NODE, SectionObjectPointers);
}

//
// Whether a fetch must wait (ReadFairAdmit). Under the lock.
//
static BOOLEAN ReadFairMustHold(PNON_PAGED_NODE Node, BOOLEAN MayHold)
{
    if (ReadFair.InFlightFetches >= READ_FAIR_MAX_FETCHES)
    {
        return TRUE;
    }

    const ULONG64 budget = global.ReadFairBudget;
    const BOOLEAN overBudget = MayHold && (0 != budget) && (ReadFair.InFlightBytes >= budget);

    return (0 != Node->ReadFetchesInFlight) && (overBudget || ReadFair.InFlightFetches >= global.ReadFairFetches);
}

//
// Counts a fetch in flight for its file. Under the lock.
//
static VOID ReadFairCharge(PIRP Irp, PNON_PAGED_NODE Node)
{
    BlorgSetIrpContextFlag(Irp, IRP_CONTEXT_FLAG_FETCH_ADMITTED);

    ReadFair.InFlightBytes += IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length;
    ReadFair.InFlightFetches++;
    Node->ReadFetchesInFlight++;
}

//
// Charges a fetch to its file and admits it to the link, or holds it
// (ReadFairMustHold). MayHold is whether the budget can hold it. Returns
// STATUS_SUCCESS when admitted and STATUS_PENDING when held.
//
// A held IRP carries a work item for when its release cannot send it
// (ReadFairIssueHeld), allocated outside the spin lock so that no admission
// waits there on the pool. A read the lock finds must
// be held drops it, allocates one and decides again: only the lock's
// answer counts, so nothing is admitted past the limit for want of a work
// item. One that cannot be allocated fails the read with
// STATUS_INSUFFICIENT_RESOURCES. The work item lives in DriverContext[2]
// until the read is released -- the slot ReadIssueFetch stamps with the
// issue time, which a held IRP has not reached. Its start tag waits in
// DriverContext[1], which a read otherwise leaves unused, and Valid, how
// much of it lies before end of file, in IoStatus.Information.
//
// PASSIVE_LEVEL: BlorgVolumeRead's inline path.
//
static NTSTATUS ReadFairAdmit(PIRP Irp, ULONG Valid, BOOLEAN MayHold)
{
    NT_ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    PNON_PAGED_NODE node = ReadFairNode(Irp);
    const ULONG length = IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length;

    PIO_WORKITEM workItem = NULL;

    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    BOOLEAN hold = ReadFairMustHold(node, MayHold);

    if (hold)
    {
        KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

        workItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

        if (!workItem)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

        hold = ReadFairMustHold(node, MayHold);
    }

    const ULONG64 start = (node->ReadFinishTag > ReadFair.VirtualTime) ? node->ReadFinishTag : ReadFair.VirtualTime;
    node->ReadFinishTag = start + length;

    if (hold)
    {
        Irp->Tail.Overlay.DriverContext[1] = C_CAST(PVOID, C_CAST(ULONG_PTR, start));
        Irp->Tail.Overlay.DriverContext[2] = workItem;
        Irp->IoStatus.Information = Valid;

        if (!MayHold && IsListEmpty(&node->ReadWaiting))
        {
            InsertTailList(&ReadFair.Waiting, &node->ReadWaitingLink);
        }

        InsertTailList(MayHold ? &ReadFair.Held : &node->ReadWaiting, &Irp->Tail.Overlay.ListEntry);
    }
    else
    {
        ReadFair.VirtualTime = start;
        ReadFairCharge(Irp, node);
    }

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    if (hold)
    {
        if (MayHold)
        {
            BLORGFS_STAT_INC(ReadsHeld);
        }

        return STATUS_PENDING;
    }

    if (workItem)
    {
        IoFreeWorkItem(workItem);
    }

    return STATUS_SUCCESS;
}

//
// Admits every held read that need wait no longer (ReadFairMustHold), lowest
// start tag first. Only the first of a file's demand is looked at: it has the
// lowest tag of them, and a mapped file can have thousands waiting. Every
// file's first is, or a file with nothing in flight would wait out another's
// faults. Called under the lock; what it admits is moved to Released, for
// ReadFairIssueHeld once the lock is dropped.
//
static VOID ReadFairAdmitHeld(PLIST_ENTRY Released)
{
    for (;;)
    {
        PIRP next = NULL;
        PNON_PAGED_NODE nextWaiting = NULL;
        ULONG64 nextStart = MAXULONG64;

        for (PLIST_ENTRY entry = ReadFair.Waiting.Flink; entry != &ReadFair.Waiting; entry = entry->Flink)
        {
            PNON_PAGED_NODE node = CONTAINING_RECORD(entry, NON_PAGED_NODE, ReadWaitingLink);
            PIRP waiting = CONTAINING_RECORD(node->ReadWaiting.Flink, IRP, Tail.Overlay.ListEntry);
            const ULONG64 start = C_CAST(ULONG64, C_CAST(ULONG_PTR, waiting->Tail.Overlay.DriverContext[1]));

            if (start < nextStart && !ReadFairMustHold(node, FALSE))
            {
                next = waiting;
                nextWaiting = node;
                nextStart = start;
            }
        }

        for (PLIST_ENTRY entry = ReadFair.Held.Flink; entry != &ReadFair.Held; entry = entry->Flink)
        {
            PIRP held = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
            const ULONG64 start = C_CAST(ULONG64, C_CAST(ULONG_PTR, held->Tail.Overlay.DriverContext[1]));

            if (start < nextStart && !ReadFairMustHold(ReadFairNode(held), TRUE))
            {
                next = held;
                nextWaiting = NULL;
                nextStart = start;
            }
        }

        if (!next)
        {
            break;
        }

        RemoveEntryList(&next->Tail.Overlay.ListEntry);

        if (nextWaiting && IsListEmpty(&nextWaiting->ReadWaiting))
        {
            RemoveEntryList(&nextWaiting->ReadWaitingLink);
        }

        if (nextStart > ReadFair.VirtualTime)
        {
            ReadFair.VirtualTime = nextStart;
        }
        ReadFairCharge(next, ReadFairNode(next));

        InsertTailList(Released, &next->Tail.Overlay.ListEntry);
    }
}

//
// Sends the reads ReadFairAdmitHeld admitted, from the completion that made
// room for them, so the link is given its next fetch without waiting for a
// thread to be scheduled.
//
// Two go through a work item instead (ReadFairWorker). One is any read while
// the disk cache is live, since it may hold some of the read by now and is
// asked at PASSIVE_LEVEL. The other is one the stack has no room for: a send
// that fails at once settles its own admission and comes back here, once for
// every read held.
//
// <= DISPATCH_LEVEL.
//
#define READ_FAIR_SEND_STACK (PAGE_SIZE * 3)

static VOID ReadFairIssueHeld(PLIST_ENTRY Released)
{
    while (!IsListEmpty(Released))
    {
        PIRP held = CONTAINING_RECORD(RemoveHeadList(Released), IRP, Tail.Overlay.ListEntry);
        PIO_WORKITEM workItem = C_CAST(PIO_WORKITEM, held->Tail.Overlay.DriverContext[2]);

        if (BlorgDiskCacheLive() || IoGetRemainingStackSize() < READ_FAIR_SEND_STACK)
        {
            IoQueueWorkItem(workItem, ReadFairWorker, DelayedWorkQueue, held);
            continue;
        }

        const ULONG valid = C_CAST(ULONG, held->IoStatus.Information);

        IoFreeWorkItem(workItem);
        held->IoStatus.Information = 0;
        ReadFairSend(held, valid);
    }
}

//
// Returns Fetches fetches of Bytes bytes in all to the link and admits held
// reads into the room they leave (ReadFairAdmitHeld). Node is the file whose
// in-flight count they held, or NULL for fetches reserved beside an
// admission (ReadFairReserve).
// <= DISPATCH_LEVEL.
//
static VOID ReadFairRelease(PNON_PAGED_NODE Node, ULONG Fetches, ULONG Bytes)
{
    LIST_ENTRY released;
    InitializeListHead(&released);

    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    ReadFair.InFlightBytes -= Bytes;
    ReadFair.InFlightFetches -= Fetches;

    if (Node)
    {
        Node->ReadFetchesInFlight -= Fetches;
    }

    ReadFairAdmitHeld(&released);

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    ReadFairIssueHeld(&released);
}

//
// Settles an admitted fetch, whether it completed or failed to issue. A
// read that was never admitted carries no flag and settles nothing.
//
// <= DISPATCH_LEVEL: called from ReadComplete on the WSK completion chain.
//
static VOID ReadFairSettle(PIRP Irp)
{
    if (BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_FETCH_ADMITTED))
    {
        BlorgClearIrpContextFlag(Irp, IRP_CONTEXT_FLAG_FETCH_ADMITTED);
        ReadFairRelease(ReadFairNode(Irp), 1, IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length);
    }
}

//
// Reserves up to Fetches more fetches beside an admitted read's own, as
// far as ReadFairFetches leaves room, and returns how many. A read
// the disk cache serves in part fetches each run it lacks with a request
// of its own (ReadFromDiskCache), and every request counts against the
// limit. The read's bytes were already charged with its admission, so the
// budget plays no part. Whatever is reserved goes back through
// ReadFairGiveBack. <= DISPATCH_LEVEL.
//
static ULONG ReadFairReserve(ULONG Fetches)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&ReadFair.Lock, &oldIrql);

    const ULONG room = (ReadFair.InFlightFetches < global.ReadFairFetches) ? global.ReadFairFetches - ReadFair.InFlightFetches : 0;
    const ULONG reserved = min(Fetches, room);

    ReadFair.InFlightFetches += reserved;

    KeReleaseSpinLock(&ReadFair.Lock, oldIrql);

    return reserved;
}

static VOID ReadFairGiveBack(ULONG Fetches)
{
    if (0 != Fetches)
    {
        ReadFairRelease(NULL, Fetches, 0);
    }
}

//
// Keeps the handle's cache map from being torn down until ReadReleaseCacheMap:
// cleanup waits for every read holding it (CleanupVolume). FALSE means the
// handle has been cleaned up, or is being, and has no map to use or make.
//
static BOOLEAN ReadAcquireCacheMap(PFILE_OBJECT FileObject)
{
    return ExAcquireRundownProtection(&C_CAST(PCCB, FileObject->FsContext2)->CacheMapRundown);
}

static VOID ReadReleaseCacheMap(PFILE_OBJECT FileObject)
{
    ExReleaseRundownProtection(&C_CAST(PCCB, FileObject->FsContext2)->CacheMapRundown);
}

//
// Tells Cc this handle's read-ahead granule, and returns whether it did. The
// granule is in the handle's private cache map, which Cc writes without
// looking for one, and a handle can be cleaned up while a read of it is still
// finishing.
//
static BOOLEAN ReadSetGranularity(PFILE_OBJECT FileObject, ULONG Granularity)
{
    if (!ReadAcquireCacheMap(FileObject))
    {
        return FALSE;
    }

    const BOOLEAN mapped = (NULL != FileObject->PrivateCacheMap);

    if (mapped)
    {
        CcSetReadAheadGranularity(FileObject, Granularity);
        C_CAST(PCCB, FileObject->FsContext2)->ReadAheadGranularity = Granularity;
    }

    ReadReleaseCacheMap(FileObject);

    return mapped;
}

//
// Re-tunes Cc's read-ahead granularity for this file from what the reader
// has actually been doing.
//
// The two ends of the range were both measured and both regress at the
// other's workload: 512 KB gives sequential reads 27.1 MB/s against 16.1
// at PAGE_SIZE, and costs the demux pattern 27.5x amplification, 46 reads
// over a frame interval per 900, and half its throughput. No constant
// serves both, which is what makes this adaptive rather than a better
// default.
//
// It starts at whatever was configured and only moves on evidence, so a
// workload that never trips a threshold behaves exactly as it does today.
// A configured granularity of zero means the caller asked for Cc's own
// default and no call at all, which adapting would quietly override, so
// nothing here runs in that case.
//
// The window's vote is +1 that the granule is too large, -1 that it could
// be larger, 0 that this window says neither; an undecided window clears
// the tally rather than leaving half a pair behind.
//
// WASTE IS TESTED FIRST, and the ordering is load-bearing. The other way
// round, a bursty reader inheriting a grown granule kept the grow arm true
// and waste was never evaluated: 56 grow votes and no shrink vote across 89
// windows, at 2.82x amplification. It does not hold growth back, since the
// bar is at two and a half times and a sequential reader measures 1.04x.
//
// GROWTH -- one reader qualifies, and three things must hold together.
//
// Sequential alone is not enough: a lone reader walking a file forwards
// has a long streak and an amplification of 1.0, and growing for a lone
// PLAYER costs it deadlines. Greedy is what distinguishes the file copy,
// which wants the large granule and has no frame to miss, and it is
// consulted only on a quiet transport (READ_AHEAD_ADAPT_QUIET_DEPTH),
// because a stream starving at the link ceiling stops idling and would
// read as greedy exactly when a larger granule would hurt it most.
//
// Nothing below the waste bar gates growth. A reader that consumes
// everything it is given has an amplification of 1.0 by construction, so a
// finer comparison could only detect read-ahead's own lead running past the
// window, which it does irregularly. When it was made, each such window
// reset the agreement and growth stalled wherever it had reached: the same
// workload grew four times in one run and twice in another, 28.58 MB/s
// against 25.05.
//
// Growth also stops once Cc declines to honour the granule, which is what
// makes the ceiling portable rather than fitted to one link. Cc caps its
// read-ahead somewhere of its own choosing, around 1.1 MB here, and past
// that a larger granule changes nothing it will act on: the same file was
// fetched in 418, 413, 421 and 412 requests at ceilings of 2, 4, 8 and
// 16 MB. Comparing the window's largest paging read against the granule
// asked for is two byte counts, which is why it works where measuring
// throughput did not -- a rate-based ceiling was built twice and reverted
// both times (AGENTS.md), because the marginal gain per doubling is about 11%
// and the link moves by tens of percent.
//
// SHRINKING is what guards every other pattern, and it consults
// amplification alone. Wasted bytes are wasted whether or not anyone has a
// deadline, so nothing about the consumer enters into it.
//
// The window is the file's and the granule is the handle's: the window
// that closes on a handle's read is judged against, and moves, the granule
// Cc was told on that handle's file object (see the FCB's read-ahead
// window in Structs.h), so no handle's vote moves another's granule.
//
// The configured value is where a handle starts, not the range it may move
// in: growth is allowed above it up to ReadAheadMaxGranularity, and a
// configuration that raised the start above that maximum keeps its own
// value as the ceiling rather than being quietly clamped down.
//
// PASSIVE_LEVEL, with kernel APCs disabled. CcSetReadAheadGranularity is
// re-callable on a live file object; that is not documented and was measured
// before this was built ("Evidence trail" in AGENTS.md).
//
static VOID ReadAdaptGranularity(FCB* Fcb, PFILE_OBJECT FileObject)
{
    PCCB ccb = FileObject->FsContext2;

    if (0 == global.ReadAheadGranularity || 0 == ccb->ReadAheadGranularity ||
        !global.ReadAheadAdapt)
    {
        return;
    }

    const ULONG current = ccb->ReadAheadGranularity;

    ULONG64 window = C_CAST(ULONG64, current) * READ_AHEAD_ADAPT_WINDOW_GRANULES;

    if (window < READ_AHEAD_ADAPT_WINDOW_FLOOR)
    {
        window = READ_AHEAD_ADAPT_WINDOW_FLOOR;
    }

    if (Fcb->ReadAheadConsumedBytes < window)
    {
        return;
    }

    const ULONG64 consumed = Fcb->ReadAheadConsumedBytes;
    const ULONG64 fetched = Fcb->ReadAheadFetchedBytes;
    const ULONG honoured = Fcb->ReadMaxPagingBytes;

    const BOOLEAN greedy = global.ReadAheadSlackGrowth &&
                           BlorgReadFetchesInFlight() < READ_AHEAD_ADAPT_QUIET_DEPTH &&
                           ReadIsGreedy(Fcb);

    Fcb->ReadAheadConsumedBytes = 0;
    Fcb->ReadAheadFetchedBytes = 0;
    Fcb->ReadMaxPagingBytes = 0;
    Fcb->ReadIdleTicks = 0;
    Fcb->ReadBusyTicks = 0;

    BLORGFS_STAT_INC(ReadAdaptWindows);
    BLORGFS_STAT_ADD(ReadAdaptWindowConsumed, consumed);
    BLORGFS_STAT_ADD(ReadAdaptWindowFetched, fetched);

    const ULONG64 lead = C_CAST(ULONG64, current) * READ_AHEAD_ADAPT_LEAD_GRANULES;

    LONG vote = 0;

    if (fetched > (consumed * READ_AHEAD_ADAPT_WASTE_RATIO) + lead)
    {
        vote = 1;
    }
    else if (greedy && honoured >= current &&
        ReadCurrentStreak(Fcb) >= READ_AHEAD_ADAPT_GROW_STREAK)
    {
        vote = -1;
    }

    if (vote > 0)
    {
        BLORGFS_STAT_INC(ReadAdaptVotesShrink);
    }
    else if (vote < 0)
    {
        BLORGFS_STAT_INC(ReadAdaptVotesGrow);
    }

    if (0 == vote)
    {
        ccb->ReadAheadAgreement = 0;
        return;
    }

    ccb->ReadAheadAgreement = (ccb->ReadAheadAgreement * vote > 0)
        ? (ccb->ReadAheadAgreement + vote)
        : vote;

    if (ccb->ReadAheadAgreement > -READ_AHEAD_ADAPT_AGREEMENT &&
        ccb->ReadAheadAgreement < READ_AHEAD_ADAPT_AGREEMENT)
    {
        return;
    }

    ccb->ReadAheadAgreement = 0;

    const ULONG ceiling = (global.ReadAheadGranularity > global.ReadAheadMaxGranularity)
        ? global.ReadAheadGranularity
        : global.ReadAheadMaxGranularity;

    const ULONG next = (vote > 0)
        ? ((current > PAGE_SIZE) ? (current / 2) : PAGE_SIZE)
        : ((current < ceiling) ? (current * 2) : ceiling);

    if (next == current || !ReadSetGranularity(FileObject, next))
    {
        return;
    }

    if (next < current)
    {
        BLORGFS_STAT_INC(ReadAheadShrinks);
    }
    else
    {
        BLORGFS_STAT_INC(ReadAheadGrows);
    }
}

//
// Files the application-visible latency of one non-paging read, and the
// gap since the previous one on the same file.
//
// A zero stamp means a paging read, or an IRP completed by a path that
// never took one; either way nobody was waiting on it and there is nothing
// to record.
//
// The gap is measured to this read's arrival rather than its completion,
// so it is the time the consumer spent not asking rather than the time it
// spent waiting. Those differ by exactly the service time, and it is the
// first that says whether there is a deadline behind the reads.
//
// The FCB is optional because the latency half predates it and holds for
// any non-paging read; without one the idle half is simply not recorded.
//
static VOID ReadRecordUserLatency(FCB* Fcb, LONG64 ArrivedQpc)
{
    if (0 == ArrivedQpc)
    {
        return;
    }

    PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

    if (!statsBlock)
    {
        return;
    }

    const LONG64 completedQpc = BlorgStatisticsNow();

    statsBlock->UserReadSamples++;

    BlorgStatisticsRecordLatency(
        &statsBlock->UserReadLatencySumUs,
        &statsBlock->UserReadLatencyMaxUs,
        statsBlock->UserReadLatencyBuckets,
        completedQpc - ArrivedQpc);

    if (Fcb)
    {
        const LONG64 lastEnd = Fcb->ReadIdleLastEndQpc;

        if (0 != lastEnd && ArrivedQpc > lastEnd)
        {
            statsBlock->ReadIdleSamples++;

            BlorgStatisticsRecordLatency(
                &statsBlock->ReadIdleSumUs,
                &statsBlock->ReadIdleMaxUs,
                statsBlock->ReadIdleBuckets,
                ArrivedQpc - lastEnd);

            Fcb->ReadIdleTicks += C_CAST(ULONG64, ArrivedQpc - lastEnd);
        }

        Fcb->ReadBusyTicks += C_CAST(ULONG64, completedQpc - ArrivedQpc);
        Fcb->ReadIdleLastEndQpc = completedQpc;
    }
}

//
// The FCB a read's file object names, or NULL when it names anything else,
// for the idle half of ReadRecordUserLatency.
//
static PFCB ReadFileFcb(const FILE_OBJECT* FileObject)
{
    PFCB fcb = FileObject ? FileObject->FsContext : NULL;

    return (fcb && BLORGFS_FCB_SIGNATURE == GET_NODE_TYPE(fcb)) ? fcb : NULL;
}

//
// The fast-I/O read path, timed.
//
// FsRtlCopyRead does the whole read inline: it takes the FCB's resource,
// calls CcCopyRead, and returns TRUE having copied the bytes. When the
// requested range is resident that costs microseconds; when it is not, the
// call blocks inside CcCopyRead until read-ahead or a demand fetch
// delivers it, and the caller waits for exactly that long. This wrapper
// exists so that wait is a number.
//
// Recorded only when fast I/O actually handled the read. A FALSE return
// means the I/O manager will reissue it as an IRP, which BlorgRead times
// on its own; counting both would double every fallback.
//
// A handled read also counts as consumed for the adaptive read-ahead
// policy. Fast I/O is where most application reads land -- buffered
// synchronous reads of a cached file never become an IRP at all -- so the
// policy has to count them or its denominator is a small unrepresentative
// slice and every file looks like pure waste. FsRtlCopyRead returning TRUE
// means this ran at PASSIVE_LEVEL, which ReadAdaptGranularity needs.
//
BOOLEAN BlorgFastIoRead(
    PFILE_OBJECT FileObject,
    PLARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN Wait,
    ULONG LockKey,
    PVOID Buffer,
    PIO_STATUS_BLOCK IoStatus,
    PDEVICE_OBJECT DeviceObject)
{
    const LONG64 arrivedQpc = BlorgStatisticsNow();

    const BOOLEAN handled = FsRtlCopyRead(
        FileObject, FileOffset, Length, Wait, LockKey, Buffer, IoStatus, DeviceObject);

    if (handled)
    {
        PFCB fcb = ReadFileFcb(FileObject);

        ReadRecordUserLatency(fcb, arrivedQpc);

        if (fcb)
        {
            fcb->ReadAheadConsumedBytes += IoStatus->Information;

            FsRtlEnterFileSystem();
            ReadAdaptGranularity(fcb, FileObject);
            FsRtlExitFileSystem();
        }
    }

    return handled;
}

//
//  Counts a non-paging read that succeeded, cached or not, advances the
//  file position of a synchronous file object past it, and marks the file
//  read, which updates its last-access time on close. IoStatus.Information
//  is set. <= DISPATCH_LEVEL.
//
static VOID ReadNoteUserRead(PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT fileObject = irpSp->FileObject;

    BLORGFS_STAT_INC(UserFileReads);
    BLORGFS_STAT_ADD(UserFileReadBytes, Irp->IoStatus.Information);

    if (BooleanFlagOn(fileObject->Flags, FO_SYNCHRONOUS_IO))
    {
        fileObject->CurrentByteOffset.QuadPart =
            irpSp->Parameters.Read.ByteOffset.QuadPart + Irp->IoStatus.Information;
    }

    SetFlag(fileObject->Flags, FO_FILE_FAST_IO_READ);
}

//
//  Completes a non-cached read whose bytes are in its buffer and whose
//  IoStatus.Information is set, fetched or served from the disk cache
//  alike. <= DISPATCH_LEVEL.
//
static VOID ReadSucceeded(PIRP Irp, LONG64 ArrivedQpc)
{
    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        ReadNoteUserRead(Irp);
    }

    ReadRecordUserLatency(NULL, ArrivedQpc);

    BlorgCompleteRequest(Irp, STATUS_SUCCESS, IO_DISK_INCREMENT);
}

//
//  Completion for an async non-cached read. Invoked from the WSK
//  completion path at <= DISPATCH_LEVEL, so everything it touches must be
//  legal there: the source body lives in the NonPagedPoolNx HTTP receive
//  buffer, and the destination is the user buffer BlorgVolumeRead (or
//  BlorgPrePostIrp, for a read posted from raised IRQL) locked into
//  Irp->MdlAddress.
//  CallerContext is the PIRP.
//
//  Usually a zero-copy read (BlorgHttpGetFileMdl): the body was received
//  directly into Irp->MdlAddress by the client, so there is nothing to
//  map, copy, or free here -- FileBuffer carries only the byte count
//  (the client validated it against the requested range length, so it
//  never exceeds the locked user buffer). While the disk cache is live the
//  body arrives in a buffer of its own instead (ReadIssueFetch), and is
//  copied into the IRP's pages here, after the cache has taken its copy.
//
//  Two spans are closed here, and they are not the same span.
//  DriverContext[2] carries the fetch issue stamp set at the direct-fetch
//  site in BlorgVolumeRead and measures what the driver waited on the
//  network; DriverContext[3] carries the arrival stamp set in BlorgRead
//  and measures what the application waited on the driver. Only READ IRPs
//  use these two slots. Nothing here formats a %wZ/%Z: this runs at
//  <= DISPATCH on the WSK completion chain, where that would touch paged
//  code and bugcheck.
//
//  What arrived is offered to the disk cache before the IRP is completed,
//  while its pages are still this read's (BlorgDiskCacheAdmit).
//
static VOID ReadComplete(NTSTATUS Status, PFILE_BUFFER FileBuffer, PVOID CallerContext)
{
    PIRP irp = CallerContext;

    const LONG64 arrivedQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[3]));

    LONG64 issueQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[2]));

    ReadFairSettle(irp);

    if (!NT_SUCCESS(Status))
    {
        BLORGFS_PRINT("ReadComplete: http read failed: %8lx\n", Status);
        BLORGFS_STAT_INC(FetchesFailed);
        ReadRecordUserLatency(NULL, arrivedQpc);
        BlorgCompleteRequest(irp, Status, IO_DISK_INCREMENT);
        return;
    }

    if (FileBuffer->BodyBuffer)
    {
        PVOID target = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

        if (!target)
        {
            BlorgFreeHttpFile(FileBuffer);
            BLORGFS_STAT_INC(FetchesFailed);
            ReadRecordUserLatency(NULL, arrivedQpc);
            BlorgCompleteRequest(irp, STATUS_INSUFFICIENT_RESOURCES, IO_DISK_INCREMENT);
            return;
        }

        RtlCopyMemory(target, FileBuffer->BodyBuffer, FileBuffer->BodyBufferSize);
    }

    irp->IoStatus.Information = FileBuffer->BodyBufferSize;

    BLORGFS_STAT_INC(FetchesCompleted);
    BLORGFS_STAT_ADD(FetchBytes, FileBuffer->BodyBufferSize);

    PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

    if (statsBlock && issueQpc)
    {
        const LONG64 elapsedQpc = BlorgStatisticsNow() - issueQpc;

        BlorgStatisticsRecordLatency(
            &statsBlock->FetchLatencySumUs,
            &statsBlock->FetchLatencyMaxUs,
            statsBlock->FetchLatencyBuckets,
            elapsedQpc);

        if (BooleanFlagOn(irp->Flags, IRP_PAGING_IO))
        {
            const BOOLEAN speculative = BooleanFlagOn(
                C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[0]),
                IRP_CONTEXT_FLAG_SPECULATIVE_READ);

            BlorgStatisticsRecordLatency(
                speculative ? &statsBlock->SpeculativeLatencySumUs : &statsBlock->DemandLatencySumUs,
                speculative ? &statsBlock->SpeculativeLatencyMaxUs : &statsBlock->DemandLatencyMaxUs,
                NULL,
                elapsedQpc);
        }
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(irp);

    BlorgDiskCacheAdmit(
        ReadFairNode(irp)->DiskCacheFile,
        FileBuffer,
        C_CAST(ULONG64, irpSp->Parameters.Read.ByteOffset.QuadPart),
        C_CAST(ULONG, FileBuffer->BodyBufferSize));

    BlorgFreeHttpFile(FileBuffer);

    ReadSucceeded(irp, arrivedQpc);
}

//
//  Completion for a read the disk cache served (BlorgDiskCacheRead), wholly
//  or with the blocks it lacked fetched, at <= DISPATCH_LEVEL like
//  ReadComplete. Valid is the trimmed length the read was offered with. One
//  the cache could not finish is fetched whole instead, when Refetch says
//  to: admitting and trimming it takes PASSIVE_LEVEL, so it goes through
//  ReadRefetchWorker, which trims and issues it as it would a held read. A
//  fetch of the read's that failed fails it, as it would a read not served
//  from the cache. A partly held read was admitted to the fair share
//  before its fetches began (ReadFromDiskCache), and the Fetches it made
//  beyond the first are given back here; the admission itself is settled
//  here too, unless the read is fetched whole, which settles it as any
//  fetch does.
//
static VOID ReadDiskComplete(PIRP Irp, NTSTATUS Status, ULONG Valid, ULONG Fetches, BOOLEAN Refetch)
{
    const LONG64 arrivedQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[3]));

    ReadFairGiveBack((Fetches > 1) ? Fetches - 1 : 0);

    if (NT_SUCCESS(Status))
    {
        ReadFairSettle(Irp);
        Irp->IoStatus.Information = Valid;
        ReadSucceeded(Irp, arrivedQpc);
        return;
    }

    PIO_WORKITEM workItem = Refetch ? IoAllocateWorkItem(global.FileSystemDeviceObject) : NULL;

    if (!workItem)
    {
        ReadFairSettle(Irp);
        ReadRecordUserLatency(NULL, arrivedQpc);
        BlorgCompleteRequest(Irp, Status, IO_DISK_INCREMENT);
        return;
    }

    Irp->Tail.Overlay.DriverContext[2] = workItem;
    IoQueueWorkItem(workItem, ReadRefetchWorker, DelayedWorkQueue, Irp);
}

//
// A file's size and write time, read together. A refresh (Create.c) changes
// both under the paging resource, so they are read under it too: a trim and
// a disk cache key taken from fields read one at a time could name two
// versions, and the cache would then serve one version's blocks to a read
// bounded by the other's size. The resource is released before any cache
// or network I/O. The caller has disabled kernel APCs.
//
typedef struct _READ_FILE_VERSION
{
    LARGE_INTEGER Size;
    ULONG64 ModifiedTime;
} READ_FILE_VERSION;

CHECK_PADDING_BETWEEN(READ_FILE_VERSION, Size, ModifiedTime);
CHECK_PADDING_END(READ_FILE_VERSION, ModifiedTime);

static READ_FILE_VERSION ReadSnapshotFile(PFCB Fcb)
{
    READ_FILE_VERSION version;

    NT_ASSERT(KeAreApcsDisabled());
    ExAcquireResourceSharedLite(Fcb->Header.PagingIoResource, TRUE);
    version.Size = Fcb->Header.FileSize;
    version.ModifiedTime = Fcb->LastModifiedTime;
    ExReleaseResourceLite(Fcb->Header.PagingIoResource);

    return version;
}

//
// Shared by both the non-cached and cached read paths below, which used
// to each carry an identical copy of this check: trims BytesLength down
// to what's actually available before EOF, or signals STATUS_END_OF_FILE
// (with Irp->IoStatus.Information already zeroed) for a read starting
// at or past it -- expected/handled by callers like a media player
// seeking near the tail of a file, not a hard error.
//
// The second bound is the one that is easy to miss. A backend-declared size
// near the top of the range, and a hand-built kernel IRP whose offset sits
// just under it, make the addition wrap signed: the sum goes negative, both
// it and the end-of-file comparison go false, and an untrimmed request
// reaches the fetch with a nonsensical range. The negative-offset check at
// the top of BlorgVolumeRead catches only half of that shape. END_OF_FILE
// rather than an error, because the read genuinely starts inside the
// declared size but cannot be bounded by it, which is the same
// caller-visible answer as any other tail past EOF.
//
static NTSTATUS ReadTrimToFileSize(LARGE_INTEGER FileSize, LARGE_INTEGER StartingByte, ULONG BytesLength, PIRP Irp, PULONG RealLengthOut)
{
    if (StartingByte.QuadPart >= FileSize.QuadPart ||
        StartingByte.QuadPart > MAXLONGLONG - C_CAST(LONGLONG, BytesLength))
    {
        BLORGFS_PRINT("Read beyond file size - file size = %llu, requested starting byte = %llu, requested length = %lu\n",
            FileSize.QuadPart,
            StartingByte.QuadPart,
            BytesLength);

        Irp->IoStatus.Information = 0;
        BLORGFS_STAT_INC(ReadsEndOfFile);
        return STATUS_END_OF_FILE;
    }

    *RealLengthOut = C_CAST(ULONG, min(C_CAST(LONGLONG, BytesLength), FileSize.QuadPart - StartingByte.QuadPart));

    return STATUS_SUCCESS;
}

//
// Builds the file's FileRequest if no read has yet. Two reads may both
// build one; the first to publish it wins and the text is the same.
// PASSIVE_LEVEL.
//
static NTSTATUS ReadPrepareFile(PFCB Fcb)
{
    PVOID volatile* published = C_CAST(PVOID volatile*, &Fcb->NonPaged->FileRequest);

    if (ReadPointerAcquire(published))
    {
        return STATUS_SUCCESS;
    }

    PCHAR request;
    const NTSTATUS result = BlorgHttpBuildFileRequest(&Fcb->FullPath, &request);

    if (NT_SUCCESS(result) && InterlockedCompareExchangePointer(published, request, NULL))
    {
        ExFreePool(request);
    }

    return result;
}

//
// What the disk cache keeps Version of the file under.
//
static DISK_CACHE_KEY ReadDiskCacheKey(const FCB* Fcb, const READ_FILE_VERSION* Version)
{
    const DISK_CACHE_KEY key =
    {
        .File = { Fcb->NonPaged->DiskCacheFile[0], Fcb->NonPaged->DiskCacheFile[1] },
        .Size = C_CAST(ULONG64, Version->Size.QuadPart),
        .ModifiedTime = Version->ModifiedTime
    };

    return key;
}

//
// Issues the direct fetch for a non-cached read whose IRP is already marked
// pending, and does the issue-time accounting BlorgVolumeRead's header
// describes. Shared by the inline path and by ReadIssueReleased, so a held
// read is counted when it actually reaches the network rather than when it
// arrived.
//
// While the disk cache is live a fetch of up to READ_BUFFERED_FETCH_MAX is
// received into a buffer of the client's rather than the IRP's pages, for
// the reason BlorgDiskCacheLive gives; ReadComplete copies it across. The
// copy is memory bandwidth against a network transfer of the same bytes.
//
// <= DISPATCH_LEVEL. A return other than STATUS_PENDING means ReadComplete
// never ran and the IRP is still the caller's.
//
static NTSTATUS ReadIssueFetch(PIRP Irp, ULONG Length)
{
    PCSTR fileRequest = ReadFairNode(Irp)->FileRequest;
    const LONGLONG startingByte = IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.ByteOffset.QuadPart;

    NT_ASSERT(BlorgIsIrpMarkedPending(Irp));

    Irp->Tail.Overlay.DriverContext[2] =
        C_CAST(PVOID, C_CAST(ULONG_PTR, BlorgStatisticsNow()));

    BLORGFS_STAT_INC(FetchesIssued);
    BLORGFS_STAT_INC(UserDiskReads);
    BLORGFS_STAT_INC(NonCachedDiskReads);

    NTSTATUS fetchStatus = ((Length <= READ_BUFFERED_FETCH_MAX) && BlorgDiskCacheLive()) ?
        BlorgHttpGetFile(
            fileRequest,
            startingByte,
            Length,
            ReadComplete,
            Irp) :
        BlorgHttpGetFileMdl(
            fileRequest,
            startingByte,
            Length,
            Irp->MdlAddress,
            ReadComplete,
            Irp);

    if (STATUS_PENDING != fetchStatus)
    {
        BLORGFS_STAT_INC(FetchesFailed);
    }

    return fetchStatus;
}

//
// Offers an admitted read the disk cache holds part of to the cache, which
// serves the blocks it holds and fetches the rest in Runs runs, as the
// cache counted them, or in as many as the fetch limit has room for: the
// first is the read's own admission, the others are reserved here, and
// those it did not issue are given back once it has started. One that
// fetched is counted as a read that left the cache, once, as a whole fetch
// is (ReadIssueFetch). The read may complete before the cache returns, so
// nothing of it is touched after. TRUE means the cache took the read.
// PASSIVE_LEVEL, as BlorgDiskCacheRead is.
//
static BOOLEAN ReadFromDiskCache(PIRP Irp, PFCB Fcb, const DISK_CACHE_KEY* Key, ULONG64 Offset, ULONG Length, ULONG Valid, ULONG Runs)
{
    const ULONG reserved = ReadFairReserve(Runs - 1);
    ULONG fetches = 1 + reserved;

    const BOOLEAN started = BlorgDiskCacheRead(Irp, Key, Fcb->NonPaged->FileRequest, Offset, Length, Valid, &fetches, ReadDiskComplete);

    if (started && (0 != fetches))
    {
        BLORGFS_STAT_INC(UserDiskReads);
        BLORGFS_STAT_INC(NonCachedDiskReads);
    }

    ReadFairGiveBack(started ? reserved - ((fetches > 1) ? fetches - 1 : 0) : reserved);

    return started;
}

//
// Offers a read ReadFairAdmit held to the disk cache once it is admitted,
// as BlorgVolumeRead would have had it not been held: whole, or in part
// through ReadFromDiskCache. Its key is taken from Version, the snapshot
// its length was trimmed by.
// TRUE means the cache took the read. PASSIVE_LEVEL.
//
static BOOLEAN ReadFromDiskCacheReleased(PIRP Irp, PFCB Fcb, const READ_FILE_VERSION* Version, ULONG Valid)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    const ULONG64 offset = C_CAST(ULONG64, irpSp->Parameters.Read.ByteOffset.QuadPart);
    const DISK_CACHE_KEY key = ReadDiskCacheKey(Fcb, Version);
    ULONG runs = 0;

    return BlorgDiskCacheRead(Irp, &key, Fcb->NonPaged->FileRequest, offset, irpSp->Parameters.Read.Length, Valid, &runs, ReadDiskComplete) ||
        ((0 != runs) && ReadFromDiskCache(Irp, Fcb, &key, offset, irpSp->Parameters.Read.Length, Valid, runs));
}

//
// Sends the fetch for an admitted read BlorgVolumeRead has already returned
// STATUS_PENDING for, so one that cannot be sent is settled, as ReadComplete
// would have, and completed here. <= DISPATCH_LEVEL.
//
static VOID ReadFairSend(PIRP Irp, ULONG Length)
{
    const NTSTATUS status = ReadIssueFetch(Irp, Length);

    if (STATUS_PENDING != status)
    {
        ReadFairSettle(Irp);
        BlorgCompleteRequest(Irp, status, IO_DISK_INCREMENT);
    }
}

//
// Issues a held read ReadFairIssueHeld could not send, or one the disk cache
// could not finish (ReadDiskComplete), at PASSIVE_LEVEL. The length is
// trimmed again, from a snapshot of its own: a refresh may have moved a
// closed FCB to a new version while the read waited, and what the disk cache
// is asked for must be of one version. A held read is offered to the disk
// cache first, as it would have been had it not been held, so the blocks the
// cache holds of it are not fetched again; one the cache could not finish is
// fetched whole. A read the cache was to serve whole was never admitted, and
// is admitted now, before it fetches, which may hold it in turn.
//
// Nothing else will complete this IRP: BlorgVolumeRead already returned
// STATUS_PENDING for it.
//
static VOID ReadIssueReleased(PIRP Irp, BOOLEAN FromDiskCache)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PFCB fcb = irpSp->FileObject->FsContext;

    IoFreeWorkItem(C_CAST(PIO_WORKITEM, Irp->Tail.Overlay.DriverContext[2]));
    Irp->IoStatus.Information = 0;

    ULONG realLength = 0;

    FsRtlEnterFileSystem();
    const READ_FILE_VERSION version = ReadSnapshotFile(fcb);
    FsRtlExitFileSystem();

    NTSTATUS status = ReadTrimToFileSize(
        version.Size, irpSp->Parameters.Read.ByteOffset, irpSp->Parameters.Read.Length, Irp, &realLength);

    if (NT_SUCCESS(status) &&
        !BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_FETCH_ADMITTED))
    {
        status = ReadFairAdmit(Irp, realLength, FALSE);

        if (STATUS_PENDING == status)
        {
            return;
        }
    }

    if (NT_SUCCESS(status))
    {
        if (FromDiskCache && ReadFromDiskCacheReleased(Irp, fcb, &version, realLength))
        {
            return;
        }

        ReadFairSend(Irp, realLength);
        return;
    }

    ReadFairSettle(Irp);
    BlorgCompleteRequest(Irp, status, IO_DISK_INCREMENT);
}

static VOID ReadFairWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    NT_ASSERT(NULL != Context);

    ReadIssueReleased(Context, TRUE);
}

static VOID ReadRefetchWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    NT_ASSERT(NULL != Context);

    ReadIssueReleased(Context, FALSE);
}

//
// Gets a read's bytes from the disk cache or the server into its locked
// buffer, waiting for neither. Valid is its length trimmed by Version. Marks
// the IRP pending, so STATUS_PENDING means a completion owns it, and any other
// status that none will and the caller completes it. PASSIVE_LEVEL.
//
static NTSTATUS ReadUncached(PIRP Irp, PFCB Fcb, const READ_FILE_VERSION* Version, ULONG Valid, BOOLEAN Speculative)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    const ULONG64 offset = C_CAST(ULONG64, irpSp->Parameters.Read.ByteOffset.QuadPart);
    const ULONG length = irpSp->Parameters.Read.Length;

    const NTSTATUS requestStatus = ReadPrepareFile(Fcb);

    if (!NT_SUCCESS(requestStatus))
    {
        return requestStatus;
    }

    const DISK_CACHE_KEY cacheKey = ReadDiskCacheKey(Fcb, Version);

    IoMarkIrpPending(Irp);

    ULONG runs = 0;

    if (BlorgDiskCacheRead(Irp, &cacheKey, Fcb->NonPaged->FileRequest, offset, length, Valid, &runs, ReadDiskComplete))
    {
        return STATUS_PENDING;
    }

    const NTSTATUS admitStatus = ReadFairAdmit(Irp, Valid, Speculative);

    if (STATUS_SUCCESS != admitStatus)
    {
        return admitStatus;
    }

    if (0 != runs && ReadFromDiskCache(Irp, Fcb, &cacheKey, offset, length, Valid, runs))
    {
        return STATUS_PENDING;
    }

    const NTSTATUS fetchStatus = ReadIssueFetch(Irp, Valid);

    if (STATUS_PENDING != fetchStatus)
    {
        ReadFairSettle(Irp);
    }

    return fetchStatus;
}

//
// Counts a cached read whose bytes have been copied, and has the read-ahead
// policy look at them. PASSIVE_LEVEL, with kernel APCs disabled.
//
static VOID ReadCachedSucceeded(PIRP Irp, PFCB Fcb, ULONG Length)
{
    BLORGFS_STAT_INC(ReadsCached);

    Fcb->ReadAheadConsumedBytes += Length;
    ReadAdaptGranularity(Fcb, IoGetCurrentIrpStackLocation(Irp)->FileObject);

    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        ReadNoteUserRead(Irp);
    }
}

//
// A cached read the cache manager finishes after the caller has gone: what
// it was given, and the read it belongs to.
//
#define READ_ASYNC_TAG 'sArB'

typedef struct _READ_ASYNC
{
    CC_ASYNC_READ_CONTEXT Cc; // Context points back at this block
    PIRP Irp;
    ULONG Length;             // trimmed to the end of the file
    ULONG Reserved;
} READ_ASYNC, * PREAD_ASYNC;

CHECK_PADDING_BETWEEN(READ_ASYNC, Cc, Irp);
CHECK_PADDING_BETWEEN(READ_ASYNC, Irp, Length);
CHECK_PADDING_END(READ_ASYNC, Reserved);

//
// The cache manager's completion of a read it pended (ReadCachedAsync), on
// one of its own threads at PASSIVE_LEVEL: Irp->IoStatus is filled and the
// bytes are in the buffer. Closes what BlorgVolumeRead and BlorgRead close
// for a read they finish themselves.
//
static BOOLEAN ReadCachedComplete(PVOID Context)
{
    PREAD_ASYNC async = Context;
    PIRP irp = async->Irp;
    PFCB fcb = IoGetCurrentIrpStackLocation(irp)->FileObject->FsContext;
    const NTSTATUS status = (C_CAST(NTSTATUS, 0xC0000128L) == irp->IoStatus.Status) ? C_CAST(NTSTATUS, 0xE0B10002L) : irp->IoStatus.Status;

    FsRtlEnterFileSystem();

    if (NT_SUCCESS(status))
    {
        BLORGFS_STAT_INC(ReadsCachedAsync);
        ReadCachedSucceeded(irp, fcb, async->Length);
    }

    ExFreePool(async);

    ReadRecordUserLatency(fcb, C_CAST(LONG64, C_CAST(ULONG_PTR, irp->Tail.Overlay.DriverContext[3])));
    BlorgCompleteRequest(irp, status, IO_DISK_INCREMENT);

    FsRtlExitFileSystem();

    return TRUE;
}

//
// Has the cache manager finish a cached read that missed, so no thread
// waits for the pages. STATUS_PENDING means a completion owns the IRP;
// anything else, that none ever will, and the caller completes it.
//
// TRUE from CcAsyncCopyRead means it has taken the read, and the completion
// runs on another thread, possibly before the call returns. FALSE means it
// has not, and the read is fetched into its own buffer as an uncached one is,
// since a copy here would wait for the network. It accepts a locked MDL
// and leaves it locked (measured, not documented), so the buffer is locked
// here, in the requester's context, and unlocked with the IRP. It copies to
// the locked pages' system address.
//
static NTSTATUS ReadCachedAsync(PIRP Irp, PFCB Fcb, PFILE_OBJECT FileObject, PLARGE_INTEGER Offset, ULONG Length)
{
    NT_ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql());

    const NTSTATUS lockStatus = BlorgLockUserBuffer(Irp, IoWriteAccess, IoGetCurrentIrpStackLocation(Irp)->Parameters.Read.Length);

    if (!NT_SUCCESS(lockStatus))
    {
        return lockStatus;
    }

    PVOID buffer = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
    PREAD_ASYNC async = buffer ? ExAllocatePoolZero(NonPagedPoolNx, sizeof(READ_ASYNC), READ_ASYNC_TAG) : NULL;

    if (!async)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    async->Cc.CompletionRoutine = ReadCachedComplete;
    async->Cc.Context = async;
    async->Cc.Mdl = Irp->MdlAddress;
    async->Cc.RequestorMode = Irp->RequestorMode;
    async->Irp = Irp;
    async->Length = Length;

    IoMarkIrpPending(Irp);

    BOOLEAN taken = FALSE;
    NTSTATUS result = STATUS_SUCCESS;

    __try
    {
        taken = CcAsyncCopyRead(FileObject, Offset, Length, FALSE, buffer, &Irp->IoStatus, Irp->Tail.Overlay.Thread, &async->Cc);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        result = GetExceptionCode();
    }

    if (taken)
    {
        return STATUS_PENDING;
    }

    ExFreePool(async);

    if (!NT_SUCCESS(result))
    {
        return (C_CAST(NTSTATUS, 0xC0000128L) == result) ? C_CAST(NTSTATUS, 0xE0B10003L) : result;
    }

    const READ_FILE_VERSION version = ReadSnapshotFile(Fcb);

    return ReadUncached(Irp, Fcb, &version, Length, FALSE);
}

//
// Reads through the handle's cache map, made on its first read. The caller
// keeps the map from being torn down (ReadAcquireCacheMap).
//
static NTSTATUS ReadCached(PIRP Irp, PIO_STACK_LOCATION IrpSp, PFCB Fcb)
{
    LARGE_INTEGER startingByte = IrpSp->Parameters.Read.ByteOffset;

    if (!IrpSp->FileObject->PrivateCacheMap)
    {
        BLORGFS_PRINT("Initialize cache mapping.\n");

        CcInitializeCacheMap(IrpSp->FileObject, C_CAST(PCC_FILE_SIZES, &Fcb->Header.AllocationSize), FALSE, &global.CacheManagerCallbacks, Fcb);

        if (0 != global.ReadAheadGranularity && ReadSetGranularity(IrpSp->FileObject, global.ReadAheadGranularity))
        {
            Fcb->ReadAheadFetchedBytes = 0;
            Fcb->ReadAheadConsumedBytes = 0;
        }
    }

    ULONG realLength = 0;
    NTSTATUS trimStatus = ReadTrimToFileSize(Fcb->Header.FileSize, startingByte, IrpSp->Parameters.Read.Length, Irp, &realLength);

    if (!NT_SUCCESS(trimStatus))
    {
        return trimStatus;
    }

    BLORGFS_PRINT("Cached read.\n");

    const ULONG_PTR context = C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]);
    const BOOLEAN mayWait = BooleanFlagOn(context, IRP_CONTEXT_FLAG_WAIT) && !BooleanFlagOn(context, IRP_CONTEXT_FLAG_IN_FSP);
    PVOID systemBuffer = (!Irp->MdlAddress) ? Irp->UserBuffer : MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

    if (!systemBuffer)
    {
       return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try
    {
        if (!CcCopyReadEx(IrpSp->FileObject,
            &startingByte,
            realLength,
            mayWait,
            systemBuffer,
            &Irp->IoStatus,
            Irp->Tail.Overlay.Thread))
        {
            return ReadCachedAsync(Irp, Fcb, IrpSp->FileObject, &startingByte, realLength);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        BLORGFS_PRINT("Cached Read exception: %8lx\n", GetExceptionCode());
        return (C_CAST(NTSTATUS, 0xC0000128L) == GetExceptionCode()) ? C_CAST(NTSTATUS, 0xE0B10004L) : GetExceptionCode();
    }

    const NTSTATUS result = (C_CAST(NTSTATUS, 0xC0000128L) == Irp->IoStatus.Status) ? C_CAST(NTSTATUS, 0xE0B10005L) : Irp->IoStatus.Status;
    NT_ASSERT(NT_SUCCESS(result));

    ReadCachedSucceeded(Irp, Fcb, realLength);

    return result;
}

//
// Lets fast I/O resume once no oplock stands in its way. An oplock can go
// without a request this driver sees, as when the request holding it is
// cancelled, so the next read is what notices.
//
// An exclusive oplock is granted, and the flag cleared with it, under the FCB
// resource held exclusive (FsCtrlUser). Without the resource, an answer from
// before the grant could be written over that. A read may not wait here, and
// whoever holds the resource leaves the flag clear at worst, which costs only
// the slower path until a later read.
//
static VOID ReadAllowFastIo(PFCB Fcb)
{
    if (FastIoIsPossible == Fcb->Header.IsFastIoPossible ||
        !FsRtlOplockIsFastIoPossible(&Fcb->Header.Oplock) ||
        !ExAcquireResourceSharedLite(Fcb->Header.Resource, FALSE))
    {
        return;
    }

    if (FsRtlOplockIsFastIoPossible(&Fcb->Header.Oplock))
    {
        Fcb->Header.IsFastIoPossible = FastIoIsPossible;
    }

    ExReleaseResourceLite(Fcb->Header.Resource);
}

//
// Volume IRP_MJ_READ handler: validates the node/request, then dispatches to
// either the non-cached path (paging reads served inline by a direct async
// HTTP fetch) or the cached path (CcCopyReadEx, initializing the cache map
// on first use). Both paths share end-of-file trimming and post-read
// bookkeeping (file position, fast-IO flag) for non-paging requests.
//
// A read is refused unless it is to fill the caller's buffer, the only kind
// served: IRP_MN_DPC asks for nothing more, and any other minor function does.
//
// A negative ByteOffset is rejected outright, before anything else reads
// it. The I/O manager screens negative offsets out of NtReadFile (measured:
// STATUS_INVALID_PARAMETER), so usermode cannot reach this, but a kernel
// caller that builds its own IRP -- IoAllocateIrp plus a hand-filled
// Parameters.Read.ByteOffset, which is exactly what a filter layered above
// a filesystem does -- is validated by nobody. Nothing downstream would
// catch it either: ReadTrimToFileSize's two comparisons are both
// false for a negative offset (it is neither >= FileSize nor does adding
// the length exceed it), so the read passes through untrimmed and is then
// widened to ULONG64, turning -4096 into 2^64-4096. Nothing downstream
// treats that as a memory-safety boundary any more -- the prefetch ring
// whose containment test used to backstop it is gone -- so this check is
// now the only thing standing between a negative offset and a range GET
// for a nonsensical part of the file. The read is meaningless regardless,
// and failing it here makes the answer a clean error instead of a short
// read from wherever the arithmetic landed.
//
// For non-paging requests, FsRtlCheckOplock's result must be returned as-is
// without completing the IRP when it is cancelled or pending. A non-error
// result means the oplock check may have broken an existing conflicting
// oplock, so fast I/O may be possible again (ReadAllowFastIo).
//
// A non-cached read is issued inline, on the caller's thread, and never
// waits: the fetch, the disk cache and the fair share all complete or hold
// asynchronously. For a paging read that is load-bearing. It is often issued
// by a thread that is itself waiting for the page, so handing it to another
// thread would make that wait depend on one being free, and enough such reads
// at once would leave none; issued inline, a network completion satisfies it
// whatever the threads are doing.
//
// PASSIVE_LEVEL is where a read is issued, and where a non-paging one's
// buffer is locked, in the requester's own context. A read at raised IRQL --
// rare, but possible -- posts, which locks it in this context and is safe for
// paging I/O because BlorgLockUserBuffer no-ops when Irp->MdlAddress is
// already set. Only a non-paging read is locked here: a paging read's MDL is
// MM's, and building one over its UserBuffer would hand the client a buffer
// MM never described.
//
// A cached read waits only where the caller asked to: a synchronous one that
// misses blocks in CcCopyReadEx on the caller's own thread. Any other, and
// one on a system worker whoever asked, is finished by the cache manager when
// its pages arrive (ReadCachedAsync), so no thread of anyone's is held for a
// network round trip.
//
// A cached read uses the handle's cache map, and an overlapped handle can be
// closed on another thread meanwhile, so the close waits for the read to let
// go of the map (ReadAcquireCacheMap). It waits only for reads of that handle,
// and not for the network: one Cc finishes later, or fetched as an uncached
// one is, has let go by then. A read an oplock break lets go after the handle
// was cleaned up is refused, as nothing would tear down a map made for it.
//
// Paging reads advance this reader's stream tracker and then go straight
// to a direct fetch. Lookahead is Cc's alone: it reads ahead of the
// application, issues demand-driven so it paces itself against the link,
// and lands in the paging IRP's MDL with no copy. Tracking applies to
// paging reads only: they carry none of the
// post-read bookkeeping (file-position advance, fast-IO flag) that
// non-paging reads get in ReadComplete.
//
// The direct fetch below returns STATUS_PENDING out of a dispatch routine
// that nothing else has marked pending: a paging read is not posted (FspPost
// marks what is) and skips the oplock package (so BlorgOplockPrePostIrp never
// runs either). The fetch is marked here, before the issue rather than after,
// because a synchronously-completing issue may already have freed the IRP by
// the time the call returns. Marking an IRP whose issue then fails
// synchronously is harmless -- BlorgRead completes it with that error, and a
// set PendingReturned on a completed IRP costs nothing; the damaging
// direction is returning STATUS_PENDING unmarked, which silently breaks
// pending propagation in any filter layered above.
//
// The direct async HTTP read returns STATUS_PENDING on success; the client
// receives the body straight into the locked user MDL (zero-copy -- both
// arrival paths have one: MM supplies it for paging I/O, BlorgLockUserBuffer
// locks one for non-paging reads) and ReadComplete completes the IRP
// from the WSK completion path, so this function neither blocks nor copies
// nor completes the IRP itself. If issuing the request fails synchronously,
// the callback never runs and the returned error completes the IRP
// normally. DriverContext[2] is stamped with the issue-time QPC value
// that ReadComplete turns into the chunk-latency histogram (READ
// IRPs do not otherwise use DriverContext[2]), and this is the one
// direct-fetch issue site for every non-cached read (paging misses and
// posted non-paging reads alike), so it is where FetchesIssued and
// UserDiskReads are raised, paired with the completion accounting in
// ReadComplete. With the prefetch ring gone these count every fetch
// the driver makes, so FetchesIssued is now simply the request rate against
// the backend.
//
// Both counters are raised before the issue, because a synchronously
// completing issue runs ReadComplete -- and its matching count --
// before the call returns. That ordering makes the synchronous FAILURE
// case this path's own to settle: the client's contract is that a
// non-STATUS_PENDING return means the callback never ran (see
// HttpGetFileCommon), so nothing else will ever terminate the fetch just
// counted. Left unsettled, FetchesIssued outruns
// FetchesCompleted + FetchesFailed, which Compare-BlorgMetrics.ps1 reports
// as a note about fetches "in flight at sample time".
//
// The NonCachedReads/NonCachedReadBytes pair is counted only on an IRP's
// first pass through here, gated on IRP_CONTEXT_FLAG_IN_FSP. A read that
// cannot issue inline is posted (Fsp.c), and the worker re-enters this
// same function on the same IRP -- so counting unconditionally scored every
// posted read twice, and when every non-paging non-cached read posted, both
// counters read 2x reality for them. That matters beyond this driver's own
// telemetry: NonCachedReads feeds the standard FAT_STATISTICS surface.
//
// The cached path delays CcInitializeCacheMap until the first read, in
// case the caller never does any I/O to the file (FileObject->
// PrivateCacheMap stays NULL until then). The cache manager does not
// tolerate reads beyond file size, hence the same ReadTrimToFileSize
// trim used by the non-cached path. Non-paging requests then mirror the
// synchronous-path bookkeeping: advance CurrentByteOffset for
// FO_SYNCHRONOUS_IO file objects, and set FO_FILE_FAST_IO_READ so the
// dirent's last-access time is updated on close.
//
// UserDiskReads is raised alongside the driver's own FetchesIssued at the
// direct-fetch site because it is the same event named by the standard:
// FILESYSTEM_STATISTICS means by it a read that had to leave the cache to be
// answered, and UserFileReadBytes over it is the average size the cache
// manager asked this filesystem for. That is what makes this volume's figures
// comparable with what NTFS answers to the same query; reporting zero made
// the standard surface useless and sent the only comparison that needed it
// through the vendor IOCTL.
//
// The read-ahead granularity override is applied at cache-map time, where
// zero means leave Cc's own default in place -- the one setting no override
// value can express.
//
// Read-ahead may be held rather than issued while the link is past its
// budget (ReadFair). It is still marked pending and returns STATUS_PENDING;
// ReadFairIssueHeld sends it later, and the issue-time counters above are
// raised then, by ReadIssueFetch, so a held read is not in flight until it
// is. Every fetch is counted in flight from its admission to ReadComplete
// or a failed issue.
//
// A read the disk cache holds whole never reaches the link, so it is
// served before the fair share sees it. One it holds only part of still
// fetches the rest, so it is admitted first, charged as a fetch of its
// whole length; a held one is offered to the cache again when released.
//
// What read-ahead cost, for the adaptive policy, is counted on every
// paging read rather than only the speculative ones: a demand fault whose
// length was rounded up by the granule is over-fetching too, and
// attributing only Cc's own read-ahead would understate the waste it
// causes. A cached read is the application asking for bytes, which is the
// denominator the policy compares fetches against. It is counted, and the
// policy evaluated, on the cached path rather than at the fetch site,
// because that path runs at PASSIVE_LEVEL, which ReadSetGranularity needs.
//
NTSTATUS BlorgVolumeRead(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    BLORGFS_PRINT("BlorgVolumeRead...\n");
    BLORGFS_PRINT(" Irp                    = %p\n", Irp);
    BLORGFS_PRINT(" ->ByteCount           = %8lx\n", IrpSp->Parameters.Read.Length);
    BLORGFS_PRINT(" ->ByteOffset.Quadpart = %llx\n", IrpSp->Parameters.Read.ByteOffset.QuadPart);

    ULONG bytesLength = IrpSp->Parameters.Read.Length;
    ULONG realLength = bytesLength;
    LARGE_INTEGER startingByte = IrpSp->Parameters.Read.ByteOffset;

    if (FlagOn(IrpSp->MinorFunction, ~IRP_MN_DPC))
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (0 == bytesLength)
    {
        Irp->IoStatus.Information = 0;
        return STATUS_SUCCESS;
    }

    if (startingByte.QuadPart < 0)
    {
        BLORGFS_PRINT("BlorgVolumeRead: negative byte offset %lld\n", startingByte.QuadPart);

        Irp->IoStatus.Information = 0;
        return STATUS_INVALID_PARAMETER;
    }

    PFCB fcb = IrpSp->FileObject->FsContext;

    switch (GET_NODE_TYPE(fcb))
    {
        case BLORGFS_FCB_SIGNATURE:
        {
            break;
        }
        case BLORGFS_VCB_SIGNATURE:
        {
            return STATUS_INVALID_PARAMETER;
        }
        default:
        {
            BLORGFS_PRINT("BlorgVolumeRead: Invalid node type\n");
            return STATUS_INVALID_PARAMETER;
        }
    }

    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO) &&
        BooleanFlagOn(Irp->Flags, IRP_NOCACHE) &&
        IrpSp->FileObject->SectionObjectPointer->DataSectionObject)
    {
        IO_STATUS_BLOCK ioStatus = { 0 };

        CcFlushCache(IrpSp->FileObject->SectionObjectPointer,
            &startingByte,
            bytesLength,
            &ioStatus);

        if (!NT_SUCCESS(ioStatus.Status))
        {
            return ioStatus.Status;
        }
    }

    if (!BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
    {
        result = FsRtlCheckOplock(&fcb->Header.Oplock,
            Irp,
            NULL,
            BlorgOplockComplete,
            BlorgOplockPrePostIrp);

        if (STATUS_SUCCESS != result)
        {
            return result;
        }

        ReadAllowFastIo(fcb);

        if (!FsRtlCheckLockForReadAccess(&fcb->FileLock, Irp))
        {
            return STATUS_FILE_LOCK_CONFLICT;
        }
    }

    if (BooleanFlagOn(Irp->Flags, IRP_NOCACHE))
    {
        BLORGFS_PRINT("Non cached read.\n");

        const READ_FILE_VERSION version = ReadSnapshotFile(fcb);
        NTSTATUS trimStatus = ReadTrimToFileSize(version.Size, startingByte, bytesLength, Irp, &realLength);

        if (!NT_SUCCESS(trimStatus))
        {
            return trimStatus;
        }

        BOOLEAN alreadyInFsp =
            BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]), IRP_CONTEXT_FLAG_IN_FSP);

        if (!alreadyInFsp)
        {
            BLORGFS_STAT_INC(NonCachedReads);
            BLORGFS_STAT_ADD(NonCachedReadBytes, realLength);
        }

        if (!alreadyInFsp && PASSIVE_LEVEL != KeGetCurrentIrql())
        {
            BLORGFS_PRINT("BlorgVolumeRead: posted, raised IRQL\n");
            BLORGFS_STAT_INC(ReadsPosted);
            return BlorgFsdPostRequest(Irp);
        }

        BOOLEAN speculative = FALSE;

        if (BooleanFlagOn(Irp->Flags, IRP_PAGING_IO))
        {
            BLORGFS_STAT_INC(ReadsPagingInline);

            if (BooleanFlagOn(C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[0]),
                    IRP_CONTEXT_FLAG_SPECULATIVE_READ))
            {
                BLORGFS_STAT_INC(ReadsSpeculative);
                speculative = TRUE;
            }
            else
            {
                BLORGFS_STAT_INC(ReadsDemand);
            }

            if (ReadTrackStream(fcb, C_CAST(ULONG64, startingByte.QuadPart), realLength))
            {
                BLORGFS_STAT_INC(ReadsSequential);
            }

            fcb->ReadAheadFetchedBytes += realLength;

            if (realLength > fcb->ReadMaxPagingBytes)
            {
                fcb->ReadMaxPagingBytes = realLength;
            }
        }
        else
        {
            NTSTATUS lockStatus = BlorgLockUserBuffer(Irp, IoWriteAccess, bytesLength);

            if (!NT_SUCCESS(lockStatus))
            {
                return lockStatus;
            }
        }

        return ReadUncached(Irp, fcb, &version, realLength, speculative);
    }

    //
    // A pended read may be finished, and its IRP freed, before ReadCached
    // returns. The file object outlasts the release: closing the handle, which
    // holds a reference, waits for it.
    //
    PFILE_OBJECT fileObject = IrpSp->FileObject;

    if (!ReadAcquireCacheMap(fileObject))
    {
        return C_CAST(NTSTATUS, 0xE0B10001L);
    }

    result = ReadCached(Irp, IrpSp, fcb);

    ReadReleaseCacheMap(fileObject);

    return result;
}

//
// A posted read's pass on a system worker. A read the worker finishes closes
// its span here, from the stamp BlorgRead took on arrival, as BlorgRead does
// for one it finishes.
//
NTSTATUS BlorgFspRead(PIRP Irp, PIO_STACK_LOCATION IrpSp)
{
    const LONG64 arrivedQpc = C_CAST(LONG64, C_CAST(ULONG_PTR, Irp->Tail.Overlay.DriverContext[3]));

    NTSTATUS result = BlorgVolumeRead(Irp, IrpSp);

    if (STATUS_PENDING != result)
    {
        ReadRecordUserLatency(ReadFileFcb(IrpSp->FileObject), arrivedQpc);
    }

    return result;
}

//
// IRP_MJ_READ dispatch entry point: sets up the IRP context and file-system
// entry/exit bracketing, then routes to BlorgVolumeRead for the volume
// device object (disk/FS-control device objects have no read support yet).
//
// A non-paging read is stamped on arrival into DriverContext[3], which
// READ IRPs otherwise leave unused. DriverContext[2]
// already carries the fetch issue stamp and is a different span: that one
// starts when the driver asks the network, this one when the application
// asks the driver.
//
// The synchronous return is where that span is closed, rather than in
// BlorgCompleteRequest, because it is the interesting case: a cached read
// that misses blocks inside CcCopyReadEx, if synchronous, and arrives back
// here having waited, which is precisely the stall a viewer feels and the
// only place it is visible.
//
// One switch body covers everything that is not the volume, unknown kinds
// included: each completes with the initialised-invalid status. An unknown
// kind cannot reach this entry point through the I/O manager today -- only
// this driver's three device objects carry its major table -- but a
// dispatcher that completes inside its cases rather than after the switch
// would strand the IRP on any future fourth kind, so the completion is
// unconditional.
//
NTSTATUS BlorgRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS result = STATUS_INVALID_DEVICE_REQUEST;

    const BOOLEAN speculative =
        (C_CAST(PIRP, FSRTL_CACHE_TOP_LEVEL_IRP) == IoGetTopLevelIrp());

    BOOLEAN topLevel = BlorgIsIrpTopLevel(Irp);

    FsRtlEnterFileSystem();
    switch (BlorgDeviceKind(DeviceObject))
    {
        case BlorgDeviceVolume:
        {
            BlorgSetupIrpContext(Irp, IoIsOperationSynchronous(Irp));

            if (speculative)
            {
                BlorgSetIrpContextFlag(Irp, IRP_CONTEXT_FLAG_SPECULATIVE_READ);
            }

            const BOOLEAN userRead = !BooleanFlagOn(Irp->Flags, IRP_PAGING_IO);
            const LONG64 arrivedQpc = userRead ? BlorgStatisticsNow() : 0;

            if (userRead)
            {
                Irp->Tail.Overlay.DriverContext[3] = C_CAST(PVOID, C_CAST(ULONG_PTR, arrivedQpc));
            }

            result = BlorgVolumeRead(Irp, irpSp);

            if (STATUS_PENDING != result)
            {
                ReadRecordUserLatency(ReadFileFcb(irpSp->FileObject), arrivedQpc);
                result = BlorgCompleteDispatched(Irp, result, IO_DISK_INCREMENT);
            }

            break;
        }

        case BlorgDeviceDisk:
        case BlorgDeviceFileSystem:
        default:
        {
            result = BlorgCompleteDispatched(Irp, result, IO_DISK_INCREMENT);
            break;
        }
    }
    FsRtlExitFileSystem();

    if (topLevel)
    {
        IoSetTopLevelIrp(NULL);
    }
    return result;
}
