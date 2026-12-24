#pragma once

//
// Core on-wire/in-memory structures for directory and file metadata, the
// FCB/DCB/CCB file-context objects and their device extensions, and the
// path-existence cache interface. CHECK_PADDING_* macros statically assert
// that structs below have no hidden compiler-inserted padding.
//

#ifdef PADDING_CHECKS

#include <assert.h>  // For static_assert
#include <stddef.h>  // For offsetof

#define CHECK_PADDING_BETWEEN(STRUCT_NAME, FIELD1, FIELD2)                                                                    \
static_assert(offsetof(STRUCT_NAME, FIELD2) == offsetof(STRUCT_NAME, FIELD1) + sizeof(C_CAST(STRUCT_NAME*, 0)->FIELD1), \
    "Padding detected between " #FIELD1 " and " #FIELD2 " members")

#define CHECK_PADDING_END(STRUCT_NAME, LAST_FIELD)                                                                     \
static_assert(sizeof(STRUCT_NAME) == offsetof(STRUCT_NAME, LAST_FIELD) + sizeof(C_CAST(STRUCT_NAME*, 0)->LAST_FIELD), \
    "Padding detected between " #LAST_FIELD " and end of struct")

#else

#define CHECK_PADDING_BETWEEN(STRUCT_NAME, FIELD1, FIELD2)

#define CHECK_PADDING_END(STRUCT_NAME, LAST_FIELD)

#endif

///////////////////////////////////////////////////////////
/////////// Structures for QueryFile operation ////////////
///////////////////////////////////////////////////////////

// Metadata for a single file/directory entry (size, timestamps, type).
typedef struct _DIRECTORY_ENTRY_METADATA
{
    ULONG64 Size;              // File size in bytes
    ULONG64 CreationTime;      // Creation time, NT FILETIME
    ULONG64 LastAccessedTime;  // Last access time, NT FILETIME
    ULONG64 LastModifiedTime;  // Last write time, NT FILETIME
    BOOLEAN IsDirectory;       // Nonzero if this entry is a directory
    BOOLEAN NoStore;           // Server marked the answer Cache-Control: no-store; never cached
    UCHAR   Reserved[6];       // Pad to 8-byte alignment
} DIRECTORY_ENTRY_METADATA, * PDIRECTORY_ENTRY_METADATA;

CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, Size, CreationTime);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, LastModifiedTime, IsDirectory);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, IsDirectory, NoStore);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, NoStore, Reserved);
CHECK_PADDING_END(DIRECTORY_ENTRY_METADATA, Reserved);

//
//  What a reader saw of the cache before it went to look something up: the
//  invalidation sequence and the time. Every insert of a result read from
//  somewhere else carries the ticket taken before that read -- before the
//  request, or for a cached listing before the fetch behind it -- and is
//  refused if any invalidation ran in between (see the protocol note above
//  BlorgPathCacheTakeTicket). That is what stops a request issued before a
//  change from re-caching what the change just invalidated, with no TTL
//  left to correct it once one exists.
//  A NULL ticket inserts unconditionally, for state that was not read from
//  anywhere (tests, and nothing else).
//
typedef struct _PATH_CACHE_TICKET
{
    LONG64  Sequence;  // PathCache invalidation sequence when taken
    ULONG64 IssueTime; // KeQueryInterruptTime when taken
} PATH_CACHE_TICKET, * PPATH_CACHE_TICKET;

CHECK_PADDING_BETWEEN(PATH_CACHE_TICKET, Sequence, IssueTime);
CHECK_PADDING_END(PATH_CACHE_TICKET, IssueTime);

//
//  What a create's network lookup hands the create's next pass
//  (CreateComplete in Create.c): the metadata, and the ticket it was read
//  under, which stamps an FCB the pass inserts or refreshes unless the
//  server marked the answer no-store.
//
typedef struct _CREATE_NET_RESULT
{
    PATH_CACHE_TICKET        Ticket;
    DIRECTORY_ENTRY_METADATA Meta;
} CREATE_NET_RESULT, * PCREATE_NET_RESULT;

CHECK_PADDING_BETWEEN(CREATE_NET_RESULT, Ticket, Meta);
CHECK_PADDING_END(CREATE_NET_RESULT, Meta);

///////////////////////////////////////////////////////////
//////// Structures for ListDirectory operation ///////////
///////////////////////////////////////////////////////////

// Most characters a listed name takes, its NUL included.
#define MAX_NAME_LEN 260

// A single file entry in a directory listing.
typedef struct _DIRECTORY_FILE_METADATA
{
    ULONG64 Size;              // File size in bytes
    ULONG64 CreationTime;      // Creation time, NT FILETIME
    ULONG64 LastAccessedTime;  // Last access time, NT FILETIME
    ULONG64 LastModifiedTime;  // Last write time, NT FILETIME
    SIZE_T  NameLength;        // Length of Name in characters
    PWCH    Name;              // File name, NUL-terminated, in the listing's own block
} DIRECTORY_FILE_METADATA, * PDIRECTORY_FILE_METADATA;

CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, Size, CreationTime);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, LastModifiedTime, NameLength);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, NameLength, Name);
CHECK_PADDING_END(DIRECTORY_FILE_METADATA, Name);

// A single subdirectory entry in a directory listing.
typedef struct _DIRECTORY_SUBDIR_METADATA
{
    ULONG64 CreationTime;      // Creation time, NT FILETIME
    ULONG64 LastAccessedTime;  // Last access time, NT FILETIME
    ULONG64 LastModifiedTime;  // Last write time, NT FILETIME
    SIZE_T  NameLength;        // Length of Name in characters
    PWCH    Name;              // Directory name, NUL-terminated, in the listing's own block
} DIRECTORY_SUBDIR_METADATA, * PDIRECTORY_SUBDIR_METADATA;

CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, LastModifiedTime, NameLength);
CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, NameLength, Name);
CHECK_PADDING_END(DIRECTORY_SUBDIR_METADATA, Name);

//
// Header for a variable-length block holding a directory's listing: the
// file entries, then the subdirectory entries, then the name index, then
// the names the entries point at, laid out by BlorgAllocateDirectoryInfo
// (DirInfo.c). The index is IndexMask + 1 chain heads and one link per
// entry, each the position of the next entry in the chain plus one, zero
// ending it; files come first in those positions, subdirectories after.
//
// A listing is an immutable snapshot once deserialized, shared by the
// listing cache (PathCache.c) and by every handle enumerating it
// (CCB.Entries), and freed by whichever drops the last reference
// (BlorgReleaseDirectoryInfo). It is never edited in place: a newer listing
// of the same directory is a new snapshot, so an enumeration in progress
// keeps the one it started with.
//
// The one field set after deserialization is Descendants, and only before
// the snapshot is shared: a subtree answer arrives with the listings beneath
// it attached, and DirCtrlPublish takes them off before publishing any.
//
typedef struct _DIRECTORY_INFO
{
    SIZE_T FilesOffset;   // Offset from start of this struct to first file entry
    SIZE_T SubDirsOffset; // Offset from start of this struct to first subdir entry
    SIZE_T IndexOffset;   // Offset from start of this struct to the name index
    SIZE_T NamesOffset;   // Offset from start of this struct to the first name
    SIZE_T FileCount;     // Number of DIRECTORY_FILE_METADATA entries
    SIZE_T SubDirCount;   // Number of DIRECTORY_SUBDIR_METADATA entries
    SIZE_T Bytes;         // Size of the whole block, which the listing cache charges
    struct _DIRECTORY_DESCENDANT* Descendants; // Subtree answer only, until DirCtrlPublish takes it
    SIZE_T DescendantCount; // Number of entries in Descendants
    LONG   RefCount;      // Interlocked: holders on different threads release independently
    ULONG  IndexMask;     // The index has a power of two chains
    BOOLEAN NoStore;      // Server marked the answer Cache-Control: no-store; never cached
    UCHAR  Reserved[7];   // explicit tail padding
} DIRECTORY_INFO, * PDIRECTORY_INFO;

CHECK_PADDING_BETWEEN(DIRECTORY_INFO, FilesOffset, SubDirsOffset);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, SubDirsOffset, IndexOffset);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, IndexOffset, NamesOffset);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, NamesOffset, FileCount);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, FileCount, SubDirCount);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, SubDirCount, Bytes);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, Bytes, Descendants);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, Descendants, DescendantCount);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, DescendantCount, RefCount);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, RefCount, IndexMask);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, IndexMask, NoStore);
CHECK_PADDING_BETWEEN(DIRECTORY_INFO, NoStore, Reserved);
CHECK_PADDING_END(DIRECTORY_INFO, Reserved);

//
// One listing beneath the directory a subtree answer was asked for: the
// listing of subdirectory SubDir of listing Parent, where 0 is the listing
// asked for and k is the k'th descendant (metadata_flatbuffer.fbs,
// Descendant). Parent always precedes its children.
//
typedef struct _DIRECTORY_DESCENDANT
{
    PDIRECTORY_INFO Listing; // one reference, owned by the array
    ULONG Parent;
    ULONG SubDir;
} DIRECTORY_DESCENDANT, * PDIRECTORY_DESCENDANT;

CHECK_PADDING_BETWEEN(DIRECTORY_DESCENDANT, Listing, Parent);
CHECK_PADDING_BETWEEN(DIRECTORY_DESCENDANT, Parent, SubDir);
CHECK_PADDING_END(DIRECTORY_DESCENDANT, SubDir);

VOID BlorgReferenceDirectoryInfo(PDIRECTORY_INFO DirInfo);
VOID BlorgReleaseDirectoryInfo(PDIRECTORY_INFO DirInfo);

//
// Builds a listing (DIRECTORY_INFO). Allocate sizes one zeroed PagedPool
// block for FileCount files, SubDirCount subdirectories and NameBytes of
// names, terminators included, holding one reference, or returns NULL. The
// caller fills every entry, pointing its Name into the block from
// NamesOffset on, then Index chains each into the name index, through
// which Find looks a name up: the first entry, files before
// subdirectories, whose name equals Name case-insensitively, as *Entry
// counting files first. GetEntryName gives the name of an entry so counted,
// aliasing the listing. PASSIVE_LEVEL.
//
PDIRECTORY_INFO BlorgAllocateDirectoryInfo(SIZE_T FileCount, SIZE_T SubDirCount, SIZE_T NameBytes);
VOID BlorgIndexDirectoryInfo(PDIRECTORY_INFO DirInfo);
VOID BlorgGetDirectoryEntryName(PDIRECTORY_INFO DirInfo, SIZE_T Entry, PUNICODE_STRING Name);
BOOLEAN BlorgFindDirectoryEntry(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name, PSIZE_T Entry);
PDIRECTORY_DESCENDANT BlorgTakeDescendants(PDIRECTORY_INFO DirInfo, PSIZE_T Count);
VOID BlorgReleaseDescendants(PDIRECTORY_DESCENDANT Descendants, SIZE_T Count);

//
// Returns a pointer to the Index'th subdirectory entry packed after this
// DIRECTORY_INFO, or NULL if Index is out of range.
//
inline PDIRECTORY_SUBDIR_METADATA BlorgGetSubDirEntry(PDIRECTORY_INFO DirInfo, SIZE_T Index)
{
    if (Index >= DirInfo->SubDirCount)
    {
        return NULL;
    }

    return C_CAST(PDIRECTORY_SUBDIR_METADATA,
        C_CAST(PUCHAR, DirInfo) +
        DirInfo->SubDirsOffset +
        (Index * sizeof(DIRECTORY_SUBDIR_METADATA))
        );
}

//
// Returns a pointer to the Index'th file entry packed after this
// DIRECTORY_INFO, or NULL if Index is out of range.
//
inline PDIRECTORY_FILE_METADATA BlorgGetFileEntry(PDIRECTORY_INFO DirInfo, SIZE_T Index)
{
    if (Index >= DirInfo->FileCount)
    {
        return NULL;
    }

    return C_CAST(PDIRECTORY_FILE_METADATA,
        C_CAST(PUCHAR, DirInfo) +
        DirInfo->FilesOffset +
        (Index * sizeof(DIRECTORY_FILE_METADATA))
        );
}

/////////////////////////////////////////////
/////// Structures for Read operation ///////
/////////////////////////////////////////////

//
// Holds file data read from the backend (or, for zero-copy MDL reads, just
// the transferred byte count with BodyBuffer/BaseAddress left NULL).
//
typedef struct _FILE_BUFFER
{
    PCHAR BodyBuffer;      // Allocated buffer backing the read, or NULL
    SIZE_T BodyBufferSize; // Size of BodyBuffer in bytes
    PCHAR BaseAddress;     // Start of the requested data within BodyBuffer, or NULL
    ULONG64 VersionSize;   // File size the response's entity tag names, when HasVersion
    ULONG64 VersionTime;   // Modification time it names, in the ticks a listing reports
    BOOLEAN HasVersion;    // The response named the version its bytes belong to
    UCHAR Reserved[7];     // explicit tail padding
} FILE_BUFFER, * PFILE_BUFFER;

CHECK_PADDING_BETWEEN(FILE_BUFFER, BodyBuffer, BodyBufferSize);
CHECK_PADDING_BETWEEN(FILE_BUFFER, BodyBufferSize, BaseAddress);
CHECK_PADDING_BETWEEN(FILE_BUFFER, BaseAddress, VersionSize);
CHECK_PADDING_BETWEEN(FILE_BUFFER, VersionSize, VersionTime);
CHECK_PADDING_BETWEEN(FILE_BUFFER, VersionTime, HasVersion);
CHECK_PADDING_BETWEEN(FILE_BUFFER, HasVersion, Reserved);
CHECK_PADDING_END(FILE_BUFFER, Reserved);

/////////////////////////////////////////////
////// Structures for the change feed ///////
/////////////////////////////////////////////

//
// What happened to one path, as the server's change feed reports it:
// changed in place, or came into or went out of existence. A rename is
// reported as its old path removed and its new one created.
//
typedef enum _CHANGE_KIND
{
    ChangeModified = 0,
    ChangeCreated,
    ChangeRemoved
} CHANGE_KIND;

// One changed path, spelled the way the volume names it ("\dir\file").
typedef struct _CHANGE_ENTRY
{
    UNICODE_STRING Path;        // points into the owning batch's allocation
    CHANGE_KIND    Kind;        // what happened to Path
    UCHAR          Reserved[4]; // explicit tail padding
} CHANGE_ENTRY, * PCHANGE_ENTRY;

CHECK_PADDING_BETWEEN(CHANGE_ENTRY, Path, Kind);
CHECK_PADDING_BETWEEN(CHANGE_ENTRY, Kind, Reserved);
CHECK_PADDING_END(CHANGE_ENTRY, Reserved);

//
// Most entries one batch is delivered with. A batch naming more arrives as
// a reset with none: past this many, dropping the whole cache costs less
// than dropping each path.
//
#define CHANGE_BATCH_MAX_ENTRIES 4096u

//
// Most path text, in UTF-8 bytes across every entry, one batch is
// delivered with; past it, likewise a reset. Bounds the allocation a batch
// can cost to about twice this, where the response size alone would allow
// a hundred times more.
//
#define CHANGE_BATCH_MAX_PATH_BYTES (1024u * 1024u)

//
// One answer from the change feed (Client.c, BlorgHttpGetChanges). One
// PagedPool allocation holding this header, Entries and every path's
// characters; freed with BlorgFreeChangeBatch.
//
// Reset means the server could not say precisely what changed since the
// generation asked about -- it restarted, the client fell behind what it
// retains, or its watcher lost events -- and the client must drop
// everything it caches. Generation is what to ask from next either way.
//
typedef struct _CHANGE_BATCH
{
    ULONG64       Epoch;       // the server process that answered
    ULONG64       Generation;  // the generation this batch brings the client up to
    PCHANGE_ENTRY Entries;     // Count entries, inside this allocation
    SIZE_T        Count;       // entries in Entries
    BOOLEAN       Reset;       // drop everything; Entries is empty
    UCHAR         Reserved[7]; // explicit tail padding
} CHANGE_BATCH, * PCHANGE_BATCH;

CHECK_PADDING_BETWEEN(CHANGE_BATCH, Epoch, Generation);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Generation, Entries);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Entries, Count);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Count, Reset);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Reset, Reserved);
CHECK_PADDING_END(CHANGE_BATCH, Reserved);

/////////////////////////////////////////////
///////FILE CONTEXT SECTION//////////////////
/////////////////////////////////////////////

// 0x8000 - 0xBFFF  reserved for 3rd party file systems
#define BLORGFS_FCB_SIGNATURE 0x8008
#define BLORGFS_DCB_SIGNATURE 0xB00B
#define BLORGFS_ROOT_DCB_SIGNATURE 0xBEEF
#define BLORGFS_VCB_SIGNATURE 0xB055
#define BLORGFS_CCB_SIGNATURE 0xBE55

#define GET_NODE_TYPE(Nodeptr) (*(C_CAST(USHORT*, Nodeptr)))

//
// Non-paged portion of a file/directory node: cache/MM section pointers and
// the synchronization objects FSRTL_ADVANCED_FCB_HEADER requires to live in
// non-paged memory.
//
typedef struct _NON_PAGED_NODE
{
    //
    // Set by MM/Cache Manager; the file object's SectionObject field points
    // here once the filesystem wires it up on open/create.
    //
    SECTION_OBJECT_POINTERS SectionObjectPointers;
    FAST_MUTEX HdrFastMutex;         // Header synchronization (FastMutex variant)
    ERESOURCE  HdrResource;          // Header synchronization (Resource variant)
    ERESOURCE  HdrPagingIoResource;  // Serializes paging I/O against the header

    //
    // This file's place on the shared link (Read.c, ReadFair): the virtual
    // finish tag of its last fetch admitted, and how many of its fetches
    // are in flight. Here rather than on the FCB because they are only
    // touched under ReadFair's spin lock, the count from a fetch
    // completion at DISPATCH_LEVEL, and the FCB is paged.
    //
    ULONG64 ReadFinishTag;
    ULONG   ReadFetchesInFlight;
    UCHAR   Reserved[4];             // Pad to 8-byte alignment

    //
    // Its demand reads held for the fetch limit, in arrival order, and its
    // place among the files that have any. Under the same lock.
    //
    LIST_ENTRY ReadWaiting;
    LIST_ENTRY ReadWaitingLink;      // Linked while ReadWaiting is not empty

    //
    // What this file's blocks are stored under in the disk cache
    // (DiskCache.c): two hashes of its path, and the version its FCB last
    // named when a read was issued. Here so a fetch completion at
    // DISPATCH_LEVEL can key what it admits. Written at PASSIVE_LEVEL by
    // BlorgDiskCacheNoteFile; DiskCacheFile[0] is zero until both hashes
    // are set.
    //
    ULONG64 DiskCacheFile[2];
    ULONG64 DiskCacheSize;
    ULONG64 DiskCacheModifiedTime;

    //
    // What every fetch of this file's data starts its request with
    // (BlorgHttpBuildFileRequest), built by its first non-cached read and
    // NULL until then. Here so a fetch can be made at DISPATCH_LEVEL.
    //
    PCHAR FileRequest;
} NON_PAGED_NODE, * PNON_PAGED_NODE;

CHECK_PADDING_BETWEEN(NON_PAGED_NODE, SectionObjectPointers, HdrFastMutex);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, HdrFastMutex, HdrResource);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, HdrResource, HdrPagingIoResource);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, HdrPagingIoResource, ReadFinishTag);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, ReadFinishTag, ReadFetchesInFlight);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, ReadFetchesInFlight, Reserved);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, Reserved, ReadWaiting);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, ReadWaiting, ReadWaitingLink);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, ReadWaitingLink, DiskCacheFile);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, DiskCacheFile, DiskCacheSize);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, DiskCacheSize, DiskCacheModifiedTime);
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, DiskCacheModifiedTime, FileRequest);
CHECK_PADDING_END(NON_PAGED_NODE, FileRequest);

//
// Fields shared by every file-context node (FCB/DCB); embedded as the first
// member of both via DUMMYSTRUCTNAME so a COMMON_CONTEXT* aliases either.
//
typedef struct _COMMON_CONTEXT
{
    FSRTL_ADVANCED_FCB_HEADER Header; // Cache Manager / FsRtl header
    PNON_PAGED_NODE NonPaged;         // Non-paged sync objects for Header

    LIST_ENTRY Links;      // Linkage in the parent DCB's ChildrenList

    //
    // Node-table bucket linkage - Flink == NULL means the node
    // is unpublished: unreachable by the lock-free open path, so it can
    // carry no pins and may be freed inline under the VCB resource.
    // Linked/unlinked only under the owning bucket's push lock exclusive.
    //
    LIST_ENTRY TableLink;

    //
    // Deferred-reap list linkage, owned by the reap worker while
    // OnReapList != 0. A node is pushed at most once at a time: the
    // OnReapList claim (interlocked 0 -> 1) gates every push.
    //
    SINGLE_LIST_ENTRY ReapLink;

    UNICODE_STRING  FullPath; // Full path of this node

    PDEVICE_OBJECT VolumeDeviceObject; // Owning volume device object

    struct _DCB* ParentDcb; // Parent directory, or NULL for the root

    struct _COMMON_CONTEXT* ChildNext; // Next node in its child index chain (Structs.c), under the VCB resource exclusive

    SHARE_ACCESS ShareAccess; // Share access state for open handles

    //
    // Transient references from the lock-free open path: taken under the
    // node's bucket push lock by BlorgNodeTableLookupPin, dropped by
    // BlorgNodeUnpin. A nonzero pin count blocks retirement; it never
    // affects share-access/oplock first-open semantics (that is RefCount).
    //
    LONG PinCount;

    ULONG64 CreationTime;     // Creation time, NT FILETIME
    ULONG64 LastAccessedTime; // Last access time, NT FILETIME
    ULONG64 LastModifiedTime; // Last write time, NT FILETIME

    LONG64 RefCount; // Open-handle count, updated via Interlocked ops

    LONG OnReapList; // Interlocked claim: nonzero while queued for the reap worker

    //
    // Node-table bucket index for FullPath, stamped once at node creation
    // (BlorgCreateFCB/BlorgCreateDCB) and immutable after, like FullPath
    // itself. Lets the hot count-drop paths (BlorgNodeUnpin/
    // BlorgNodeDereference), publish, retire, and the reap worker index
    // their bucket directly instead of re-hashing the full path on every
    // drop. Occupies what was the struct's 8-byte tail-alignment pad.
    //
    ULONG TableBucketIndex;
} COMMON_CONTEXT, * PCOMMON_CONTEXT;

CHECK_PADDING_BETWEEN(COMMON_CONTEXT, Header, NonPaged);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, NonPaged, Links);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, Links, TableLink);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, TableLink, ReapLink);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, ReapLink, FullPath);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, FullPath, VolumeDeviceObject);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, VolumeDeviceObject, ParentDcb);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, ParentDcb, ChildNext);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, ChildNext, ShareAccess);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, ShareAccess, PinCount);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, PinCount, CreationTime);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, LastModifiedTime, RefCount);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, RefCount, OnReapList);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, OnReapList, TableBucketIndex);
CHECK_PADDING_END(COMMON_CONTEXT, TableBucketIndex);

//
// One concurrent reader position on a file: where its last read ended and
// how many contiguous reads in a row it has issued. An FCB carries a small
// fixed array of these so interleaved readers (two streams on one file)
// each keep their own streak instead of resetting a single shared one --
// see ReadClaimStream (Read.c) for the claim/replace policy.
//
// They feed the ReadsSequential statistic, and the run length that decides
// whether the read-ahead granule may grow (ReadAdaptGranularity).
//
typedef struct _READ_STREAM_TRACKER
{
    ULONG64 End;    // End offset of this stream's last read
    ULONG64 Streak; // Consecutive contiguous reads observed
} READ_STREAM_TRACKER;

CHECK_PADDING_BETWEEN(READ_STREAM_TRACKER, End, Streak);
CHECK_PADDING_END(READ_STREAM_TRACKER, Streak);

//
// Sized so the whole tracker array is a single cache line: the per-read
// scan in ReadClaimStream touches exactly one line whichever tracker it
// lands on.
//
#define READ_STREAM_TRACKER_COUNT 4

//
// Per-file context node. Extends COMMON_CONTEXT with file locking and
// read-pattern tracking.
//
typedef struct _FCB BLORGFS_COMMON_CONTEXT_BASE
{
    BLORGFS_COMMON_CONTEXT_MEMBER
    FILE_LOCK       FileLock;       // Byte-range lock state
    PVOID           LazyWriteThread;// Thread performing lazy write, if any

    //
    // When the size and times above were read from the server, judged by
    // the path cache's rule (BlorgPathCacheTicketCurrent): no invalidation
    // since, and younger than the cache's lifetime. Stamped by the open
    // that inserted this FCB, before publishing it, or that refreshed it,
    // or found the refresh blocked, under the FCB resource. Zero is never
    // current. See CreateFcbIsCurrent and CreateFcbRefresh (Create.c).
    //
    PATH_CACHE_TICKET MetaTicket;

    //
    // Read-pattern trackers, touched only at PASSIVE_LEVEL from the
    // paging-read dispatch path. A read starting where a tracker's last
    // read ended extends that tracker's streak; anything else claims the
    // coldest tracker for a new or seeked stream. Concurrent readers race
    // these plain fields harmlessly -- a lost update costs detection
    // accuracy, never correctness, which is why they carry no lock.
    //
    READ_STREAM_TRACKER Streams[READ_STREAM_TRACKER_COUNT]; // Per-stream sequentiality state

    //
    // Adaptive read-ahead window, and why it lives on the FCB while the
    // granule it decides lives on each handle's CCB.
    //
    // Cc splits this finer than it first appears. The shared cache map and
    // the section live on SECTION_OBJECT_POINTERS, which is per FCB, but
    // read-ahead state -- including the mask CcSetReadAheadGranularity
    // writes -- lives in FILE_OBJECT.PrivateCacheMap, which is per handle.
    // That is how Cc runs independent sequential detection for two handles
    // reading one file at different offsets.
    //
    // The window stays here, and the deciding reason is the shrink rule
    // rather than the growth one. Read-ahead issued for one handle fills
    // the shared cache, and a second handle consumes those pages with no
    // paging read at all, so fetched-against-consumed is only coherent
    // where the cache is shared: split per handle, the first reader looks
    // wasteful and the second looks free. Amplification is what the shrink
    // rule exists to catch, and moving it per handle would make it worse.
    //
    // The granule and the run of agreeing votes are the handle's
    // (CCB.ReadAheadGranularity), because what Cc acts on is the mask of
    // the file object it was told on. On the FCB, a second handle's first
    // read reset the file's granule to the starting value, and the first
    // handle's next vote then doubled or halved that rather than its own:
    // a copy grown to 2 MB was told 256 KB, and a shrink voted on a handle
    // still at the starting granule raised it. Each window is now judged
    // against, and moves, the granule of the handle whose read closed it.
    // A new handle still starts the window afresh, which costs the others
    // at most one delayed vote.
    //
    // Windowed rather than cumulative: the counters reset at every
    // evaluation so the policy tracks what a reader is doing now, not what
    // it averaged since open. A player that seeks from streaming into
    // picking has to be able to change the answer.
    //
    // Unlocked for the same reason the trackers above are: concurrent
    // readers can lose an increment, which costs a delayed adaptation and
    // never correctness.
    //
    // Ordered widest-first so no ULONG sits before a ULONG64 and
    // introduces implicit padding.
    ULONG64 ReadAheadFetchedBytes;  // Paging bytes fetched this window
    ULONG64 ReadAheadConsumedBytes; // Bytes the application asked for this window

    //
    // When the last application-visible read on this file completed, so the
    // next one's arrival can be charged the gap. Zero until the first read
    // finishes, which is why the first read on a file records no idle
    // sample rather than one measured from an unrelated origin.
    //
    LONG64  ReadIdleLastEndQpc;

    //
    // This window's split between the consumer not asking and the driver
    // serving, in performance-counter ticks. Kept as ticks rather than
    // microseconds because only their ratio is ever read, and the ratio is
    // the same in either unit.
    //
    // Reset with the byte counters at every evaluation, for the same
    // reason: the policy acts on what a reader is doing now.
    //
    ULONG64 ReadIdleTicks;
    ULONG64 ReadBusyTicks;

    //
    // Largest paging read Cc has issued on this file during the current
    // window, which is how far it is willing to honour the granule.
    //
    // Cc does not read ahead in whatever size it is told. Measured, it caps
    // around 1.1 MB however high the granularity goes: the fetch count for
    // one 465 MB file was 418, 413, 421 and 412 at ceilings of 2, 4, 8 and
    // 16 MB. Growth past that point changes nothing it can act on, and this
    // is what lets the policy notice.
    //
    ULONG   ReadMaxPagingBytes;

    //
    // Which tracker the last read on this file matched, so the growth rule
    // can ask what THIS stream is doing rather than what any stream on the
    // file has ever done.
    //
    // The distinction is a defect's worth. Taking the maximum streak across
    // trackers meant a sequential phase left a high streak behind that
    // ReadClaimStream could never evict -- it replaces the COLDEST, and the
    // stale one is the hottest -- so a reader that turned bursty still
    // measured as sequential indefinitely.
    //
    // Decaying the streaks instead would have broken growth: at the
    // starting granule a window holds about four reads, so a decayed streak
    // could never reach the sixteen that growth requires. Naming the
    // current stream costs one ULONG, needs no decay, and reacts on the
    // first read of a new pattern.
    //
    ULONG   ReadLastStreamIndex;

    //
    // Handles open on this file that have not been cleaned up: raised by a
    // successful open and lowered by its cleanup, both under the FCB
    // resource, which FsCtrlUser reads it under too. It is the open count
    // an exclusive oplock grant is judged by, as fastfat's UncleanCount is.
    // RefCount is not that count: it drops at close, and the file object
    // Cc keeps for its cache map is cleaned up long before it is closed, so
    // after one cached read RefCount stayed at one with no handle open and
    // the next opener could not have a batch or RWH oplock.
    //
    ULONG   UncleanCount;
    UCHAR   Reserved[4];             // Pad to 8-byte alignment
} FCB, * PFCB;

CHECK_PADDING_BETWEEN(FCB, Header, NonPaged);
CHECK_PADDING_BETWEEN(FCB, NonPaged, Links);
CHECK_PADDING_BETWEEN(FCB, Links, TableLink);
CHECK_PADDING_BETWEEN(FCB, TableLink, ReapLink);
CHECK_PADDING_BETWEEN(FCB, ReapLink, FullPath);
CHECK_PADDING_BETWEEN(FCB, FullPath, VolumeDeviceObject);
CHECK_PADDING_BETWEEN(FCB, VolumeDeviceObject, ParentDcb);
CHECK_PADDING_BETWEEN(FCB, ParentDcb, ChildNext);
CHECK_PADDING_BETWEEN(FCB, ChildNext, ShareAccess);
CHECK_PADDING_BETWEEN(FCB, ShareAccess, PinCount);
CHECK_PADDING_BETWEEN(FCB, PinCount, CreationTime);
CHECK_PADDING_BETWEEN(FCB, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(FCB, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(FCB, LastModifiedTime, RefCount);
CHECK_PADDING_BETWEEN(FCB, RefCount, OnReapList);
CHECK_PADDING_BETWEEN(FCB, OnReapList, TableBucketIndex);
CHECK_PADDING_BETWEEN(FCB, TableBucketIndex, FileLock);
CHECK_PADDING_BETWEEN(FCB, FileLock, LazyWriteThread);
CHECK_PADDING_BETWEEN(FCB, LazyWriteThread, MetaTicket);
CHECK_PADDING_BETWEEN(FCB, MetaTicket, Streams);
CHECK_PADDING_BETWEEN(FCB, Streams, ReadAheadFetchedBytes);
CHECK_PADDING_BETWEEN(FCB, ReadAheadFetchedBytes, ReadAheadConsumedBytes);
CHECK_PADDING_BETWEEN(FCB, ReadAheadConsumedBytes, ReadIdleLastEndQpc);
CHECK_PADDING_BETWEEN(FCB, ReadIdleLastEndQpc, ReadIdleTicks);
CHECK_PADDING_BETWEEN(FCB, ReadIdleTicks, ReadBusyTicks);
CHECK_PADDING_BETWEEN(FCB, ReadBusyTicks, ReadMaxPagingBytes);
CHECK_PADDING_BETWEEN(FCB, ReadMaxPagingBytes, ReadLastStreamIndex);
CHECK_PADDING_BETWEEN(FCB, ReadLastStreamIndex, UncleanCount);
CHECK_PADDING_BETWEEN(FCB, UncleanCount, Reserved);
CHECK_PADDING_END(FCB, Reserved);

//
// Per-directory context node. Extends COMMON_CONTEXT with child linkage.
// The directory's listing is not held here: it lives in the listing cache
// (PathCache.c) keyed by path, so it outlives the DCB, and each handle
// holds its own snapshot in CCB.Entries.
//
typedef struct _DCB BLORGFS_COMMON_CONTEXT_BASE
{
    BLORGFS_COMMON_CONTEXT_MEMBER
    LIST_ENTRY ChildrenList; // Head of this directory's child node list
} DCB, * PDCB;

CHECK_PADDING_BETWEEN(DCB, Header, NonPaged);
CHECK_PADDING_BETWEEN(DCB, NonPaged, Links);
CHECK_PADDING_BETWEEN(DCB, Links, TableLink);
CHECK_PADDING_BETWEEN(DCB, TableLink, ReapLink);
CHECK_PADDING_BETWEEN(DCB, ReapLink, FullPath);
CHECK_PADDING_BETWEEN(DCB, FullPath, VolumeDeviceObject);
CHECK_PADDING_BETWEEN(DCB, VolumeDeviceObject, ParentDcb);
CHECK_PADDING_BETWEEN(DCB, ParentDcb, ChildNext);
CHECK_PADDING_BETWEEN(DCB, ChildNext, ShareAccess);
CHECK_PADDING_BETWEEN(DCB, ShareAccess, PinCount);
CHECK_PADDING_BETWEEN(DCB, PinCount, CreationTime);
CHECK_PADDING_BETWEEN(DCB, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DCB, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DCB, LastModifiedTime, RefCount);
CHECK_PADDING_BETWEEN(DCB, RefCount, OnReapList);
CHECK_PADDING_BETWEEN(DCB, OnReapList, TableBucketIndex);
CHECK_PADDING_BETWEEN(DCB, TableBucketIndex, ChildrenList);
CHECK_PADDING_END(DCB, ChildrenList);

//
// Per-handle context. A directory handle keeps its search here; a file
// handle keeps the read-ahead granule Cc was told on its file object, and
// the votes toward moving it (see the FCB's read-ahead window, and
// ReadAdaptGranularity in Read.c).
//
typedef struct _CCB
{
    ULONG NodeTypeCode;   // Node type identifier
    ULONG NodeByteSize;   // sizeof(CCB)
    ULONGLONG Flags;      // CCB_FLAG_* bits
    UINT64 CurrentIndex;  // Next entry index to return for this handle
    UNICODE_STRING SearchPattern; // Wildcard/name filter for this search
    PDIRECTORY_INFO Entries;      // This handle's listing snapshot: one reference, released on restart or close
    ULONG ReadAheadGranularity;   // What Cc was last told on this file object, 0 = never set

    //
    // Consecutive windows voting the same way on this handle's granule:
    // positive to shrink, negative to grow, zero when the last window was
    // undecided. The policy acts only on agreement, because a single
    // window's ratio is not evidence. Read-ahead runs ahead of consumption
    // by construction, so within one window fetched can exceed consumed
    // even in a steady state that averages 1.0 -- which made a one-window
    // policy flap 170 times on a sequential read whose pattern never
    // changed.
    //
    LONG ReadAheadAgreement;

    EX_RUNDOWN_REF CacheMapRundown; // Held by each use of the handle's cache map, waited for by cleanup (Read.c)
} CCB, * PCCB;

#define CCB_FLAG_MATCH_ALL 0x0001

CHECK_PADDING_BETWEEN(CCB, NodeTypeCode, NodeByteSize);
CHECK_PADDING_BETWEEN(CCB, NodeByteSize, Flags);
CHECK_PADDING_BETWEEN(CCB, Flags, CurrentIndex);
CHECK_PADDING_BETWEEN(CCB, CurrentIndex, SearchPattern);
CHECK_PADDING_BETWEEN(CCB, SearchPattern, Entries);
CHECK_PADDING_BETWEEN(CCB, Entries, ReadAheadGranularity);
CHECK_PADDING_BETWEEN(CCB, ReadAheadGranularity, ReadAheadAgreement);
CHECK_PADDING_BETWEEN(CCB, ReadAheadAgreement, CacheMapRundown);
CHECK_PADDING_END(CCB, CacheMapRundown);

typedef PFCB PVCB;

//
// All three set their out-pointer to NULL on entry and assign it only on
// the success return, so a caller that checked the status has a non-NULL
// node without re-testing. Stated in SAL rather than left to the comment:
// the walk in BlorgInsertByPath descends into a freshly created DCB with no
// further NULL check, and PREfast can only take that as proven from the
// annotation.
//
_Success_(return >= 0)
NTSTATUS BlorgCreateFCB(_Outptr_result_nullonfailure_ FCB** Fcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject, ULONGLONG Size);

_Success_(return >= 0)
NTSTATUS BlorgCreateDCB(_Outptr_result_nullonfailure_ DCB** Dcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject);

_Success_(return >= 0)
NTSTATUS BlorgCreateCCB(_Outptr_result_nullonfailure_ CCB** Ccb, const DEVICE_OBJECT* VolumeDeviceObject);
VOID BlorgFreeFileContext(PVOID Context, const DEVICE_OBJECT* VolumeDeviceObject);
VOID BlorgReapEmptyAncestorDcbs(PDCB Dcb, const DEVICE_OBJECT* VolumeDeviceObject);

ULONG BlorgHashPath(const UNICODE_STRING* Path);

//
// The child index (Structs.c), which BlorgSearchByPath and BlorgInsertByPath
// resolve each path component through: Name under Parent is chained in
// bucket BlorgNodeChildBucket. BlorgHashPath folds case as the component
// compare does, so a component equal to a child's last one lands in that
// child's bucket.
//
#define NODE_CHILD_BUCKET_BITS 12u
#define NODE_CHILD_BUCKETS     (1u << NODE_CHILD_BUCKET_BITS)

inline ULONG BlorgNodeChildBucket(const DCB* Parent, const UNICODE_STRING* Name)
{
    const ULONG parent = C_CAST(ULONG, C_CAST(ULONG_PTR, Parent) >> 4);

    return ((BlorgHashPath(Name) ^ parent) * 0x9E3779B1u) >> (32u - NODE_CHILD_BUCKET_BITS);
}

_Success_(return)
BOOLEAN BlorgSplitPath(const UNICODE_STRING* Path, _Out_opt_ PUNICODE_STRING Parent, _Out_opt_ PUNICODE_STRING Leaf);
BOOLEAN BlorgAppendPathComponent(PUNICODE_STRING Path, const WCHAR* Name, SIZE_T NameLength);
PCOMMON_CONTEXT BlorgSearchByPath(const DCB* RootDcb, const UNICODE_STRING* Path);
NTSTATUS BlorgInsertByPath(PDCB RootDcb, const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* DirEntryInfo, const DEVICE_OBJECT* VolumeDeviceObject, PCOMMON_CONTEXT* Out);

//
// The volume's lookaside lists every node and CCB is allocated from. Set up
// before the first node is created and deleted after the last is freed.
//
VOID BlorgInitializeNodeLookasides(PDEVICE_OBJECT VolumeDeviceObject);
VOID BlorgDeleteNodeLookasides(PDEVICE_OBJECT VolumeDeviceObject);

//
//  Node table (Structs.c): sharded push-locked hash keyed by FullPath,
//  mapping a path to its resident FCB/DCB so the open hot path resolves
//  in one bucket probe with no VCB acquire and no tree walk. Lifetime
//  protocol: lookups pin under the bucket lock; retirement (the only
//  free of a published node) happens on the deferred reap worker under
//  VCB exclusive + bucket exclusive with both counts re-checked, so a
//  held pin or handle always blocks the free. See the protocol note
//  above BlorgNodeTableLookupPin in Structs.c.
//
NTSTATUS BlorgNodeTableInit(PDEVICE_OBJECT VolumeDeviceObject);
VOID BlorgNodeTableTeardown(VOID);
PCOMMON_CONTEXT BlorgNodeTableLookupPin(const UNICODE_STRING* Path);
VOID BlorgNodeTablePublish(PCOMMON_CONTEXT Node);
VOID BlorgNodeUnpin(PCOMMON_CONTEXT Node);
VOID BlorgNodeDereference(PCOMMON_CONTEXT Node);
VOID BlorgNodeDeferReap(PCOMMON_CONTEXT Node);

//
// Defers an idle node (no handles, no pins) to the reap worker, taking the
// node's bucket lock shared around the idle test. For callers that hold no
// lock over the node's counts -- the failed-open arms in Create.c, whose
// bare RefCount read could otherwise be stale in the direction that
// strands a node forever.
//
VOID BlorgNodeDeferReapIfIdle(PCOMMON_CONTEXT Node);

//
//  Full-path resolution cache (PathCache.c). Memoizes create-time existence
//  results (exists+metadata / not-found) by full path, decoupled from node
//  lifetime. Sharded and push-locked for concurrent access.
//
typedef enum _PATH_CACHE_RESULT
{
    PathCacheMiss = 0,
    PathCacheExists,
    PathCacheNotFound
} PATH_CACHE_RESULT;

VOID BlorgPathCacheInit(VOID);
VOID BlorgPathCacheCleanup(VOID);
VOID BlorgPathCacheTakeTicket(PPATH_CACHE_TICKET Ticket);
BOOLEAN BlorgPathCacheTicketCurrent(const PATH_CACHE_TICKET* Ticket);
PATH_CACHE_RESULT BlorgPathCacheLookup(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta, _Inout_opt_ PPATH_CACHE_TICKET Ticket);
VOID BlorgPathCacheCountLookup(PATH_CACHE_RESULT Result);
VOID BlorgPathCacheInsertExists(const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket);
VOID BlorgPathCacheInsertNotFound(const UNICODE_STRING* Path, _In_opt_ const PATH_CACHE_TICKET* Ticket);

//
//  Listing cache: one snapshot per directory path, fresh for the path
//  cache's TTL and servable stale for a bounded time after while a refresh
//  is fetched behind it. Lookups return a referenced snapshot (release with
//  BlorgReleaseDirectoryInfo) or NULL. With AllowStale, a stale snapshot is
//  returned too, and *RefreshOwed is set for exactly one caller per stale
//  snapshot, which then owes the background refetch. Publish takes its own
//  reference when it retains the listing, and returns whether the listing
//  is current -- neither superseded by a newer fetch nor issued before an
//  invalidation -- which is the condition for seeding the path cache from
//  it. PublishDescendants offers each listing a subtree answer carried
//  beneath Dir the same way, and seeds nothing.
//
PDIRECTORY_INFO BlorgPathCacheLookupListing(const UNICODE_STRING* Dir, BOOLEAN AllowStale, _Out_opt_ PBOOLEAN Stale, _Out_opt_ PBOOLEAN RefreshOwed, _Inout_opt_ PPATH_CACHE_TICKET Ticket);
BOOLEAN BlorgPathCachePublishListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket);
SIZE_T BlorgPathCachePublishDescendants(const UNICODE_STRING* Dir, PDIRECTORY_INFO Root, const DIRECTORY_DESCENDANT* Descendants, SIZE_T Count, _In_opt_ const PATH_CACHE_TICKET* Ticket);

//
//  Invalidation. TTL keeps us eventually-consistent with the backing store
//  changing out of band; these drop entries early when we learn of a change.
//  Each one advances the invalidation sequence before it sweeps, so an
//  insert ticketed before it is refused (see PATH_CACHE_TICKET).
//  Invalidate and InvalidatePrefix also drop the listing of the path's
//  parent, whose contents the change alters; the change feed
//  (ChangeFeed.c) calls them for what the server reports, and a write path
//  calls them for its own renames and deletes once it lands. SeedListing is
//  the directory-listing refresh (DirCtrlComplete): it drops the
//  directory's subtree and re-seeds its children from the listing; it is
//  not an invalidation and does not advance the sequence. InvalidateAll is
//  the wholesale flush for a feed reset or reconnect.
//
//  FollowFeed tells the cache whether the change feed is live, which is
//  what decides how long an entry is trusted: the short TTL without it, a
//  long one with it, since every change is then invalidated as it is
//  reported. Going live drops everything first.
//
VOID BlorgPathCacheInvalidate(const UNICODE_STRING* Path);
VOID BlorgPathCacheInvalidatePrefix(const UNICODE_STRING* Dir);
VOID BlorgPathCacheSeedListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket);
VOID BlorgPathCacheInvalidateAll(VOID);
VOID BlorgPathCacheFollowFeed(BOOLEAN Live);

/////////////////////////////////////////////
///////DEVICE EXTENSION SECTION//////////////
/////////////////////////////////////////////

//
// Device extension for the volume device object (VDO): lookaside lists for
// node allocation, the root directory, the VCB, and directory-change
// notification state.
//
typedef struct BLORGFS_VDO_DEVICE_EXTENSION
{
    NPAGED_LOOKASIDE_LIST NonPagedNodeLookasideList; // Allocates NON_PAGED_NODE
    PAGED_LOOKASIDE_LIST FcbLookasideList; // Allocates FCB
    PAGED_LOOKASIDE_LIST DcbLookasideList; // Allocates DCB
    PAGED_LOOKASIDE_LIST CcbLookasideList; // Allocates CCB
    PDCB RootDcb;       // Root directory node
    PVCB Vcb;            // Volume control block
    PNOTIFY_SYNC NotifySync; // Directory-change notification sync object
    LIST_ENTRY NotifyList;   // List of pending change-notification IRPs
} BLORGFS_VDO_DEVICE_EXTENSION, * PBLORGFS_VDO_DEVICE_EXTENSION;

CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, NonPagedNodeLookasideList, FcbLookasideList);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, FcbLookasideList, DcbLookasideList);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, DcbLookasideList, CcbLookasideList);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, CcbLookasideList, RootDcb);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, RootDcb, Vcb);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, Vcb, NotifySync);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, NotifySync, NotifyList);
CHECK_PADDING_END(BLORGFS_VDO_DEVICE_EXTENSION, NotifyList);

//
// The disk and file-system device objects carry no extension at all. Each
// used to hold one -- a type tag, plus (on the FSDO) the mounted volume
// pointer -- and both of those moved: the tag is gone entirely, replaced
// by BlorgDeviceKind's pointer comparison below, and the volume pointer
// lives in global (Driver.h) with the other two device pointers. Nothing
// was left, so both are now created with a zero-length extension.
//

//
// Reinterprets a volume device object's DeviceExtension as the VDO
// extension type. Caller is responsible for the object actually being a VDO.
//
inline PBLORGFS_VDO_DEVICE_EXTENSION BlorgGetVolumeDeviceExtension(const DEVICE_OBJECT* VolumeDeviceObject)
{
    return C_CAST(PBLORGFS_VDO_DEVICE_EXTENSION, VolumeDeviceObject->DeviceExtension);
}
