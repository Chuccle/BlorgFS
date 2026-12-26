#pragma once

#define DISK_CACHE_BLOCK_SHIFT 16
#define DISK_CACHE_BLOCK_SIZE  (1UL << DISK_CACHE_BLOCK_SHIFT)

#define DISK_CACHE_MAX_MB      16384u

#define DISK_CACHE_NO_SLOT     MAXULONG

#define DISK_CACHE_GHOST_WAYS 4

#define DISK_CACHE_CLOCK_REACH 256

#define DISK_CACHE_MAX_READ_FETCHES 4

#define DISK_CACHE_MAX_READ_BLOCKS 64

#define DISK_CACHE_MAX_FILLS (32u << (20 - DISK_CACHE_BLOCK_SHIFT))

#define DISK_CACHE_DEFAULT_PATH L"\\??\\C:\\ProgramData\\BlorgFS\\BlockCache.bin"

typedef struct _DISK_CACHE_KEY
{
    ULONG64 File[2];
    ULONG64 Size;
    ULONG64 ModifiedTime;
    ULONG64 Block;
} DISK_CACHE_KEY, * PDISK_CACHE_KEY;

CHECK_PADDING_BETWEEN(DISK_CACHE_KEY, File, Size);
CHECK_PADDING_BETWEEN(DISK_CACHE_KEY, Size, ModifiedTime);
CHECK_PADDING_BETWEEN(DISK_CACHE_KEY, ModifiedTime, Block);
CHECK_PADDING_END(DISK_CACHE_KEY, Block);

typedef enum _DISK_CACHE_SLOT_STATE
{
    DiskCacheSlotFree,
    DiskCacheSlotFilling,
    DiskCacheSlotValid
} DISK_CACHE_SLOT_STATE;

typedef struct _DISK_CACHE_SLOT
{
    DISK_CACHE_KEY Key;
    ULONG Next;
    LONG Pins;
    UCHAR State;
    UCHAR Referenced;
    UCHAR Reserved[6];
} DISK_CACHE_SLOT, * PDISK_CACHE_SLOT;

CHECK_PADDING_BETWEEN(DISK_CACHE_SLOT, Key, Next);
CHECK_PADDING_BETWEEN(DISK_CACHE_SLOT, Next, Pins);
CHECK_PADDING_BETWEEN(DISK_CACHE_SLOT, Pins, State);
CHECK_PADDING_BETWEEN(DISK_CACHE_SLOT, State, Referenced);
CHECK_PADDING_BETWEEN(DISK_CACHE_SLOT, Referenced, Reserved);
CHECK_PADDING_END(DISK_CACHE_SLOT, Reserved);

// Live is also read without Lock, only to skip work.
typedef struct _DISK_CACHE_INDEX
{
    KSPIN_LOCK Lock;
    PDISK_CACHE_SLOT Slots;
    PULONG Heads;
    PULONG64 Ghosts;
    ULONG SlotCount;
    ULONG HashMask;
    ULONG Hand;
    ULONG GhostMask;
    LONG Live;
    ULONG Pins;
    ULONG Fills;
    ULONG Reserved;
    KEVENT Idle;
} DISK_CACHE_INDEX, * PDISK_CACHE_INDEX;

CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Lock, Slots);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Slots, Heads);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Heads, Ghosts);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Ghosts, SlotCount);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, SlotCount, HashMask);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, HashMask, Hand);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Hand, GhostMask);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, GhostMask, Live);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Live, Pins);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Pins, Fills);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Fills, Reserved);
CHECK_PADDING_BETWEEN(DISK_CACHE_INDEX, Reserved, Idle);
CHECK_PADDING_END(DISK_CACHE_INDEX, Idle);

typedef enum _DISK_CACHE_ADMIT
{
    DiskCacheReserved,
    DiskCacheHeld,
    DiskCacheFirstMiss,
    DiskCacheNoVictim,
    DiskCacheBacklogged,
    DiskCacheOff
} DISK_CACHE_ADMIT;

NTSTATUS BlorgDiskCacheIndexInitialize(PDISK_CACHE_INDEX Index, ULONG SlotCount);
VOID BlorgDiskCacheIndexSetLive(PDISK_CACHE_INDEX Index, BOOLEAN Live);
VOID BlorgDiskCacheIndexCleanup(PDISK_CACHE_INDEX Index);

VOID BlorgDiskCacheIndexHold(PDISK_CACHE_INDEX Index);
VOID BlorgDiskCacheIndexRelease(PDISK_CACHE_INDEX Index);

ULONG BlorgDiskCacheIndexPinHeld(PDISK_CACHE_INDEX Index, const DISK_CACHE_KEY* Key, ULONG64 LastBlock, PULONG Slots);
VOID BlorgDiskCacheIndexUnpin(PDISK_CACHE_INDEX Index, const ULONG* Slots, ULONG Count, BOOLEAN Served);

ULONG BlorgDiskCacheIndexPlanRead(PDISK_CACHE_INDEX Index, PULONG Slots, ULONG Count, ULONG Held, ULONG MaxRuns);

DISK_CACHE_ADMIT BlorgDiskCacheIndexReserve(PDISK_CACHE_INDEX Index, const DISK_CACHE_KEY* Key, PULONG Slot);
VOID BlorgDiskCacheIndexCommit(PDISK_CACHE_INDEX Index, ULONG Slot, BOOLEAN Written);

NTSTATUS BlorgDiskCacheInitialize(const UNICODE_STRING* Path, ULONG SizeMb);
VOID BlorgDiskCacheCleanup(VOID);

VOID BlorgDiskCacheNoteFile(PNON_PAGED_NODE Node, const UNICODE_STRING* Path, ULONG64 Size, ULONG64 ModifiedTime, PDISK_CACHE_KEY Key);

typedef VOID DISK_CACHE_READ_COMPLETION(PIRP Irp, NTSTATUS Status, ULONG Valid, ULONG Fetches, BOOLEAN Refetch);
typedef DISK_CACHE_READ_COMPLETION* PDISK_CACHE_READ_COMPLETION;

BOOLEAN BlorgDiskCacheRead(PIRP Irp, const DISK_CACHE_KEY* Key, const UNICODE_STRING* Path, ULONG64 Offset, ULONG Length, ULONG Valid, PULONG Fetches, PDISK_CACHE_READ_COMPLETION Completion);

// Not straight into the reader's pages: Mm's dummy page or the caller can
// change them under the cache's copy.
BOOLEAN BlorgDiskCacheLive(VOID);

BOOLEAN BlorgDiskCacheAdmit(PNON_PAGED_NODE Node, const FILE_BUFFER* FileBuffer, ULONG64 Offset, ULONG Length);
