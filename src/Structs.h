#pragma once

#ifdef PADDING_CHECKS

#include <assert.h>
#include <stddef.h>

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

typedef struct _DIRECTORY_ENTRY_METADATA
{
    ULONG64 Size;
    ULONG64 CreationTime;
    ULONG64 LastAccessedTime;
    ULONG64 LastModifiedTime;
    BOOLEAN IsDirectory;
    BOOLEAN NoStore;
    UCHAR   Reserved[6];
} DIRECTORY_ENTRY_METADATA, * PDIRECTORY_ENTRY_METADATA;

CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, Size, CreationTime);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, LastModifiedTime, IsDirectory);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, IsDirectory, NoStore);
CHECK_PADDING_BETWEEN(DIRECTORY_ENTRY_METADATA, NoStore, Reserved);
CHECK_PADDING_END(DIRECTORY_ENTRY_METADATA, Reserved);

typedef struct _PATH_CACHE_TICKET
{
    LONG64  Sequence;
    ULONG64 IssueTime;
} PATH_CACHE_TICKET, * PPATH_CACHE_TICKET;

CHECK_PADDING_BETWEEN(PATH_CACHE_TICKET, Sequence, IssueTime);
CHECK_PADDING_END(PATH_CACHE_TICKET, IssueTime);

#define PATH_CACHE_SEQUENCE_NEVER (-1LL)

typedef struct _CREATE_NET_RESULT
{
    PATH_CACHE_TICKET        Ticket;
    DIRECTORY_ENTRY_METADATA Meta;
    const UNICODE_STRING*    Path;
} CREATE_NET_RESULT, * PCREATE_NET_RESULT;

CHECK_PADDING_BETWEEN(CREATE_NET_RESULT, Ticket, Meta);
CHECK_PADDING_BETWEEN(CREATE_NET_RESULT, Meta, Path);
CHECK_PADDING_END(CREATE_NET_RESULT, Path);

#define MAX_NAME_LEN 260

typedef struct _DIRECTORY_FILE_METADATA
{
    ULONG64 Size;
    ULONG64 CreationTime;
    ULONG64 LastAccessedTime;
    ULONG64 LastModifiedTime;
    SIZE_T  NameLength;
    PWCH    Name;
} DIRECTORY_FILE_METADATA, * PDIRECTORY_FILE_METADATA;

CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, Size, CreationTime);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, LastModifiedTime, NameLength);
CHECK_PADDING_BETWEEN(DIRECTORY_FILE_METADATA, NameLength, Name);
CHECK_PADDING_END(DIRECTORY_FILE_METADATA, Name);

typedef struct _DIRECTORY_SUBDIR_METADATA
{
    ULONG64 CreationTime;
    ULONG64 LastAccessedTime;
    ULONG64 LastModifiedTime;
    SIZE_T  NameLength;
    PWCH    Name;
} DIRECTORY_SUBDIR_METADATA, * PDIRECTORY_SUBDIR_METADATA;

CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, LastModifiedTime, NameLength);
CHECK_PADDING_BETWEEN(DIRECTORY_SUBDIR_METADATA, NameLength, Name);
CHECK_PADDING_END(DIRECTORY_SUBDIR_METADATA, Name);

typedef struct _DIRECTORY_INFO
{
    SIZE_T FilesOffset;
    SIZE_T SubDirsOffset;
    SIZE_T IndexOffset;
    SIZE_T NamesOffset;
    SIZE_T FileCount;
    SIZE_T SubDirCount;
    SIZE_T Bytes;
    struct _DIRECTORY_DESCENDANT* Descendants;
    SIZE_T DescendantCount;
    LONG   RefCount;
    ULONG  IndexMask;
    BOOLEAN NoStore;
    UCHAR  Reserved[7];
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

typedef struct _DIRECTORY_DESCENDANT
{
    PDIRECTORY_INFO Listing;
    ULONG Parent;
    ULONG SubDir;
} DIRECTORY_DESCENDANT, * PDIRECTORY_DESCENDANT;

CHECK_PADDING_BETWEEN(DIRECTORY_DESCENDANT, Listing, Parent);
CHECK_PADDING_BETWEEN(DIRECTORY_DESCENDANT, Parent, SubDir);
CHECK_PADDING_END(DIRECTORY_DESCENDANT, SubDir);

VOID BlorgReferenceDirectoryInfo(PDIRECTORY_INFO DirInfo);
VOID BlorgReleaseDirectoryInfo(PDIRECTORY_INFO DirInfo);

PDIRECTORY_INFO BlorgAllocateDirectoryInfo(SIZE_T FileCount, SIZE_T SubDirCount, SIZE_T NameBytes);
VOID BlorgIndexDirectoryInfo(PDIRECTORY_INFO DirInfo);
VOID BlorgGetDirectoryEntryName(PDIRECTORY_INFO DirInfo, SIZE_T Entry, PUNICODE_STRING Name);
BOOLEAN BlorgFindDirectoryEntry(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name, PSIZE_T Entry);
PDIRECTORY_DESCENDANT BlorgTakeDescendants(PDIRECTORY_INFO DirInfo, PSIZE_T Count);
VOID BlorgReleaseDescendants(PDIRECTORY_DESCENDANT Descendants, SIZE_T Count);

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

typedef struct _FILE_BUFFER
{
    PCHAR BodyBuffer;
    SIZE_T BodyBufferSize;
    PCHAR BaseAddress;
    ULONG64 VersionSize;
    ULONG64 VersionTime;
    BOOLEAN HasVersion;
    UCHAR Reserved[7];
} FILE_BUFFER, * PFILE_BUFFER;

CHECK_PADDING_BETWEEN(FILE_BUFFER, BodyBuffer, BodyBufferSize);
CHECK_PADDING_BETWEEN(FILE_BUFFER, BodyBufferSize, BaseAddress);
CHECK_PADDING_BETWEEN(FILE_BUFFER, BaseAddress, VersionSize);
CHECK_PADDING_BETWEEN(FILE_BUFFER, VersionSize, VersionTime);
CHECK_PADDING_BETWEEN(FILE_BUFFER, VersionTime, HasVersion);
CHECK_PADDING_BETWEEN(FILE_BUFFER, HasVersion, Reserved);
CHECK_PADDING_END(FILE_BUFFER, Reserved);

typedef enum _CHANGE_KIND
{
    ChangeModified = 0,
    ChangeCreated,
    ChangeRemoved
} CHANGE_KIND;

typedef struct _CHANGE_ENTRY
{
    UNICODE_STRING Path;
    CHANGE_KIND    Kind;
    UCHAR          Reserved[4];
} CHANGE_ENTRY, * PCHANGE_ENTRY;

CHECK_PADDING_BETWEEN(CHANGE_ENTRY, Path, Kind);
CHECK_PADDING_BETWEEN(CHANGE_ENTRY, Kind, Reserved);
CHECK_PADDING_END(CHANGE_ENTRY, Reserved);

#define CHANGE_BATCH_MAX_ENTRIES 4096u

#define CHANGE_BATCH_MAX_PATH_BYTES (1024u * 1024u)

typedef struct _CHANGE_BATCH
{
    ULONG64       Epoch;
    ULONG64       Generation;
    PCHANGE_ENTRY Entries;
    SIZE_T        Count;
    BOOLEAN       Reset;
    UCHAR         Reserved[7];
} CHANGE_BATCH, * PCHANGE_BATCH;

CHECK_PADDING_BETWEEN(CHANGE_BATCH, Epoch, Generation);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Generation, Entries);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Entries, Count);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Count, Reset);
CHECK_PADDING_BETWEEN(CHANGE_BATCH, Reset, Reserved);
CHECK_PADDING_END(CHANGE_BATCH, Reserved);

#define BLORGFS_FCB_SIGNATURE 0x8008
#define BLORGFS_DCB_SIGNATURE 0xB00B
#define BLORGFS_ROOT_DCB_SIGNATURE 0xBEEF
#define BLORGFS_VCB_SIGNATURE 0xB055
#define BLORGFS_CCB_SIGNATURE 0xBE55

#define GET_NODE_TYPE(Nodeptr) (*(C_CAST(USHORT*, Nodeptr)))

typedef struct _NON_PAGED_NODE
{
    SECTION_OBJECT_POINTERS SectionObjectPointers;
    FAST_MUTEX HdrFastMutex;
    ERESOURCE  HdrResource;
    ERESOURCE  HdrPagingIoResource;

    // Here, not on the paged FCB: used at DISPATCH_LEVEL.
    ULONG64 ReadFinishTag;
    ULONG   ReadFetchesInFlight;
    UCHAR   Reserved[4];

    LIST_ENTRY ReadWaiting;
    LIST_ENTRY ReadWaitingLink;

    ULONG64 DiskCacheFile[2];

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
CHECK_PADDING_BETWEEN(NON_PAGED_NODE, DiskCacheFile, FileRequest);
CHECK_PADDING_END(NON_PAGED_NODE, FileRequest);

typedef struct _COMMON_CONTEXT
{
    FSRTL_ADVANCED_FCB_HEADER Header;
    PNON_PAGED_NODE NonPaged;

    LIST_ENTRY Links;

    LIST_ENTRY TableLink;

    SINGLE_LIST_ENTRY ReapLink;

    UNICODE_STRING  FullPath;

    PDEVICE_OBJECT VolumeDeviceObject;

    struct _DCB* ParentDcb;

    struct _COMMON_CONTEXT* ChildNext;

    SHARE_ACCESS ShareAccess;

    LONG RefCount;

    ULONG64 CreationTime;
    ULONG64 LastAccessedTime;
    ULONG64 LastModifiedTime;

    LONG OnReapList;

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
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, ShareAccess, RefCount);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, RefCount, CreationTime);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, LastModifiedTime, OnReapList);
CHECK_PADDING_BETWEEN(COMMON_CONTEXT, OnReapList, TableBucketIndex);
CHECK_PADDING_END(COMMON_CONTEXT, TableBucketIndex);

typedef struct _READ_STREAM_TRACKER
{
    ULONG64 End;
    ULONG64 Streak;
} READ_STREAM_TRACKER;

CHECK_PADDING_BETWEEN(READ_STREAM_TRACKER, End, Streak);
CHECK_PADDING_END(READ_STREAM_TRACKER, Streak);

#define READ_STREAM_TRACKER_COUNT 4

typedef struct _FCB BLORGFS_COMMON_CONTEXT_BASE
{
    BLORGFS_COMMON_CONTEXT_MEMBER
    FILE_LOCK       FileLock;

    PATH_CACHE_TICKET MetaTicket;

    READ_STREAM_TRACKER Streams[READ_STREAM_TRACKER_COUNT];

    ULONG64 ReadAheadFetchedBytes;
    ULONG64 ReadAheadConsumedBytes;

    LONG64  ReadIdleLastEndQpc;

    ULONG64 ReadIdleTicks;
    ULONG64 ReadBusyTicks;

    ULONG   ReadMaxPagingBytes;

    ULONG   ReadLastStreamIndex;

    // Not RefCount: the file object Cc keeps stays referenced after cleanup.
    ULONG   UncleanCount;

    // Handles closed while a read of theirs still uses the cache map.
    volatile LONG ClosedReaders;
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
CHECK_PADDING_BETWEEN(FCB, ShareAccess, RefCount);
CHECK_PADDING_BETWEEN(FCB, RefCount, CreationTime);
CHECK_PADDING_BETWEEN(FCB, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(FCB, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(FCB, LastModifiedTime, OnReapList);
CHECK_PADDING_BETWEEN(FCB, OnReapList, TableBucketIndex);
CHECK_PADDING_BETWEEN(FCB, TableBucketIndex, FileLock);
CHECK_PADDING_BETWEEN(FCB, FileLock, MetaTicket);
CHECK_PADDING_BETWEEN(FCB, MetaTicket, Streams);
CHECK_PADDING_BETWEEN(FCB, Streams, ReadAheadFetchedBytes);
CHECK_PADDING_BETWEEN(FCB, ReadAheadFetchedBytes, ReadAheadConsumedBytes);
CHECK_PADDING_BETWEEN(FCB, ReadAheadConsumedBytes, ReadIdleLastEndQpc);
CHECK_PADDING_BETWEEN(FCB, ReadIdleLastEndQpc, ReadIdleTicks);
CHECK_PADDING_BETWEEN(FCB, ReadIdleTicks, ReadBusyTicks);
CHECK_PADDING_BETWEEN(FCB, ReadBusyTicks, ReadMaxPagingBytes);
CHECK_PADDING_BETWEEN(FCB, ReadMaxPagingBytes, ReadLastStreamIndex);
CHECK_PADDING_BETWEEN(FCB, ReadLastStreamIndex, UncleanCount);
CHECK_PADDING_BETWEEN(FCB, UncleanCount, ClosedReaders);
CHECK_PADDING_END(FCB, ClosedReaders);

typedef struct _DCB BLORGFS_COMMON_CONTEXT_BASE
{
    BLORGFS_COMMON_CONTEXT_MEMBER
    LIST_ENTRY ChildrenList;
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
CHECK_PADDING_BETWEEN(DCB, ShareAccess, RefCount);
CHECK_PADDING_BETWEEN(DCB, RefCount, CreationTime);
CHECK_PADDING_BETWEEN(DCB, CreationTime, LastAccessedTime);
CHECK_PADDING_BETWEEN(DCB, LastAccessedTime, LastModifiedTime);
CHECK_PADDING_BETWEEN(DCB, LastModifiedTime, OnReapList);
CHECK_PADDING_BETWEEN(DCB, OnReapList, TableBucketIndex);
CHECK_PADDING_BETWEEN(DCB, TableBucketIndex, ChildrenList);
CHECK_PADDING_END(DCB, ChildrenList);

typedef struct _CCB
{
    ULONG NodeTypeCode;
    ULONG NodeByteSize;
    ULONGLONG Flags;
    UINT64 CurrentIndex;
    UNICODE_STRING SearchPattern;
    PDIRECTORY_INFO Entries;
    ULONG ReadAheadGranularity;

    LONG ReadAheadAgreement;

    EX_PUSH_LOCK CacheMapLock;
    ULONG CacheMapUses;
    ULONG CleanedUp;
    ULONG64 NotifyLosses;
} CCB, * PCCB;

#define CCB_FLAG_MATCH_ALL 0x0001
#define CCB_FLAG_SEARCHED  0x0002

CHECK_PADDING_BETWEEN(CCB, NodeTypeCode, NodeByteSize);
CHECK_PADDING_BETWEEN(CCB, NodeByteSize, Flags);
CHECK_PADDING_BETWEEN(CCB, Flags, CurrentIndex);
CHECK_PADDING_BETWEEN(CCB, CurrentIndex, SearchPattern);
CHECK_PADDING_BETWEEN(CCB, SearchPattern, Entries);
CHECK_PADDING_BETWEEN(CCB, Entries, ReadAheadGranularity);
CHECK_PADDING_BETWEEN(CCB, ReadAheadGranularity, ReadAheadAgreement);
CHECK_PADDING_BETWEEN(CCB, ReadAheadAgreement, CacheMapLock);
CHECK_PADDING_BETWEEN(CCB, CacheMapLock, CacheMapUses);
CHECK_PADDING_BETWEEN(CCB, CacheMapUses, CleanedUp);
CHECK_PADDING_BETWEEN(CCB, CleanedUp, NotifyLosses);
CHECK_PADDING_END(CCB, NotifyLosses);

typedef PFCB PVCB;

_Success_(return >= 0)
NTSTATUS BlorgCreateFCB(_Outptr_result_nullonfailure_ FCB** Fcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject, ULONGLONG Size);

_Success_(return >= 0)
NTSTATUS BlorgCreateDCB(_Outptr_result_nullonfailure_ DCB** Dcb, CSHORT NodeType, const UNICODE_STRING* Name, const DEVICE_OBJECT* VolumeDeviceObject);

_Success_(return >= 0)
NTSTATUS BlorgCreateCCB(_Outptr_result_nullonfailure_ CCB** Ccb, const DEVICE_OBJECT* VolumeDeviceObject);
VOID BlorgFreeFileContext(PVOID Context, const DEVICE_OBJECT* VolumeDeviceObject);
VOID BlorgReapEmptyAncestorDcbs(PDCB Dcb, const DEVICE_OBJECT* VolumeDeviceObject);

ULONG BlorgHashPath(const UNICODE_STRING* Path);

#define BLORGFS_FILE_INDEX_SEED 0xCBF29CE484222325ull

ULONG64 BlorgFileIndex(ULONG64 Index, const UNICODE_STRING* Name);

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
VOID BlorgDetachNode(PCOMMON_CONTEXT Node);
PCOMMON_CONTEXT BlorgSearchByPath(const DCB* RootDcb, const UNICODE_STRING* Path);
NTSTATUS BlorgInsertByPath(PDCB RootDcb, const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* DirEntryInfo, const DEVICE_OBJECT* VolumeDeviceObject, PCOMMON_CONTEXT* Out);

VOID BlorgInitializeNodeLookasides(PDEVICE_OBJECT VolumeDeviceObject);
VOID BlorgDeleteNodeLookasides(PDEVICE_OBJECT VolumeDeviceObject);

NTSTATUS BlorgNodeTableInit(PDEVICE_OBJECT VolumeDeviceObject);
VOID BlorgNodeTableTeardown(VOID);
PCOMMON_CONTEXT BlorgNodeTableLookup(const UNICODE_STRING* Path);
VOID BlorgNodeTablePublish(PCOMMON_CONTEXT Node);
VOID BlorgNodeDereference(PCOMMON_CONTEXT Node);

typedef enum _PATH_CACHE_RESULT
{
    PathCacheMiss = 0,
    PathCacheExists,
    PathCacheNotFound,
    PathCacheFolderNotFound
} PATH_CACHE_RESULT;

VOID BlorgPathCacheInit(VOID);
VOID BlorgPathCacheCleanup(VOID);
VOID BlorgPathCacheTakeTicket(PPATH_CACHE_TICKET Ticket);
BOOLEAN BlorgPathCacheTicketCurrent(const PATH_CACHE_TICKET* Ticket);
PATH_CACHE_RESULT BlorgPathCacheLookup(const UNICODE_STRING* Path, PDIRECTORY_ENTRY_METADATA Meta, _Inout_opt_ PPATH_CACHE_TICKET Ticket, _Out_writes_bytes_opt_(Path->Length) PWCH Spelling);
VOID BlorgPathCacheCountLookup(PATH_CACHE_RESULT Result);
VOID BlorgPathCacheInsertExists(const UNICODE_STRING* Path, const DIRECTORY_ENTRY_METADATA* Meta, _In_opt_ const PATH_CACHE_TICKET* Ticket);
VOID BlorgPathCacheInsertNotFound(const UNICODE_STRING* Path, _In_opt_ const PATH_CACHE_TICKET* Ticket);
VOID BlorgPathCacheInsertFolderNotFound(const UNICODE_STRING* Path, _In_opt_ const PATH_CACHE_TICKET* Ticket);

PDIRECTORY_INFO BlorgPathCacheLookupListing(const UNICODE_STRING* Dir, BOOLEAN AllowStale, _Out_opt_ PBOOLEAN Stale, _Out_opt_ PBOOLEAN RefreshOwed, _Inout_opt_ PPATH_CACHE_TICKET Ticket, _Out_writes_bytes_opt_(Dir->Length) PWCH Spelling);
BOOLEAN BlorgPathCachePublishListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket);
SIZE_T BlorgPathCachePublishDescendants(const UNICODE_STRING* Dir, PDIRECTORY_INFO Root, const DIRECTORY_DESCENDANT* Descendants, SIZE_T Count, _In_opt_ const PATH_CACHE_TICKET* Ticket);

VOID BlorgPathCacheInvalidate(const UNICODE_STRING* Path);
VOID BlorgPathCacheInvalidatePrefix(const UNICODE_STRING* Dir);
VOID BlorgPathCacheSeedListing(const UNICODE_STRING* Dir, PDIRECTORY_INFO Listing, _In_opt_ const PATH_CACHE_TICKET* Ticket);
VOID BlorgPathCacheInvalidateAll(VOID);
VOID BlorgPathCacheFollowFeed(BOOLEAN Live);

typedef struct BLORGFS_VDO_DEVICE_EXTENSION
{
    NPAGED_LOOKASIDE_LIST NonPagedNodeLookasideList;
    PAGED_LOOKASIDE_LIST FcbLookasideList;
    PAGED_LOOKASIDE_LIST DcbLookasideList;
    PAGED_LOOKASIDE_LIST CcbLookasideList;
    PDCB RootDcb;
    PVCB Vcb;
    PNOTIFY_SYNC NotifySync;
    LIST_ENTRY NotifyList;
    EX_PUSH_LOCK NotifyLock;
    ULONG64 NotifyLosses;
} BLORGFS_VDO_DEVICE_EXTENSION, * PBLORGFS_VDO_DEVICE_EXTENSION;

CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, NonPagedNodeLookasideList, FcbLookasideList);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, FcbLookasideList, DcbLookasideList);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, DcbLookasideList, CcbLookasideList);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, CcbLookasideList, RootDcb);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, RootDcb, Vcb);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, Vcb, NotifySync);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, NotifySync, NotifyList);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, NotifyList, NotifyLock);
CHECK_PADDING_BETWEEN(BLORGFS_VDO_DEVICE_EXTENSION, NotifyLock, NotifyLosses);
CHECK_PADDING_END(BLORGFS_VDO_DEVICE_EXTENSION, NotifyLosses);

inline PBLORGFS_VDO_DEVICE_EXTENSION BlorgGetVolumeDeviceExtension(const DEVICE_OBJECT* VolumeDeviceObject)
{
    return C_CAST(PBLORGFS_VDO_DEVICE_EXTENSION, VolumeDeviceObject->DeviceExtension);
}
