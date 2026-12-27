#include "..\..\Structs.c"

#define NODE_PIN_PROOF_BUCKETS 4

extern PVOID CbmcWatchedNode;
PLIST_ENTRY CbmcProofBucketList = NULL;
extern volatile int CbmcNodeFreed;

static volatile int PinHeld = 0;
static volatile int Retired = 0;

static PCOMMON_CONTEXT TheNode = NULL;
static UNICODE_STRING ThePath;
static WCHAR ThePathBuffer[4] = { L'\\', L'a', L'.', L'b' };

static void PinningThread(void)
{
    PCOMMON_CONTEXT found = BlorgNodeTableLookupPin(&ThePath);

    if (found)
    {
        PinHeld = 1;

        __CPROVER_assert(Retired == 0,
            "node retired while a lookup still holds its pin");

        __CPROVER_assert(CbmcNodeFreed == 0,
            "node freed while a lookup still holds its pin");

        PinHeld = 0;

        BlorgNodeUnpin(found);
    }
}

static void RetiringThread(void)
{
    if (NodeTableTryRetire(TheNode))
    {
        Retired = 1;

        __CPROVER_assert(PinHeld == 0,
            "retire claimed a node that a lookup was holding pinned");
    }
}

void NodePinHarness(void)
{
    ThePath.Buffer = ThePathBuffer;
    ThePath.Length = sizeof(ThePathBuffer);
    ThePath.MaximumLength = sizeof(ThePathBuffer);

    for (ULONG i = 0; i < NODE_PIN_PROOF_BUCKETS; i++)
    {
        ExInitializePushLock(&NodeTable[i].Lock);
        InitializeListHead(&NodeTable[i].List);
    }

    CbmcProofBucketList = &NodeTable[0].List;

    ExInitializePushLock(&NodeReap.Lock);
    NodeReap.List.Next = NULL;
    NodeReap.Queued = 0;
    NodeReap.ShuttingDown = 0;

    static COMMON_CONTEXT node;

    node.RefCount = 0;
    node.PinCount = 0;
    node.OnReapList = 0;
    node.TableBucketIndex = 0;
    node.FullPath = ThePath;
    node.Header.NodeTypeCode = BLORGFS_FCB_SIGNATURE;

    TheNode = &node;
    CbmcWatchedNode = &node;

    InsertTailList(&NodeTable[0].List, &node.TableLink);

    __CPROVER_ASYNC_1: PinningThread();

    RetiringThread();

#ifdef BLORGFS_PROOF_REACHABILITY_PROBE
    __CPROVER_assert(0, "reachability probe: harness body must be reachable");
#endif
}
