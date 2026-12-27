#include "Driver.h"

#define DISK_CACHE_INDEX_TAG 'iDPB'
#define DISK_CACHE_GOLDEN    0x9E3779B97F4A7C15ull

static ULONG64 DiskCacheIndexMix(const DISK_CACHE_KEY* Key)
{
    ULONG64 hash = Key->File[0];

    hash = (hash ^ Key->File[1]) * DISK_CACHE_GOLDEN;
    hash = (hash ^ Key->Size) * DISK_CACHE_GOLDEN;
    hash = (hash ^ Key->ModifiedTime) * DISK_CACHE_GOLDEN;
    hash = (hash ^ Key->Block) * DISK_CACHE_GOLDEN;

    return hash ^ (hash >> 29);
}

static PULONG DiskCacheIndexHead(PDISK_CACHE_INDEX Index, ULONG64 Mix)
{
    return &Index->Heads[C_CAST(ULONG, Mix >> 32) & Index->HashMask];
}

static ULONG DiskCacheIndexFind(PDISK_CACHE_INDEX Index, const DISK_CACHE_KEY* Key, ULONG64 Mix)
{
    for (ULONG slot = *DiskCacheIndexHead(Index, Mix); DISK_CACHE_NO_SLOT != slot; slot = Index->Slots[slot].Next)
    {
        if (RtlEqualMemory(&Index->Slots[slot].Key, Key, sizeof(DISK_CACHE_KEY)))
        {
            return slot;
        }
    }

    return DISK_CACHE_NO_SLOT;
}

static VOID DiskCacheIndexUnlink(PDISK_CACHE_INDEX Index, ULONG Slot)
{
    PULONG link = DiskCacheIndexHead(Index, DiskCacheIndexMix(&Index->Slots[Slot].Key));

    while (Slot != *link)
    {
        NT_ASSERT(DISK_CACHE_NO_SLOT != *link);
        link = &Index->Slots[*link].Next;
    }

    *link = Index->Slots[Slot].Next;
    Index->Slots[Slot].Next = DISK_CACHE_NO_SLOT;
}

static ULONG DiskCacheIndexVictim(PDISK_CACHE_INDEX Index)
{
    ULONG fallback = DISK_CACHE_NO_SLOT;
    const ULONG reach = min(Index->SlotCount, DISK_CACHE_CLOCK_REACH);

    for (ULONG looked = 0; looked < reach; ++looked)
    {
        const ULONG slot = Index->Hand;
        PDISK_CACHE_SLOT entry = &Index->Slots[slot];

        Index->Hand = (slot + 1 == Index->SlotCount) ? 0 : slot + 1;

        if (0 != entry->Pins)
        {
            continue;
        }

        if (DiskCacheSlotFree != entry->State && entry->Referenced)
        {
            entry->Referenced = FALSE;
            fallback = (DISK_CACHE_NO_SLOT == fallback) ? slot : fallback;
            continue;
        }

        return slot;
    }

    return fallback;
}

NTSTATUS BlorgDiskCacheIndexInitialize(PDISK_CACHE_INDEX Index, ULONG SlotCount)
{
    RtlZeroMemory(Index, sizeof(DISK_CACHE_INDEX));
    KeInitializeSpinLock(&Index->Lock);

    if (0 == SlotCount || SlotCount > (DISK_CACHE_MAX_MB << (20 - DISK_CACHE_BLOCK_SHIFT)))
    {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG heads = 1;

    while (heads < SlotCount)
    {
        heads <<= 1;
    }

    Index->Slots = ExAllocatePoolZero(NonPagedPoolNx, C_CAST(SIZE_T, SlotCount) * sizeof(DISK_CACHE_SLOT), DISK_CACHE_INDEX_TAG);
    Index->Heads = ExAllocatePoolZero(NonPagedPoolNx, C_CAST(SIZE_T, heads) * sizeof(ULONG), DISK_CACHE_INDEX_TAG);
    const ULONG ghostSets = (heads > 1) ? heads / 2 : 1;

    Index->Ghosts = ExAllocatePoolZero(NonPagedPoolNx, C_CAST(SIZE_T, ghostSets) * DISK_CACHE_GHOST_WAYS * sizeof(ULONG64), DISK_CACHE_INDEX_TAG);

    if (!Index->Slots || !Index->Heads || !Index->Ghosts)
    {
        BlorgDiskCacheIndexCleanup(Index);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (ULONG i = 0; i < SlotCount; ++i)
    {
        Index->Slots[i].Next = DISK_CACHE_NO_SLOT;
    }

    for (ULONG i = 0; i < heads; ++i)
    {
        Index->Heads[i] = DISK_CACHE_NO_SLOT;
    }

    Index->SlotCount = SlotCount;
    Index->HashMask = heads - 1;
    Index->GhostMask = ghostSets - 1;

    return STATUS_SUCCESS;
}

VOID BlorgDiskCacheIndexCleanup(PDISK_CACHE_INDEX Index)
{
    if (Index->Slots)
    {
        ExFreePool(Index->Slots);
    }

    if (Index->Heads)
    {
        ExFreePool(Index->Heads);
    }

    if (Index->Ghosts)
    {
        ExFreePool(Index->Ghosts);
    }

    Index->Slots = NULL;
    Index->Heads = NULL;
    Index->Ghosts = NULL;
    Index->SlotCount = 0;
}

ULONG BlorgDiskCacheIndexPinHeld(PDISK_CACHE_INDEX Index, const DISK_CACHE_KEY* Key, ULONG64 LastBlock, PULONG Slots)
{
    DISK_CACHE_KEY key = *Key;
    ULONG pinned = 0;

    KIRQL oldIrql;
    KeAcquireSpinLock(&Index->Lock, &oldIrql);

    for (ULONG i = 0; key.Block <= LastBlock; ++key.Block, ++i)
    {
        const ULONG slot = DiskCacheIndexFind(Index, &key, DiskCacheIndexMix(&key));

        if (DISK_CACHE_NO_SLOT == slot || DiskCacheSlotValid != Index->Slots[slot].State)
        {
            Slots[i] = DISK_CACHE_NO_SLOT;
            continue;
        }

        Index->Slots[slot].Pins++;
        Slots[i] = slot;
        pinned++;
    }

    KeReleaseSpinLock(&Index->Lock, oldIrql);

    return pinned;
}

VOID BlorgDiskCacheIndexUnpin(PDISK_CACHE_INDEX Index, const ULONG* Slots, ULONG Count, BOOLEAN Served)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&Index->Lock, &oldIrql);

    for (ULONG i = 0; i < Count; ++i)
    {
        if (DISK_CACHE_NO_SLOT == Slots[i])
        {
            continue;
        }

        PDISK_CACHE_SLOT entry = &Index->Slots[Slots[i]];

        NT_ASSERT(0 < entry->Pins);
        entry->Pins--;

        if (Served)
        {
            entry->Referenced = TRUE;
        }
    }

    KeReleaseSpinLock(&Index->Lock, oldIrql);
}

ULONG BlorgDiskCacheIndexPlanRead(PDISK_CACHE_INDEX Index, PULONG Slots, ULONG Count, ULONG Held, ULONG MaxRuns)
{
    for (;;)
    {
        ULONG runs = 0;
        ULONG gapStart = 0;
        ULONG gapLength = MAXULONG;

        for (ULONG i = 0; i < Count; ++i)
        {
            if (DISK_CACHE_NO_SLOT != Slots[i] || (0 != i && DISK_CACHE_NO_SLOT == Slots[i - 1]))
            {
                continue;
            }

            if (0 != runs)
            {
                ULONG start = i;

                while (0 < start && DISK_CACHE_NO_SLOT != Slots[start - 1])
                {
                    start--;
                }

                if (i - start < gapLength)
                {
                    gapStart = start;
                    gapLength = i - start;
                }
            }

            runs++;
        }

        if (runs <= MaxRuns)
        {
            return Held;
        }

        BlorgDiskCacheIndexUnpin(Index, &Slots[gapStart], gapLength, FALSE);

        for (ULONG i = gapStart; i < gapStart + gapLength; ++i)
        {
            Slots[i] = DISK_CACHE_NO_SLOT;
        }

        Held -= gapLength;
    }
}

DISK_CACHE_ADMIT BlorgDiskCacheIndexReserve(PDISK_CACHE_INDEX Index, const DISK_CACHE_KEY* Key, PULONG Slot)
{
    const ULONG64 mix = DiskCacheIndexMix(Key);
    const ULONG64 tag = mix | 1;
    DISK_CACHE_ADMIT admit;

    KIRQL oldIrql;
    KeAcquireSpinLock(&Index->Lock, &oldIrql);

    PULONG64 ghosts = &Index->Ghosts[C_CAST(SIZE_T, C_CAST(ULONG, mix) & Index->GhostMask) * DISK_CACHE_GHOST_WAYS];
    ULONG way = 0;

    while (way < DISK_CACHE_GHOST_WAYS && tag != ghosts[way])
    {
        way++;
    }

    if (DISK_CACHE_NO_SLOT != DiskCacheIndexFind(Index, Key, mix))
    {
        admit = DiskCacheHeld;
    }
    else if (DISK_CACHE_GHOST_WAYS == way)
    {
        RtlMoveMemory(&ghosts[1], &ghosts[0], (DISK_CACHE_GHOST_WAYS - 1) * sizeof(ULONG64));
        ghosts[0] = tag;
        admit = DiskCacheFirstMiss;
    }
    else
    {
        const ULONG slot = DiskCacheIndexVictim(Index);

        if (DISK_CACHE_NO_SLOT == slot)
        {
            admit = DiskCacheNoVictim;
        }
        else
        {
            PDISK_CACHE_SLOT entry = &Index->Slots[slot];
            PULONG head = DiskCacheIndexHead(Index, mix);

            if (DiskCacheSlotFree != entry->State)
            {
                DiskCacheIndexUnlink(Index, slot);
            }

            entry->Key = *Key;
            entry->State = DiskCacheSlotFilling;
            entry->Referenced = FALSE;
            entry->Pins = 1;
            entry->Next = *head;
            *head = slot;

            ghosts[way] = 0;
            *Slot = slot;
            admit = DiskCacheReserved;
        }
    }

    KeReleaseSpinLock(&Index->Lock, oldIrql);

    return admit;
}

VOID BlorgDiskCacheIndexCommit(PDISK_CACHE_INDEX Index, ULONG Slot, BOOLEAN Written)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&Index->Lock, &oldIrql);

    PDISK_CACHE_SLOT entry = &Index->Slots[Slot];

    NT_ASSERT(DiskCacheSlotFilling == entry->State);
    NT_ASSERT(0 < entry->Pins);

    if (Written)
    {
        entry->State = DiskCacheSlotValid;
    }
    else
    {
        DiskCacheIndexUnlink(Index, Slot);
        entry->State = DiskCacheSlotFree;
    }

    entry->Pins--;

    KeReleaseSpinLock(&Index->Lock, oldIrql);
}
