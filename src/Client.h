#pragma once

VOID BlorgDrainHttpClient(VOID);

NTSTATUS BlorgInitialiseHttpClient(VOID);
VOID BlorgCleanupHttpClient(VOID);

NTSTATUS BlorgGetHttpAddrInfo(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PADDRINFOEXW* RemoteAddrInfo);
VOID BlorgFreeHttpAddrInfo(PADDRINFOEXW AddrInfo);

// File read completions run at <= DISPATCH_LEVEL on the WSK completion chain,
// the rest at PASSIVE_LEVEL.

typedef VOID(*PBLORG_DIRINFO_COMPLETION)(NTSTATUS Status, PDIRECTORY_INFO DirInfo, PVOID CallerContext);
typedef VOID(*PBLORG_FILEINFO_COMPLETION)(NTSTATUS Status, const DIRECTORY_ENTRY_METADATA* FileInfo, PVOID CallerContext);
typedef VOID(*PBLORG_FILEREAD_COMPLETION)(NTSTATUS Status, PFILE_BUFFER FileBuffer, PVOID CallerContext);
typedef VOID(*PBLORG_CHANGES_COMPLETION)(NTSTATUS Status, PCHANGE_BATCH Batch, PVOID CallerContext);

NTSTATUS BlorgHttpGetDirectoryInfo(
    const UNICODE_STRING* Path,
    ULONG SubtreeEntries,
    PBLORG_DIRINFO_COMPLETION CompletionRoutine,
    PVOID CallerContext
);

VOID BlorgReferenceDirectoryInfo(PDIRECTORY_INFO DirInfo);
VOID BlorgReleaseDirectoryInfo(PDIRECTORY_INFO DirInfo);

PDIRECTORY_INFO BlorgAllocateDirectoryInfo(SIZE_T FileCount, SIZE_T SubDirCount, SIZE_T NameBytes);
VOID BlorgIndexDirectoryInfo(PDIRECTORY_INFO DirInfo);
BOOLEAN BlorgFindDirectoryEntry(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name, PSIZE_T Entry);
PDIRECTORY_DESCENDANT BlorgTakeDescendants(PDIRECTORY_INFO DirInfo, PSIZE_T Count);
VOID BlorgReleaseDescendants(PDIRECTORY_DESCENDANT Descendants, SIZE_T Count);

NTSTATUS BlorgHttpGetFileInformation(
    const UNICODE_STRING* Path,
    PBLORG_FILEINFO_COMPLETION CompletionRoutine,
    PVOID CallerContext
);

NTSTATUS BlorgHttpGetFile(
    const UNICODE_STRING* Path,
    SIZE_T StartOffset,
    SIZE_T Length,
    PBLORG_FILEREAD_COMPLETION CompletionRoutine,
    PVOID CallerContext
);

// TargetMdl must stay locked until CompletionRoutine has run.
NTSTATUS BlorgHttpGetFileMdl(
    const UNICODE_STRING* Path,
    SIZE_T StartOffset,
    SIZE_T Length,
    PMDL TargetMdl,
    PBLORG_FILEREAD_COMPLETION CompletionRoutine,
    PVOID CallerContext
);

VOID BlorgFreeHttpFile(PFILE_BUFFER FileBuffer);

NTSTATUS BlorgHttpGetChanges(
    ULONG64 Epoch,
    ULONG64 Since,
    PBLORG_CHANGES_COMPLETION CompletionRoutine,
    PVOID CallerContext
);

VOID BlorgFreeChangeBatch(PCHANGE_BATCH Batch);