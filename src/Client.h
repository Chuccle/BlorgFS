#pragma once

VOID BlorgDrainHttpClient(VOID);

NTSTATUS BlorgInitialiseHttpClient(VOID);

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

// Path must last until CompletionRoutine runs. It is respelled in place as the
// server has it.
NTSTATUS BlorgHttpGetFileInformation(
    PUNICODE_STRING Path,
    PBLORG_FILEINFO_COMPLETION CompletionRoutine,
    PVOID CallerContext
);

NTSTATUS BlorgHttpBuildFileRequest(const UNICODE_STRING* Path, PCHAR* FileRequest);

NTSTATUS BlorgHttpGetFile(
    PCSTR FileRequest,
    SIZE_T StartOffset,
    SIZE_T Length,
    PBLORG_FILEREAD_COMPLETION CompletionRoutine,
    PVOID CallerContext
);

// TargetMdl must stay locked until CompletionRoutine has run.
NTSTATUS BlorgHttpGetFileMdl(
    PCSTR FileRequest,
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