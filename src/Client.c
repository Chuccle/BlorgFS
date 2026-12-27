#include "Driver.h"
#include "Socket.h"
#include "TlsHandshake.h"

#define FLATCC_NO_ASSERT

#pragma warning(push)
#pragma warning(disable: 28110)
#include "generated/metadata_flatbuffer_reader.h"
#include "generated/metadata_flatbuffer_verifier.h"
#pragma warning(pop)

#include "picohttpparser.h"

#define HTTP_TAG 'PTTH'
#define HTTP_REQUEST_TAG 'qHPB'
#define HTTP_URL_TAG 'uHPB'

#define HTTP_MAX_HEADERS 64
#define HTTP_INITIAL_RECV_CAPACITY (PAGE_SIZE * 4)

#define HTTP_MDL_INITIAL_RECV_CAPACITY 2048

// The server is untrusted: this bounds the pool one response can take.
#define HTTP_MAX_CONTENT_LENGTH C_CAST(SIZE_T, (64 * 1024 * 1024))

#define HTTP_MAX_HEADER_BYTES C_CAST(ULONG, (64 * 1024))

#define HTTP_CONNECT_ATTEMPTS 4u

static volatile LONG HttpActiveRequests = 1;
static KEVENT HttpDrainEvent;

static BOOLEAN HttpAcquireActive(VOID)
{
    LONG current = ReadNoFence(&HttpActiveRequests);

    while (0 != current)
    {
        LONG previous = InterlockedCompareExchange(&HttpActiveRequests, current + 1, current);

        if (previous == current)
        {
            return TRUE;
        }

        current = previous;
    }

    return FALSE;
}

static VOID HttpReleaseActive(VOID)
{
    if (0 == InterlockedDecrement(&HttpActiveRequests))
    {
        KeSetEvent(&HttpDrainEvent, IO_NO_INCREMENT, FALSE);
    }
}

// Every sum with a length from the wire goes through this.
static BOOLEAN HttpCheckedAddSizeT(SIZE_T A, SIZE_T B, PSIZE_T Result)
{
    SIZE_T sum = A + B;

    if (sum < A)
    {
        return FALSE;
    }

    *Result = sum;
    return TRUE;
}

#define HTTP_MIN_LISTING_ENTRY_WIRE_BYTES 4

// Each 4-byte offset decodes to over 48 bytes, so the verifier alone lets a
// small body ask for 15 times its size.
static BOOLEAN HttpListingCountsAreCredible(SIZE_T SubdirCount, SIZE_T FilesCount, SIZE_T BodyLen)
{
    SIZE_T totalCount = 0;

    if (!HttpCheckedAddSizeT(SubdirCount, FilesCount, &totalCount))
    {
        return FALSE;
    }

    if (totalCount > (BodyLen / HTTP_MIN_LISTING_ENTRY_WIRE_BYTES))
    {
        return FALSE;
    }

    return TRUE;
}

typedef enum _HTTP_OPERATION
{
    HttpOpDirInfo,
    HttpOpFileInfo,
    HttpOpFileRead,
    HttpOpChanges
} HTTP_OPERATION;

typedef enum _HTTP_STAGE
{
    HttpStageAcquireSocket,
    HttpStageTlsHandshake,
    HttpStageSendRequest,
    HttpStageReceive,
    HttpStageReadResponse,
    HttpStageDispatch,
    HttpStageComplete,
    HttpStageFailed
} HTTP_STAGE;

typedef enum _HTTP_CONNECTION_SOURCE
{
    HttpConnectionPoolable,

    HttpConnectionReused,

    HttpConnectionFresh
} HTTP_CONNECTION_SOURCE;

typedef struct _HTTP_CONTEXT HTTP_CONTEXT;

typedef struct _HTTP_CONTEXT
{
    struct phr_header Headers[HTTP_MAX_HEADERS];

    SOCKADDR_STORAGE RemoteAddress;

    PKSOCKET Socket;

    PCHAR RequestBuffer;

    PCHAR TlsSendRecord;
    PCHAR TlsSendPlaintext;
    ULONG TlsSendRecordCapacity;
    ULONG TlsSendPlaintextCapacity;

    PCHAR Buffer;

    PMDL TargetMdl;

    SIZE_T BodyOffset;
    SIZE_T ContentLength;

    SIZE_T BodyEndOffset;

    SIZE_T HeaderCount;

    SIZE_T ExpectedContentLength;

    union
    {
        struct
        {
            PBLORG_DIRINFO_COMPLETION Routine;
        } DirInfo;

        struct
        {
            PBLORG_FILEINFO_COMPLETION Routine;
        } FileInfo;

        struct
        {
            PBLORG_FILEREAD_COMPLETION Routine;
        } FileRead;

        struct
        {
            PBLORG_CHANGES_COMPLETION Routine;
        } Changes;
    } Completion;

    PVOID CallerContext;

    PIO_WORKITEM WorkItem;

    HTTP_STAGE Stage;
    NTSTATUS FinalStatus;
    HTTP_CONNECTION_SOURCE ConnectionSource;
    HTTP_OPERATION Operation;
    int MinorVersion;
    int StatusCode;
    int ExpectedStatusCode;
    ULONG RequestLength;
    ULONG Capacity;
    ULONG Length;
    ULONG ConnectTimeouts;
    ULONG SubtreeEntries;

    BOOLEAN NoStore;

    BOOLEAN HasVersion;
    ULONG64 VersionSize;
    ULONG64 VersionTime;

    LONG64 IssueQpc;

    LONG64 HeadersQpc;

    LONG64 SendQpc;

    // Taken before the send is issued: the request may complete, and be freed,
    // before the issue returns.
    LONG64 SendIssuedQpc;

    LONG64 SendDoneQpc;

    LONG64 SocketQpc;
} HTTP_CONTEXT;

static VOID HttpKick(HTTP_CONTEXT* Ctx);
static VOID HttpIssueReceive(HTTP_CONTEXT* Ctx);
static VOID HttpIssueReceiveDispatch(HTTP_CONTEXT* Ctx);
static BOOLEAN HttpTryRetryReusedConnection(HTTP_CONTEXT* Ctx);
static VOID HttpOnSocket(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID CompletionContext);
static VOID HttpOnTlsHandshakeComplete(NTSTATUS Status, PVOID CallerContext);
static VOID HttpTlsHandshakeWorker(PDEVICE_OBJECT DeviceObject, PVOID Context);
static VOID HttpAcquireSocketWorker(PDEVICE_OBJECT DeviceObject, PVOID Context);
static VOID HttpOnSend(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID CompletionContext);
static VOID HttpOnReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID CompletionContext);
static VOID HttpIssueTlsReceive(HTTP_CONTEXT* Ctx);
static VOID HttpOnTlsReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID CompletionContext);

static NTSTATUS HttpParseHeaders(HTTP_CONTEXT* Ctx);
static NTSTATUS HttpGrowBufferIfNeeded(HTTP_CONTEXT* Ctx, SIZE_T RequiredCapacity);

static VOID HttpReadResponse(HTTP_CONTEXT* Ctx);
static VOID HttpDispatch(HTTP_CONTEXT* Ctx);
static VOID HttpComplete(HTTP_CONTEXT* Ctx, NTSTATUS Status);

static NTSTATUS HttpDeserializeDirectoryInfo(HTTP_CONTEXT* Ctx, PDIRECTORY_INFO* OutDirInfo);
static NTSTATUS HttpDeserializeDirectoryEntryInfo(HTTP_CONTEXT* Ctx, PDIRECTORY_ENTRY_METADATA DirEntryInfo);
static NTSTATUS HttpDeserializeChangeBatch(HTTP_CONTEXT* Ctx, PCHANGE_BATCH* OutBatch);

static NTSTATUS HttpStrToSize(const char* AsciiBuffer, SIZE_T Length, PSIZE_T Result)
{
    if (!AsciiBuffer || !Result || 0 == Length)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Result = 0;
    SIZE_T i = 0;

    while (i < Length && AsciiBuffer[i] >= '0' && AsciiBuffer[i] <= '9')
    {
        if (*Result > (SIZE_MAX / 10) || (*Result == (SIZE_MAX / 10) && (AsciiBuffer[i] - '0') > (SIZE_MAX % 10)))
        {
            return STATUS_INVALID_PARAMETER;
        }

        *Result = *Result * 10 + (AsciiBuffer[i] - '0');
        i++;
    }

    if (i < Length)
    {
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

// RtlEqualString is PASSIVE_LEVEL only; this runs at DISPATCH_LEVEL.
static BOOLEAN HttpTokenEquals(const char* Name, SIZE_T NameLength, const char* LowerCaseExpected, SIZE_T ExpectedLength)
{
    if (NameLength != ExpectedLength)
    {
        return FALSE;
    }

    for (SIZE_T i = 0; i < NameLength; ++i)
    {
        CHAR c = Name[i];

        if (c >= 'A' && c <= 'Z')
        {
            c += 'a' - 'A';
        }

        if (c != LowerCaseExpected[i])
        {
            return FALSE;
        }
    }

    return TRUE;
}

static NTSTATUS HttpGetContentLengthFromHeaders(const struct phr_header* Headers, SIZE_T HeaderCount, PSIZE_T ContentLength)
{
    static const char contentLengthName[] = "content-length";

    NTSTATUS result = STATUS_NOT_FOUND;

    for (SIZE_T i = 0; i < HeaderCount; ++i)
    {
        if (!HttpTokenEquals(Headers[i].name, Headers[i].name_len, contentLengthName, sizeof(contentLengthName) - 1))
        {
            continue;
        }

        if (STATUS_NOT_FOUND != result)
        {
            return STATUS_INVALID_NETWORK_RESPONSE;
        }

        result = HttpStrToSize(Headers[i].value, Headers[i].value_len, ContentLength);
    }

    return result;
}

static BOOLEAN HttpForbidsStoring(const struct phr_header* Headers, SIZE_T HeaderCount)
{
    static const char cacheControlName[] = "cache-control";
    static const char noStore[] = "no-store";

    for (SIZE_T i = 0; i < HeaderCount; ++i)
    {
        if (!HttpTokenEquals(Headers[i].name, Headers[i].name_len, cacheControlName, sizeof(cacheControlName) - 1))
        {
            continue;
        }

        const char* value = Headers[i].value;
        SIZE_T valueLength = Headers[i].value_len;
        SIZE_T start = 0;

        while (start < valueLength)
        {
            SIZE_T end = start;

            while (end < valueLength && ',' != value[end])
            {
                end++;
            }

            SIZE_T first = start;
            SIZE_T last = end;

            while (first < last && (' ' == value[first] || '\t' == value[first]))
            {
                first++;
            }

            while (last > first && (' ' == value[last - 1] || '\t' == value[last - 1]))
            {
                last--;
            }

            if (HttpTokenEquals(value + first, last - first, noStore, sizeof(noStore) - 1))
            {
                return TRUE;
            }

            start = end + 1;
        }
    }

    return FALSE;
}

static BOOLEAN HttpParseHex64(const char* Text, SIZE_T Length, PULONG64 Value)
{
    if (0 == Length || Length > 16)
    {
        return FALSE;
    }

    ULONG64 value = 0;

    for (SIZE_T i = 0; i < Length; ++i)
    {
        const CHAR c = Text[i];
        ULONG digit;

        if (c >= '0' && c <= '9')
        {
            digit = C_CAST(ULONG, c - '0');
        }
        else if (c >= 'a' && c <= 'f')
        {
            digit = C_CAST(ULONG, c - 'a') + 10;
        }
        else if (c >= 'A' && c <= 'F')
        {
            digit = C_CAST(ULONG, c - 'A') + 10;
        }
        else
        {
            return FALSE;
        }

        value = (value << 4) | digit;
    }

    *Value = value;

    return TRUE;
}

static BOOLEAN HttpParseFileVersion(const struct phr_header* Headers, SIZE_T HeaderCount, PULONG64 Size, PULONG64 ModifiedTime)
{
    static const char etagName[] = "etag";
    const ULONG64 ticksPerSecond = 10000000;
    const ULONG64 epochTicks = 116444736000000000ull;

    const struct phr_header* tag = NULL;

    for (SIZE_T i = 0; i < HeaderCount; ++i)
    {
        if (HttpTokenEquals(Headers[i].name, Headers[i].name_len, etagName, sizeof(etagName) - 1))
        {
            if (tag)
            {
                return FALSE;
            }

            tag = &Headers[i];
        }
    }

    if (!tag || tag->value_len < 2 || '"' != tag->value[0] || '"' != tag->value[tag->value_len - 1])
    {
        return FALSE;
    }

    const char* text = tag->value + 1;
    const SIZE_T length = tag->value_len - 2;
    SIZE_T dot = 0;

    while (dot < length && '.' != text[dot])
    {
        dot++;
    }

    SIZE_T dash = dot;

    while (dash < length && '-' != text[dash])
    {
        dash++;
    }

    ULONG64 seconds;
    ULONG64 nanoseconds;
    ULONG64 size;

    if (dash >= length ||
        !HttpParseHex64(text, dot, &seconds) ||
        !HttpParseHex64(text + dot + 1, dash - dot - 1, &nanoseconds) ||
        !HttpParseHex64(text + dash + 1, length - dash - 1, &size))
    {
        return FALSE;
    }

    if (nanoseconds >= 1000000000 || seconds > (MAXULONG64 - epochTicks) / ticksPerSecond - 1)
    {
        return FALSE;
    }

    *Size = size;
    *ModifiedTime = (seconds * ticksPerSecond) + (nanoseconds / 100) + epochTicks;

    return TRUE;
}

#define HEX_TO_CHAR(x) ((x) < 10 ? '0' + (x) : 'A' + (x) - 10)

static BOOLEAN HttpIsCharacterSafeForUrl(UCHAR C)
{
    if ((C >= 'A' && C <= 'Z') ||
        (C >= 'a' && C <= 'z') ||
        (C >= '0' && C <= '9') ||
        C == '-' ||
        C == '.' ||
        C == '_' ||
        C == '~')
    {
        return TRUE;
    }

    return FALSE;
}

static NTSTATUS HttpUrlEncodePathToAnsi(const UNICODE_STRING* InputString, SIZE_T Reserve, PANSI_STRING OutputString)
{
    UTF8_STRING utf8String;

    NTSTATUS status = RtlUnicodeStringToUTF8String(&utf8String, InputString, TRUE);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    PUCHAR utf8Buffer = C_CAST(PUCHAR, utf8String.Buffer);
    ULONG utf8Length = utf8String.Length;
    SIZE_T encodedLength = 0;

    for (ULONG i = 0; i < utf8Length; i++)
    {
        UCHAR c = utf8Buffer[i];
        encodedLength += HttpIsCharacterSafeForUrl(c) ? 1 : 3;
    }

    if (Reserve > MAXUSHORT || encodedLength + Reserve + 1 > MAXUSHORT)
    {
        RtlFreeUTF8String(&utf8String);
        return STATUS_NAME_TOO_LONG;
    }

    OutputString->Buffer = C_CAST(PCHAR, ExAllocatePoolUninitialized(
        NonPagedPoolNx,
        encodedLength + Reserve + 1,
        HTTP_URL_TAG
    ));

    if (NULL == OutputString->Buffer)
    {
        RtlFreeUTF8String(&utf8String);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    OutputString->MaximumLength = C_CAST(USHORT, encodedLength + Reserve + 1);

    ULONG j = 0;
    status = STATUS_SUCCESS;

    for (ULONG i = 0; i < utf8Length; i++)
    {
        UCHAR c = utf8Buffer[i];

        if (HttpIsCharacterSafeForUrl(c))
        {
            if (j + 1 > C_CAST(ULONG, encodedLength))
            {
                status = STATUS_BUFFER_OVERFLOW;
                break;
            }

            OutputString->Buffer[j++] = C_CAST(CHAR, c);
        }
        else
        {
            if (j + 3 > C_CAST(ULONG, encodedLength))
            {
                status = STATUS_BUFFER_OVERFLOW;
                break;
            }

            OutputString->Buffer[j++] = '%';
            OutputString->Buffer[j++] = C_CAST(CHAR, HEX_TO_CHAR((c >> 4) & 0xF));
            OutputString->Buffer[j++] = C_CAST(CHAR, HEX_TO_CHAR(c & 0xF));
        }
    }

    OutputString->Buffer[j] = '\0';
    OutputString->Length = C_CAST(USHORT, j);

    RtlFreeUTF8String(&utf8String);

    if (!NT_SUCCESS(status))
    {
        ExFreePool(OutputString->Buffer);
        OutputString->Buffer = NULL;
    }

    return status;
}

static PCHAR HttpAlignBodyInPlace(PCHAR Body, SIZE_T BodyLen)
{
    SIZE_T misalignment = C_CAST(UINT_PTR, Body) & 0x7;

    if (misalignment)
    {
        RtlMoveMemory(Body - misalignment, Body, BodyLen);
    }

    return Body - misalignment;
}

static VOID HttpListingEntryName(PDIRECTORY_INFO DirInfo, SIZE_T Entry, PUNICODE_STRING Name)
{
    PWCH buffer;
    SIZE_T length;

    if (Entry < DirInfo->FileCount)
    {
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(DirInfo, Entry);

        buffer = file->Name;
        length = file->NameLength;
    }
    else
    {
        PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(DirInfo, Entry - DirInfo->FileCount);

        buffer = sub->Name;
        length = sub->NameLength;
    }

    Name->Buffer = buffer;
    Name->Length = C_CAST(USHORT, length * sizeof(WCHAR));
    Name->MaximumLength = Name->Length;
}

static PULONG HttpListingChain(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name)
{
    ULONG hash = 0;

    if (!NT_SUCCESS(RtlHashUnicodeString(Name, TRUE, HASH_STRING_ALGORITHM_DEFAULT, &hash)))
    {
        hash = 0;
    }

    const ULONG64 mixed = C_CAST(ULONG, hash * 0x9E3779B1u);
    const ULONG chain = C_CAST(ULONG, (mixed * (C_CAST(ULONG64, DirInfo->IndexMask) + 1)) >> 32);

    return C_CAST(PULONG, C_CAST(PUCHAR, DirInfo) + DirInfo->IndexOffset) + chain;
}

static PULONG HttpListingLinks(PDIRECTORY_INFO DirInfo)
{
    return C_CAST(PULONG, C_CAST(PUCHAR, DirInfo) + DirInfo->IndexOffset) + DirInfo->IndexMask + 1;
}

PDIRECTORY_INFO BlorgAllocateDirectoryInfo(SIZE_T FileCount, SIZE_T SubDirCount, SIZE_T NameBytes)
{
    SIZE_T entries = 0;

    if (!HttpCheckedAddSizeT(FileCount, SubDirCount, &entries) || entries > (MAXULONG / 4))
    {
        return NULL;
    }

    ULONG chains = 1;

    while (chains < entries)
    {
        chains <<= 1;
    }

    const SIZE_T filesOffset = sizeof(DIRECTORY_INFO);
    const SIZE_T subDirsOffset = filesOffset + (FileCount * sizeof(DIRECTORY_FILE_METADATA));
    const SIZE_T indexOffset = subDirsOffset + (SubDirCount * sizeof(DIRECTORY_SUBDIR_METADATA));
    const SIZE_T namesOffset = indexOffset + ((chains + entries) * sizeof(ULONG));
    SIZE_T bytes = 0;

    if (!HttpCheckedAddSizeT(namesOffset, NameBytes, &bytes))
    {
        return NULL;
    }

    PDIRECTORY_INFO dirInfo = ExAllocatePoolZero(PagedPool, bytes, 'DBLR');

    if (!dirInfo)
    {
        return NULL;
    }

    dirInfo->FilesOffset = filesOffset;
    dirInfo->SubDirsOffset = subDirsOffset;
    dirInfo->IndexOffset = indexOffset;
    dirInfo->NamesOffset = namesOffset;
    dirInfo->FileCount = FileCount;
    dirInfo->SubDirCount = SubDirCount;
    dirInfo->Bytes = bytes;
    dirInfo->RefCount = 1;
    dirInfo->IndexMask = chains - 1;

    return dirInfo;
}

VOID BlorgIndexDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    PULONG links = HttpListingLinks(DirInfo);

    for (SIZE_T entry = DirInfo->FileCount + DirInfo->SubDirCount; entry > 0; entry--)
    {
        UNICODE_STRING name;
        HttpListingEntryName(DirInfo, entry - 1, &name);

        PULONG chain = HttpListingChain(DirInfo, &name);

        links[entry - 1] = *chain;
        *chain = C_CAST(ULONG, entry);
    }
}

BOOLEAN BlorgFindDirectoryEntry(PDIRECTORY_INFO DirInfo, const UNICODE_STRING* Name, PSIZE_T Entry)
{
    PULONG links = HttpListingLinks(DirInfo);

    for (ULONG next = *HttpListingChain(DirInfo, Name); 0 != next; next = links[next - 1])
    {
        UNICODE_STRING entryName;
        HttpListingEntryName(DirInfo, next - 1, &entryName);

        if (RtlEqualUnicodeString(&entryName, Name, TRUE))
        {
            *Entry = next - 1;
            return TRUE;
        }
    }

    return FALSE;
}

static NTSTATUS HttpDecodeName(flatbuffers_string_t Utf8, PWCH* Cursor, PWCH* Name, PSIZE_T NameLength)
{
    ULONG nameBytes = 0;
    NTSTATUS status = RtlUTF8ToUnicodeN(
        *Cursor,
        (MAX_NAME_LEN - 1) * sizeof(WCHAR),
        &nameBytes,
        Utf8,
        C_CAST(ULONG, flatbuffers_string_len(Utf8)));

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    *Name = *Cursor;
    *NameLength = nameBytes / sizeof(WCHAR);
    *Cursor += *NameLength + 1;

    return STATUS_SUCCESS;
}

static NTSTATUS HttpDecodeListing(BlorgMetaFlat_Directory_table_t Directory, SIZE_T BodyLen, BOOLEAN NoStore, PDIRECTORY_INFO* OutDirInfo)
{
    BlorgMetaFlat_SubdirectoryMetadata_vec_t flatSubdirEntries = BlorgMetaFlat_Directory_subdirectories(Directory);
    SIZE_T subdirCount = (flatSubdirEntries) ? BlorgMetaFlat_SubdirectoryMetadata_vec_len(flatSubdirEntries) : 0;

    BlorgMetaFlat_FileEntryMetadata_vec_t flatFileEntries = BlorgMetaFlat_Directory_files(Directory);
    SIZE_T filesCount = (flatFileEntries) ? BlorgMetaFlat_FileEntryMetadata_vec_len(flatFileEntries) : 0;

    if (!HttpListingCountsAreCredible(subdirCount, filesCount, BodyLen))
    {
        BLORGFS_PRINT("HttpDecodeListing() - implausible entry counts for a %Iu byte body\n", BodyLen);
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T nameBytes = 0;

    for (SIZE_T i = 0; i < filesCount + subdirCount; ++i)
    {
        flatbuffers_string_t name = NULL;

        if (i < filesCount)
        {
            BlorgMetaFlat_FileEntryMetadata_table_t flatFileEntry = BlorgMetaFlat_FileEntryMetadata_vec_at(flatFileEntries, i);
            name = flatFileEntry ? BlorgMetaFlat_FileEntryMetadata_name(flatFileEntry) : NULL;
        }
        else
        {
            BlorgMetaFlat_SubdirectoryMetadata_table_t flatSubdirEntry = BlorgMetaFlat_SubdirectoryMetadata_vec_at(flatSubdirEntries, i - filesCount);
            name = flatSubdirEntry ? BlorgMetaFlat_SubdirectoryMetadata_name(flatSubdirEntry) : NULL;
        }

        if (!name || 0 == flatbuffers_string_len(name) ||
            !HttpCheckedAddSizeT(nameBytes, (flatbuffers_string_len(name) + 1) * sizeof(WCHAR), &nameBytes))
        {
            BLORGFS_PRINT("HttpDecodeListing() - failed\n");
            return STATUS_INVALID_PARAMETER;
        }
    }

    PDIRECTORY_INFO dirInfo = BlorgAllocateDirectoryInfo(filesCount, subdirCount, nameBytes);

    if (!dirInfo)
    {
        BLORGFS_PRINT("HttpDecodeListing() - failed entries alloc\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PWCH cursor = C_CAST(PWCH, C_CAST(PUCHAR, dirInfo) + dirInfo->NamesOffset);

    for (SIZE_T i = 0; i < filesCount; ++i)
    {
        BlorgMetaFlat_FileEntryMetadata_table_t flatFileEntry = BlorgMetaFlat_FileEntryMetadata_vec_at(flatFileEntries, i);
        PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(dirInfo, i);

        NTSTATUS status = HttpDecodeName(BlorgMetaFlat_FileEntryMetadata_name(flatFileEntry), &cursor, &file->Name, &file->NameLength);

        if (!NT_SUCCESS(status))
        {
            BLORGFS_PRINT("HttpDecodeListing() - file name conversion failed: %8lx\n", status);
            ExFreePool(dirInfo);
            return status;
        }

        file->Size = BlorgMetaFlat_FileEntryMetadata_size(flatFileEntry);
        file->CreationTime = BlorgMetaFlat_FileEntryMetadata_created(flatFileEntry);
        file->LastAccessedTime = BlorgMetaFlat_FileEntryMetadata_accessed(flatFileEntry);
        file->LastModifiedTime = BlorgMetaFlat_FileEntryMetadata_modified(flatFileEntry);
    }

    for (SIZE_T i = 0; i < subdirCount; ++i)
    {
        BlorgMetaFlat_SubdirectoryMetadata_table_t flatSubdirEntry = BlorgMetaFlat_SubdirectoryMetadata_vec_at(flatSubdirEntries, i);
        PDIRECTORY_SUBDIR_METADATA sub = BlorgGetSubDirEntry(dirInfo, i);

        NTSTATUS status = HttpDecodeName(BlorgMetaFlat_SubdirectoryMetadata_name(flatSubdirEntry), &cursor, &sub->Name, &sub->NameLength);

        if (!NT_SUCCESS(status))
        {
            BLORGFS_PRINT("HttpDecodeListing() - subdir name conversion failed: %8lx\n", status);
            ExFreePool(dirInfo);
            return status;
        }

        sub->CreationTime = BlorgMetaFlat_SubdirectoryMetadata_created(flatSubdirEntry);
        sub->LastAccessedTime = BlorgMetaFlat_SubdirectoryMetadata_accessed(flatSubdirEntry);
        sub->LastModifiedTime = BlorgMetaFlat_SubdirectoryMetadata_modified(flatSubdirEntry);
    }

    BlorgIndexDirectoryInfo(dirInfo);

    dirInfo->NoStore = NoStore;

    *OutDirInfo = dirInfo;
    return STATUS_SUCCESS;
}

// Several descendants can point at one table, so the total needs its own bound.
#define HTTP_SUBTREE_MAX_ENTRIES 65536u

static VOID HttpDecodeDescendants(BlorgMetaFlat_Directory_table_t Directory, SIZE_T BodyLen, ULONG MaxEntries, PDIRECTORY_INFO Root)
{
    BlorgMetaFlat_Descendant_vec_t flatDescendants = BlorgMetaFlat_Directory_descendants(Directory);
    SIZE_T count = flatDescendants ? BlorgMetaFlat_Descendant_vec_len(flatDescendants) : 0;
    const SIZE_T cap = min(MaxEntries, HTTP_SUBTREE_MAX_ENTRIES);

    count = min(count, cap);

    if (0 == count)
    {
        return;
    }

    PDIRECTORY_DESCENDANT descendants = ExAllocatePoolZero(PagedPool, count * sizeof(DIRECTORY_DESCENDANT), 'DBLR');

    if (!descendants)
    {
        return;
    }

    SIZE_T decoded = 0;
    SIZE_T entries = 0;

    for (; decoded < count; ++decoded)
    {
        BlorgMetaFlat_Descendant_table_t flatDescendant = BlorgMetaFlat_Descendant_vec_at(flatDescendants, decoded);
        BlorgMetaFlat_Directory_table_t flatListing = flatDescendant ? BlorgMetaFlat_Descendant_listing(flatDescendant) : NULL;

        if (!flatListing)
        {
            break;
        }

        ULONG parent = BlorgMetaFlat_Descendant_parent(flatDescendant);
        ULONG subDir = BlorgMetaFlat_Descendant_subdirectory(flatDescendant);

        PDIRECTORY_INFO parentListing = (0 == parent) ? Root :
            (parent <= decoded) ? descendants[parent - 1].Listing : NULL;

        if (!parentListing || subDir >= parentListing->SubDirCount)
        {
            break;
        }

        PDIRECTORY_INFO listing = NULL;

        if (!NT_SUCCESS(HttpDecodeListing(flatListing, BodyLen, Root->NoStore, &listing)))
        {
            break;
        }

        entries += listing->FileCount + listing->SubDirCount;

        if (entries > cap)
        {
            BlorgReleaseDirectoryInfo(listing);
            break;
        }

        descendants[decoded].Listing = listing;
        descendants[decoded].Parent = parent;
        descendants[decoded].SubDir = subDir;
    }

    if (0 == decoded)
    {
        ExFreePool(descendants);
        return;
    }

    Root->Descendants = descendants;
    Root->DescendantCount = decoded;
}

static NTSTATUS HttpDeserializeDirectoryInfo(HTTP_CONTEXT* Ctx, PDIRECTORY_INFO* OutDirInfo)
{
    PCHAR body = Ctx->Buffer + Ctx->BodyOffset;
    SIZE_T bodyLen = Ctx->ContentLength;

    if (0 == bodyLen)
    {
        BLORGFS_PRINT("HttpDeserializeDirectoryInfo() - empty body\n");
        return STATUS_INVALID_PARAMETER;
    }

    PCHAR alignedBuffer = HttpAlignBodyInPlace(body, bodyLen);

    int verifyCode = BlorgMetaFlat_Directory_verify_as_root(alignedBuffer, bodyLen);

    if (flatcc_verify_ok != verifyCode)
    {
        BLORGFS_PRINT("HttpDeserializeDirectoryInfo() - %s\n", flatcc_verify_error_string(verifyCode));
        return STATUS_INVALID_PARAMETER;
    }

    BlorgMetaFlat_Directory_table_t directory = BlorgMetaFlat_Directory_as_root(alignedBuffer);

    if (!directory)
    {
        BLORGFS_PRINT("HttpDeserializeDirectoryInfo() - directory knackered\n");
        return STATUS_INVALID_PARAMETER;
    }

    PDIRECTORY_INFO dirInfo = NULL;
    NTSTATUS status = HttpDecodeListing(directory, bodyLen, Ctx->NoStore, &dirInfo);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    HttpDecodeDescendants(directory, bodyLen, Ctx->SubtreeEntries, dirInfo);

    *OutDirInfo = dirInfo;
    return STATUS_SUCCESS;
}

static NTSTATUS HttpDeserializeDirectoryEntryInfo(HTTP_CONTEXT* Ctx, PDIRECTORY_ENTRY_METADATA DirEntryInfo)
{
    PCHAR body = Ctx->Buffer + Ctx->BodyOffset;
    SIZE_T bodyLen = Ctx->ContentLength;

    if (0 == bodyLen)
    {
        BLORGFS_PRINT("HttpDeserializeDirectoryEntryInfo() - empty body\n");
        return STATUS_INVALID_PARAMETER;
    }

    PCHAR alignedBuffer = HttpAlignBodyInPlace(body, bodyLen);

    int verifyCode = BlorgMetaFlat_DirectoryEntryMetadata_verify_as_root(alignedBuffer, bodyLen);

    if (flatcc_verify_ok != verifyCode)
    {
        BLORGFS_PRINT("HttpDeserializeDirectoryEntryInfo() - %s\n", flatcc_verify_error_string(verifyCode));
        return STATUS_INVALID_PARAMETER;
    }

    BlorgMetaFlat_DirectoryEntryMetadata_table_t dirEntMeta = BlorgMetaFlat_DirectoryEntryMetadata_as_root(alignedBuffer);

    if (!dirEntMeta)
    {
        return STATUS_INVALID_PARAMETER;
    }

    DirEntryInfo->Size = BlorgMetaFlat_DirectoryEntryMetadata_size(dirEntMeta);
    DirEntryInfo->CreationTime = BlorgMetaFlat_DirectoryEntryMetadata_created(dirEntMeta);
    DirEntryInfo->LastAccessedTime = BlorgMetaFlat_DirectoryEntryMetadata_accessed(dirEntMeta);
    DirEntryInfo->LastModifiedTime = BlorgMetaFlat_DirectoryEntryMetadata_modified(dirEntMeta);
    DirEntryInfo->IsDirectory = BlorgMetaFlat_DirectoryEntryMetadata_directory(dirEntMeta);
    DirEntryInfo->NoStore = Ctx->NoStore;

    return STATUS_SUCCESS;
}

static NTSTATUS HttpDeserializeChangeBatch(HTTP_CONTEXT* Ctx, PCHANGE_BATCH* OutBatch)
{
    PCHAR body = Ctx->Buffer + Ctx->BodyOffset;
    SIZE_T bodyLen = Ctx->ContentLength;

    if (0 == bodyLen)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PCHAR alignedBuffer = HttpAlignBodyInPlace(body, bodyLen);

    int verifyCode = BlorgMetaFlat_ChangeBatch_verify_as_root(alignedBuffer, bodyLen);

    if (flatcc_verify_ok != verifyCode)
    {
        return STATUS_INVALID_PARAMETER;
    }

    BlorgMetaFlat_ChangeBatch_table_t flatBatch = BlorgMetaFlat_ChangeBatch_as_root(alignedBuffer);

    if (!flatBatch)
    {
        return STATUS_INVALID_PARAMETER;
    }

    const flatbuffers_string_vec_t lists[] =
    {
        BlorgMetaFlat_ChangeBatch_modified(flatBatch),
        BlorgMetaFlat_ChangeBatch_created(flatBatch),
        BlorgMetaFlat_ChangeBatch_removed(flatBatch)
    };

    const CHANGE_KIND kinds[] = { ChangeModified, ChangeCreated, ChangeRemoved };

    C_ASSERT(ARRAYSIZE(lists) == ARRAYSIZE(kinds));

    BOOLEAN reset = BlorgMetaFlat_ChangeBatch_reset(flatBatch);
    SIZE_T count = 0;
    SIZE_T pathBytes = 0;

    for (SIZE_T k = 0; k < ARRAYSIZE(lists) && !reset; ++k)
    {
        SIZE_T listLength = lists[k] ? flatbuffers_string_vec_len(lists[k]) : 0;

        count += listLength;

        for (SIZE_T i = 0; i < listLength && count <= CHANGE_BATCH_MAX_ENTRIES; ++i)
        {
            pathBytes += flatbuffers_string_len(flatbuffers_string_vec_at(lists[k], i));
        }

        reset = (count > CHANGE_BATCH_MAX_ENTRIES) || (pathBytes > CHANGE_BATCH_MAX_PATH_BYTES);
    }

    if (reset)
    {
        count = 0;
        pathBytes = 0;
    }

    SIZE_T allocationSize = sizeof(CHANGE_BATCH) +
        (count * sizeof(CHANGE_ENTRY)) +
        ((count + pathBytes) * sizeof(WCHAR));

    PCHANGE_BATCH batch = ExAllocatePoolZero(PagedPool, allocationSize, 'CBLR');

    if (!batch)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    batch->Epoch = BlorgMetaFlat_ChangeBatch_epoch(flatBatch);
    batch->Generation = BlorgMetaFlat_ChangeBatch_generation(flatBatch);
    batch->Reset = reset;
    batch->Entries = C_CAST(PCHANGE_ENTRY, batch + 1);
    batch->Count = count;

    PWCH cursor = C_CAST(PWCH, batch->Entries + count);
    SIZE_T entry = 0;

    for (SIZE_T k = 0; k < ARRAYSIZE(lists) && entry < count; ++k)
    {
        SIZE_T listLength = lists[k] ? flatbuffers_string_vec_len(lists[k]) : 0;

        for (SIZE_T i = 0; i < listLength; ++i, ++entry)
        {
            flatbuffers_string_t path = flatbuffers_string_vec_at(lists[k], i);
            SIZE_T pathLength = flatbuffers_string_len(path);
            ULONG convertedBytes = 0;

            cursor[0] = L'\\';

            if (0 != pathLength)
            {
                NTSTATUS status = RtlUTF8ToUnicodeN(
                    cursor + 1,
                    C_CAST(ULONG, pathLength * sizeof(WCHAR)),
                    &convertedBytes,
                    path,
                    C_CAST(ULONG, pathLength));

                if (!NT_SUCCESS(status))
                {
                    ExFreePool(batch);
                    return status;
                }
            }

            SIZE_T pathChars = 1 + (convertedBytes / sizeof(WCHAR));

            if (pathChars * sizeof(WCHAR) > MAXUSHORT)
            {
                ExFreePool(batch);
                return STATUS_INVALID_PARAMETER;
            }

            for (SIZE_T c = 1; c < pathChars; ++c)
            {
                if (L'/' == cursor[c])
                {
                    cursor[c] = L'\\';
                }
            }

            batch->Entries[entry].Kind = kinds[k];
            batch->Entries[entry].Path.Buffer = cursor;
            batch->Entries[entry].Path.Length = C_CAST(USHORT, pathChars * sizeof(WCHAR));
            batch->Entries[entry].Path.MaximumLength = batch->Entries[entry].Path.Length;

            cursor += pathChars;
        }
    }

    *OutBatch = batch;
    return STATUS_SUCCESS;
}

static VOID HttpFreeContext(HTTP_CONTEXT* Ctx)
{
    if (Ctx->WorkItem)
    {
        IoFreeWorkItem(Ctx->WorkItem);
    }

    if (Ctx->RequestBuffer)
    {
        ExFreePool(Ctx->RequestBuffer);
    }

    BOOLEAN bufferOwnedByCaller =
        (Ctx->Operation == HttpOpFileRead) && NT_SUCCESS(Ctx->FinalStatus) && !Ctx->TargetMdl;

    if (Ctx->Buffer && !bufferOwnedByCaller)
    {
        ExFreePool(Ctx->Buffer);
    }

    if (Ctx->TlsSendRecord)
    {
        ExFreePool(Ctx->TlsSendRecord);
    }

    if (Ctx->TlsSendPlaintext)
    {
        ExFreePool(Ctx->TlsSendPlaintext);
    }

    ExFreePool(Ctx);

    HttpReleaseActive();
}

static NTSTATUS HttpGrowBufferIfNeeded(HTTP_CONTEXT* Ctx, SIZE_T RequiredCapacity)
{
    if (RequiredCapacity <= Ctx->Capacity)
    {
        return STATUS_SUCCESS;
    }

    if (RequiredCapacity > MAXULONG)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PCHAR newBuffer = BlorgReallocateBufferUninitialized(
        Ctx->Buffer,
        Ctx->Length,
        NonPagedPoolNx,
        RequiredCapacity,
        HTTP_TAG);

    if (newBuffer == Ctx->Buffer)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Ctx->Buffer = newBuffer;
    Ctx->Capacity = C_CAST(ULONG, RequiredCapacity);

    return STATUS_SUCCESS;
}

static NTSTATUS HttpEncryptRequestRecord(HTTP_CONTEXT* Ctx, PCHAR* SendBufferOut, ULONG* SendLengthOut)
{
    ULONG innerLen = Ctx->RequestLength + 1;
    ULONG recordLen = innerLen + TLS_TAG_LEN;

    if (innerLen > TLS_RECORD_CIPHERTEXT_MAX - TLS_TAG_LEN)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (Ctx->TlsSendPlaintextCapacity < innerLen)
    {
        if (Ctx->TlsSendPlaintext)
        {
            ExFreePool(Ctx->TlsSendPlaintext);
        }

        Ctx->TlsSendPlaintext = ExAllocatePoolZero(NonPagedPoolNx, innerLen, HTTP_TAG);
        Ctx->TlsSendPlaintextCapacity = Ctx->TlsSendPlaintext ? innerLen : 0;

        if (!Ctx->TlsSendPlaintext)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    ULONG recordAllocSize = 5 + recordLen;

    if (recordAllocSize < 5)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (Ctx->TlsSendRecordCapacity < recordAllocSize)
    {
        if (Ctx->TlsSendRecord)
        {
            ExFreePool(Ctx->TlsSendRecord);
        }

        Ctx->TlsSendRecord = ExAllocatePoolZero(NonPagedPoolNx, recordAllocSize, HTTP_TAG);
        Ctx->TlsSendRecordCapacity = Ctx->TlsSendRecord ? recordAllocSize : 0;

        if (!Ctx->TlsSendRecord)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    RtlCopyMemory(Ctx->TlsSendPlaintext, Ctx->RequestBuffer, Ctx->RequestLength);
    Ctx->TlsSendPlaintext[Ctx->RequestLength] = 0x17;

    Ctx->TlsSendRecord[0] = 0x17;
    Ctx->TlsSendRecord[1] = 0x03;
    Ctx->TlsSendRecord[2] = 0x03;
    Ctx->TlsSendRecord[3] = C_CAST(UCHAR, recordLen >> 8);
    Ctx->TlsSendRecord[4] = C_CAST(UCHAR, recordLen & 0xFF);

    NTSTATUS status = BlorgTlsAeadEncryptKeyed(
        Ctx->Socket->Tls.WriteKeyHandle, Ctx->Socket->Tls.WriteIv, Ctx->Socket->Tls.WriteSeq,
        C_CAST(PUCHAR, Ctx->TlsSendRecord), 5,
        C_CAST(PUCHAR, Ctx->TlsSendPlaintext), innerLen,
        C_CAST(PUCHAR, Ctx->TlsSendRecord) + 5, C_CAST(PUCHAR, Ctx->TlsSendRecord) + 5 + innerLen);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    Ctx->Socket->Tls.WriteSeq++;

    *SendBufferOut = Ctx->TlsSendRecord;
    *SendLengthOut = 5 + recordLen;
    return STATUS_SUCCESS;
}

// File reads never bounce: their callbacks run at DISPATCH_LEVEL.
static BOOLEAN HttpMustBounceToPassive(const HTTP_CONTEXT* Ctx)
{
    return HttpOpFileRead != Ctx->Operation && KeGetCurrentIrql() > PASSIVE_LEVEL;
}

static BOOLEAN HttpNeedsWorkItem(HTTP_OPERATION Operation)
{
    return HttpOpFileRead != Operation || global.TlsEnabled;
}

static VOID HttpKick(HTTP_CONTEXT* Ctx)
{
    switch (Ctx->Stage)
    {
        case HttpStageAcquireSocket:
        {
            BOOLEAN forceFresh = C_CAST(BOOLEAN, Ctx->ConnectionSource == HttpConnectionFresh);

            if (forceFresh && (DISPATCH_LEVEL <= KeGetCurrentIrql()))
            {
                if (!Ctx->WorkItem)
                {
                    Ctx->WorkItem = IoAllocateWorkItem(global.FileSystemDeviceObject);
                }

                if (!Ctx->WorkItem)
                {
                    HttpComplete(Ctx, STATUS_INSUFFICIENT_RESOURCES);
                    break;
                }

                IoQueueWorkItem(Ctx->WorkItem, HttpAcquireSocketWorker, DelayedWorkQueue, Ctx);
                break;
            }

            NTSTATUS result = BlorgAcquireReusableWskSocketAsync(
                C_CAST(PSOCKADDR, &Ctx->RemoteAddress),
                forceFresh,
                HttpOnSocket,
                Ctx);

            if (!NT_SUCCESS(result) && STATUS_PENDING != result)
            {
                HttpComplete(Ctx, result);
            }
            break;
        }

        case HttpStageTlsHandshake:
        {
            if (KeGetCurrentIrql() > PASSIVE_LEVEL)
            {
                if (!Ctx->WorkItem)
                {
                    HttpComplete(Ctx, STATUS_INSUFFICIENT_RESOURCES);
                    break;
                }

                IoQueueWorkItem(Ctx->WorkItem, HttpTlsHandshakeWorker, DelayedWorkQueue, Ctx);
            }
            else
            {
                BlorgTlsStartHandshakeAsync(Ctx->Socket, HttpOnTlsHandshakeComplete, Ctx);
            }
            break;
        }

        case HttpStageSendRequest:
        {
            if (0 == Ctx->SendQpc)
            {
                Ctx->SendQpc = BlorgStatisticsNow();
            }

            PCHAR sendBuffer = Ctx->RequestBuffer;
            ULONG sendLength = Ctx->RequestLength;
            NTSTATUS result;

            if (TlsHandshakeComplete == Ctx->Socket->Tls.State)
            {
                result = HttpEncryptRequestRecord(Ctx, &sendBuffer, &sendLength);

                if (!NT_SUCCESS(result))
                {
                    HttpComplete(Ctx, result);
                    break;
                }
            }

            Ctx->SendIssuedQpc = BlorgStatisticsNow();

            result = BlorgSendWskAsync(
                Ctx->Socket,
                sendBuffer,
                sendLength,
                WSK_FLAG_NODELAY,
                HttpOnSend,
                Ctx);

            if (STATUS_PENDING != result)
            {
                HttpComplete(Ctx, result);
            }
            break;
        }

        case HttpStageReceive:
        {
            HttpIssueReceiveDispatch(Ctx);
            break;
        }

        case HttpStageReadResponse:
        {
            HttpReadResponse(Ctx);
            break;
        }

        case HttpStageDispatch:
        {
            HttpDispatch(Ctx);
            break;
        }

        case HttpStageComplete:
        {
            HttpComplete(Ctx, STATUS_SUCCESS);
            break;
        }

        case HttpStageFailed:
        {
            HttpComplete(Ctx, Ctx->FinalStatus);
            break;
        }

        default:
        {
            HttpComplete(Ctx, STATUS_INVALID_PARAMETER);
            break;
        }
    }
}

static VOID HttpFail(HTTP_CONTEXT* Ctx, NTSTATUS Status)
{
    BLORGFS_LOG("HttpFail: operation=%d stage=%d source=%d status=0x%08lX\n",
        Ctx->Operation, Ctx->Stage, Ctx->ConnectionSource, Status);

    Ctx->Stage = HttpStageFailed;
    Ctx->FinalStatus = Status;
    HttpKick(Ctx);
}

// Only before any response byte: the peer may have closed an idle connection.
static BOOLEAN HttpTryRetryReusedConnection(HTTP_CONTEXT* Ctx)
{
    if (HttpConnectionReused != Ctx->ConnectionSource || 0 != Ctx->Length)
    {
        return FALSE;
    }

    BLORGFS_PRINT("HttpTryRetryReusedConnection: reused connection failed pre-response, retrying fresh\n");

    BLORGFS_STAT_INC(KeepAliveRetries);

    if (Ctx->Socket)
    {
        BlorgCloseWskSocketAsync(Ctx->Socket);
        Ctx->Socket = NULL;
    }

    Ctx->ConnectionSource = HttpConnectionFresh;

    Ctx->Length = 0;
    Ctx->BodyOffset = 0;
    Ctx->ContentLength = 0;
    Ctx->BodyEndOffset = 0;
    Ctx->HeaderCount = 0;
    Ctx->StatusCode = 0;

    Ctx->Stage = HttpStageAcquireSocket;
    HttpKick(Ctx);
    return TRUE;
}

static VOID HttpFailOrRetryReusedConnection(HTTP_CONTEXT* Ctx, NTSTATUS Status)
{
    if (HttpTryRetryReusedConnection(Ctx))
    {
        return;
    }

    HttpFail(Ctx, Status);
}

static VOID HttpOnSocket(NTSTATUS Status, PKSOCKET Socket, BOOLEAN Reused, PVOID CompletionContext)
{
    HTTP_CONTEXT* ctx = C_CAST(HTTP_CONTEXT*, CompletionContext);

    if (STATUS_IO_TIMEOUT == Status && ctx->ConnectTimeouts + 1 < HTTP_CONNECT_ATTEMPTS)
    {
        BLORGFS_STAT_INC(ConnectRetries);
        ctx->ConnectTimeouts++;
        ctx->ConnectionSource = HttpConnectionFresh;
        ctx->Stage = HttpStageAcquireSocket;
        HttpKick(ctx);
        return;
    }

    if (!NT_SUCCESS(Status))
    {
        HttpFail(ctx, Status);
        return;
    }

    ctx->Socket = Socket;
    ctx->ConnectionSource = Reused ? HttpConnectionReused : HttpConnectionFresh;
    ctx->SocketQpc = BlorgStatisticsNow();

    if (global.TlsEnabled && TlsHandshakeComplete != Socket->Tls.State)
    {
        ctx->Stage = HttpStageTlsHandshake;
    }
    else
    {
        ctx->Stage = HttpStageSendRequest;
    }

    HttpKick(ctx);
}

static VOID HttpTlsHandshakeWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    HTTP_CONTEXT* ctx = C_CAST(HTTP_CONTEXT*, Context);
    BlorgTlsStartHandshakeAsync(ctx->Socket, HttpOnTlsHandshakeComplete, ctx);
}

static VOID HttpAcquireSocketWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    HttpKick(C_CAST(HTTP_CONTEXT*, Context));
}

static VOID HttpOnTlsHandshakeComplete(NTSTATUS Status, PVOID CallerContext)
{
    HTTP_CONTEXT* ctx = C_CAST(HTTP_CONTEXT*, CallerContext);

    if (!NT_SUCCESS(Status))
    {
        HttpFailOrRetryReusedConnection(ctx, Status);
        return;
    }

    ctx->Stage = HttpStageSendRequest;
    HttpKick(ctx);
}

// The request is not freed here: a dead pooled connection shows only on the
// receive, which resends it.
static VOID HttpOnSend(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID CompletionContext)
{
    UNREFERENCED_PARAMETER(BytesTransferred);

    HTTP_CONTEXT* ctx = C_CAST(HTTP_CONTEXT*, CompletionContext);

    if (!NT_SUCCESS(Status))
    {
        HttpFailOrRetryReusedConnection(ctx, Status);
        return;
    }

    ctx->SendDoneQpc = BlorgStatisticsNow();
    ctx->Stage = HttpStageReceive;
    HttpKick(ctx);
}

// WSK can complete each receive inline, so every chunk can deepen the stack.

#define HTTP_STACK_SAFETY_MARGIN  (PAGE_SIZE * 2)
#define HTTP_STACK_EXPAND_SIZE    (PAGE_SIZE * 8)

static VOID HttpIssueReceiveExpandedCallout(PVOID Parameter)
{
    HttpIssueReceive(C_CAST(HTTP_CONTEXT*, Parameter));
}

static VOID HttpIssueReceiveDispatch(HTTP_CONTEXT* Ctx)
{
    if (TlsHandshakeComplete == Ctx->Socket->Tls.State)
    {
        HttpIssueTlsReceive(Ctx);
    }
    else
    {
        HttpIssueReceive(Ctx);
    }
}

static VOID HttpIssueReceive(HTTP_CONTEXT* Ctx)
{
    SIZE_T remainingStack = IoGetRemainingStackSize();

    if (remainingStack < HTTP_STACK_SAFETY_MARGIN)
    {
        NTSTATUS expandResult = KeExpandKernelStackAndCalloutEx(
            HttpIssueReceiveExpandedCallout,
            Ctx,
            HTTP_STACK_EXPAND_SIZE,
            FALSE,
            NULL);

        if (!NT_SUCCESS(expandResult))
        {
            BLORGFS_PRINT(
                "HttpIssueReceive() - KeExpandKernelStackAndCalloutEx failed: 0x%X\n",
                expandResult);

            HttpComplete(Ctx, STATUS_INSUFFICIENT_RESOURCES);
            return;
        }

        return;
    }

    NTSTATUS result;

    if (0 == Ctx->BodyOffset)
    {
        if (Ctx->Length == Ctx->Capacity)
        {
            NTSTATUS growResult = HttpGrowBufferIfNeeded(Ctx, C_CAST(SIZE_T, Ctx->Capacity) + PAGE_SIZE);

            if (!NT_SUCCESS(growResult))
            {
                HttpComplete(Ctx, growResult);
                return;
            }
        }

        result = BlorgReceiveWskAsync(
            Ctx->Socket,
            Ctx->Buffer + Ctx->Length,
            Ctx->Capacity - Ctx->Length,
            0,
            HttpOnReceive,
            Ctx);
    }
    else if (Ctx->TargetMdl)
    {
        result = BlorgReceiveWskAsyncMdl(
            Ctx->Socket,
            Ctx->TargetMdl,
            Ctx->Length - C_CAST(ULONG, Ctx->BodyOffset),
            C_CAST(ULONG, Ctx->BodyEndOffset) - Ctx->Length,
            WSK_FLAG_WAITALL,
            HttpOnReceive,
            Ctx);
    }
    else
    {
        result = BlorgReceiveWskAsync(
            Ctx->Socket,
            Ctx->Buffer + Ctx->Length,
            C_CAST(ULONG, Ctx->BodyEndOffset) - Ctx->Length,
            WSK_FLAG_WAITALL,
            HttpOnReceive,
            Ctx);
    }

    if (STATUS_PENDING != result)
    {
        HttpComplete(Ctx, result);
    }
}

static VOID HttpOnReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID CompletionContext)
{
    HTTP_CONTEXT* ctx = C_CAST(HTTP_CONTEXT*, CompletionContext);

    if (!NT_SUCCESS(Status))
    {
        HttpFailOrRetryReusedConnection(ctx, Status);
        return;
    }

    if (0 == BytesTransferred && (0 == ctx->BodyOffset || ctx->Length < ctx->BodyEndOffset))
    {
        HttpFailOrRetryReusedConnection(ctx, STATUS_CONNECTION_DISCONNECTED);
        return;
    }

    ctx->Length += C_CAST(ULONG, BytesTransferred);

    ctx->Stage = HttpStageReadResponse;
    HttpKick(ctx);
}

static VOID HttpIssueTlsReceiveExpandedCallout(PVOID Parameter)
{
    HttpIssueTlsReceive(C_CAST(HTTP_CONTEXT*, Parameter));
}

static VOID HttpIssueTlsReceive(HTTP_CONTEXT* Ctx)
{
    SIZE_T remainingStack = IoGetRemainingStackSize();

    if (remainingStack < HTTP_STACK_SAFETY_MARGIN)
    {
        NTSTATUS expandResult = KeExpandKernelStackAndCalloutEx(
            HttpIssueTlsReceiveExpandedCallout,
            Ctx,
            HTTP_STACK_EXPAND_SIZE,
            FALSE,
            NULL);

        if (!NT_SUCCESS(expandResult))
        {
            HttpComplete(Ctx, STATUS_INSUFFICIENT_RESOURCES);
        }

        return;
    }

    PKSOCKET socket = Ctx->Socket;

    NTSTATUS accumulatorStatus = BlorgEnsureTlsRecvBuffer(socket);

    if (!NT_SUCCESS(accumulatorStatus))
    {
        HttpComplete(Ctx, accumulatorStatus);
        return;
    }

    for (;;)
    {
        PUCHAR record = socket->TlsRecvBuffer + socket->TlsRecvOffset;
        ULONG buffered = socket->TlsRecvLength - socket->TlsRecvOffset;

        if (buffered < 5)
        {
            break;
        }

        UCHAR recordType = record[0];
        ULONG declaredLen = (C_CAST(ULONG, record[3]) << 8) | C_CAST(ULONG, record[4]);

        if (0x15 == recordType)
        {
            HttpFailOrRetryReusedConnection(Ctx, STATUS_CONNECTION_RESET);
            return;
        }

        if (declaredLen > TLS_RECORD_CIPHERTEXT_MAX ||
            (0x17 != recordType && 0x14 != recordType))
        {
            HttpFailOrRetryReusedConnection(Ctx, STATUS_INVALID_PARAMETER);
            return;
        }

        if (buffered < 5 + declaredLen)
        {
            break;
        }

        if (0x14 == recordType)
        {
            socket->TlsRecvOffset += 5 + declaredLen;
            continue;
        }

        if (declaredLen < TLS_TAG_LEN + 1)
        {
            HttpFailOrRetryReusedConnection(Ctx, STATUS_INVALID_PARAMETER);
            return;
        }

        ULONG innerLen = declaredLen - TLS_TAG_LEN;
        PUCHAR plaintext;
        PUCHAR spillDest = NULL;
        ULONG spillRoom = 0;

        if (Ctx->TargetMdl && Ctx->BodyOffset)
        {
            if (Ctx->Length > Ctx->BodyEndOffset)
            {
                HttpFail(Ctx, STATUS_INVALID_PARAMETER);
                return;
            }

            PVOID targetVa = MmGetSystemAddressForMdlSafe(Ctx->TargetMdl, NormalPagePriority | MdlMappingNoExecute);

            if (!targetVa)
            {
                HttpFail(Ctx, STATUS_INSUFFICIENT_RESOURCES);
                return;
            }

            ULONG mdlRoom = C_CAST(ULONG, Ctx->BodyEndOffset) - Ctx->Length;
            PUCHAR mdlDest = C_CAST(PUCHAR, targetVa) + (Ctx->Length - C_CAST(ULONG, Ctx->BodyOffset));

            if (innerLen <= mdlRoom)
            {
                plaintext = mdlDest;
            }
            else
            {
                plaintext = socket->TlsPlaintextScratch;
                spillDest = mdlDest;
                spillRoom = mdlRoom;
            }
        }
        else
        {
            NTSTATUS growResult = HttpGrowBufferIfNeeded(Ctx, C_CAST(SIZE_T, Ctx->Length) + innerLen);

            if (!NT_SUCCESS(growResult))
            {
                HttpFail(Ctx, growResult);
                return;
            }

            plaintext = C_CAST(PUCHAR, Ctx->Buffer) + Ctx->Length;
        }

        NTSTATUS decStatus = BlorgTlsAeadDecryptKeyed(
            socket->Tls.ReadKeyHandle, socket->Tls.ReadIv, socket->Tls.ReadSeq,
            record, 5,
            record + 5, innerLen, record + 5 + innerLen,
            plaintext);

        if (!NT_SUCCESS(decStatus))
        {
            HttpFailOrRetryReusedConnection(Ctx, decStatus);
            return;
        }

        socket->Tls.ReadSeq++;
        socket->TlsRecvOffset += 5 + declaredLen;

        BLORGFS_STAT_INC(TlsRecordsDecrypted);
        BLORGFS_STAT_ADD(TlsBytesDecrypted, innerLen);

        UCHAR contentType;
        ULONG contentLen;

        if (!BlorgTlsStripInnerPlaintext(plaintext, innerLen, &contentType, &contentLen))
        {
            HttpFailOrRetryReusedConnection(Ctx, STATUS_INVALID_PARAMETER);
            return;
        }

        if (0x16 == contentType)
        {
            continue;
        }

        if (0x17 != contentType)
        {
            HttpFailOrRetryReusedConnection(Ctx, STATUS_INVALID_PARAMETER);
            return;
        }

        if (spillDest)
        {
            if (contentLen > spillRoom)
            {
                HttpFail(Ctx, STATUS_INVALID_PARAMETER);
                return;
            }

            RtlCopyMemory(spillDest, socket->TlsPlaintextScratch, contentLen);
        }

        Ctx->Length += contentLen;

        if (0 == Ctx->BodyOffset || Ctx->Length >= Ctx->BodyEndOffset)
        {
            Ctx->Stage = HttpStageReadResponse;
            HttpKick(Ctx);
            return;
        }
    }

    if (socket->TlsRecvOffset == socket->TlsRecvLength)
    {
        socket->TlsRecvLength = 0;
        socket->TlsRecvOffset = 0;
    }
    else if (socket->TlsRecvOffset &&
        (BlorgSocketTlsRecvCapacity - socket->TlsRecvLength) < (5 + TLS_RECORD_CIPHERTEXT_MAX))
    {
        RtlMoveMemory(
            socket->TlsRecvBuffer,
            socket->TlsRecvBuffer + socket->TlsRecvOffset,
            socket->TlsRecvLength - socket->TlsRecvOffset);

        socket->TlsRecvLength -= socket->TlsRecvOffset;
        socket->TlsRecvOffset = 0;
    }

    BLORGFS_STAT_INC(TlsBulkReceives);

    NTSTATUS result = BlorgReceiveWskAsyncMdl(
        socket,
        socket->TlsRecvMdl,
        socket->TlsRecvLength,
        BlorgSocketTlsRecvCapacity - socket->TlsRecvLength,
        0,
        HttpOnTlsReceive,
        Ctx);

    if (STATUS_PENDING != result)
    {
        HttpComplete(Ctx, result);
    }
}

static VOID HttpOnTlsReceive(NTSTATUS Status, ULONG_PTR BytesTransferred, PVOID CompletionContext)
{
    HTTP_CONTEXT* ctx = C_CAST(HTTP_CONTEXT*, CompletionContext);

    if (!NT_SUCCESS(Status))
    {
        HttpFailOrRetryReusedConnection(ctx, Status);
        return;
    }

    if (0 == BytesTransferred)
    {
        HttpFailOrRetryReusedConnection(ctx, STATUS_CONNECTION_DISCONNECTED);
        return;
    }

    ctx->Socket->TlsRecvLength += C_CAST(ULONG, BytesTransferred);

    HttpIssueTlsReceive(ctx);
}

static NTSTATUS HttpStatusToNtStatus(int StatusCode)
{
    switch (StatusCode)
    {
    case 404:
        return STATUS_OBJECT_NAME_NOT_FOUND;
    case 403:
        return STATUS_ACCESS_DENIED;
    case 416:
        return STATUS_END_OF_FILE;
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

static VOID HttpReadResponse(HTTP_CONTEXT* Ctx)
{
    BOOLEAN headersJustParsed = (0 == Ctx->BodyOffset);

    if (headersJustParsed)
    {
        NTSTATUS parseStatus = HttpParseHeaders(Ctx);

        if (STATUS_BUFFER_TOO_SMALL == parseStatus)
        {
            HttpIssueReceiveDispatch(Ctx);
            return;
        }

        if (!NT_SUCCESS(parseStatus))
        {
            HttpFail(Ctx, parseStatus);
            return;
        }

        if (Ctx->StatusCode != Ctx->ExpectedStatusCode)
        {
            HttpFail(Ctx, HttpStatusToNtStatus(Ctx->StatusCode));
            return;
        }

        if (HttpOpFileRead == Ctx->Operation && Ctx->ContentLength != Ctx->ExpectedContentLength)
        {
            BLORGFS_PRINT(
                "HttpOnReceive() - Content-Length %Iu does not match requested range size %Iu, rejecting\n",
                Ctx->ContentLength,
                Ctx->ExpectedContentLength);

            HttpFail(Ctx, STATUS_INVALID_PARAMETER);
            return;
        }

        Ctx->HeadersQpc = BlorgStatisticsNow();
    }

    if (Ctx->Length > Ctx->BodyEndOffset)
    {
        BLORGFS_PRINT(
            "HttpReadResponse() - peer sent %Iu bytes for a response ending at %Iu, rejecting\n",
            C_CAST(SIZE_T, Ctx->Length),
            Ctx->BodyEndOffset);

        HttpFail(Ctx, STATUS_INVALID_PARAMETER);
        return;
    }

    if (headersJustParsed)
    {
        if (Ctx->TargetMdl)
        {
            SIZE_T spill = Ctx->Length - Ctx->BodyOffset;

            if (spill)
            {
                PVOID targetVa = MmGetSystemAddressForMdlSafe(
                    Ctx->TargetMdl,
                    NormalPagePriority | MdlMappingNoExecute);

                if (!targetVa)
                {
                    HttpFail(Ctx, STATUS_INSUFFICIENT_RESOURCES);
                    return;
                }

                RtlCopyMemory(targetVa, Ctx->Buffer + Ctx->BodyOffset, spill);
            }
        }
        else
        {
            if (HttpOpFileRead != Ctx->Operation)
            {
                SIZE_T alignedBodyOffset = (Ctx->BodyOffset + 7) & ~C_CAST(SIZE_T, 7);

                if (alignedBodyOffset != Ctx->BodyOffset)
                {
                    SIZE_T alignedBodyEnd;

                    if (!HttpCheckedAddSizeT(alignedBodyOffset, Ctx->ContentLength, &alignedBodyEnd))
                    {
                        HttpFail(Ctx, STATUS_INVALID_PARAMETER);
                        return;
                    }

                    NTSTATUS alignGrowResult = HttpGrowBufferIfNeeded(Ctx, alignedBodyEnd + 1);

                    if (!NT_SUCCESS(alignGrowResult))
                    {
                        HttpFail(Ctx, alignGrowResult);
                        return;
                    }

                    RtlMoveMemory(
                        Ctx->Buffer + alignedBodyOffset,
                        Ctx->Buffer + Ctx->BodyOffset,
                        Ctx->Length - Ctx->BodyOffset);

                    Ctx->Length += C_CAST(ULONG, alignedBodyOffset - Ctx->BodyOffset);
                    Ctx->BodyOffset = alignedBodyOffset;
                    Ctx->BodyEndOffset = alignedBodyEnd;
                }
            }

            NTSTATUS growResult = HttpGrowBufferIfNeeded(Ctx, Ctx->BodyEndOffset + 1);

            if (!NT_SUCCESS(growResult))
            {
                HttpFail(Ctx, growResult);
                return;
            }
        }
    }

    if (Ctx->Length < Ctx->BodyEndOffset)
    {
        HttpIssueReceiveDispatch(Ctx);
        return;
    }

    BlorgReleaseReusableWskSocket(Ctx->Socket);
    Ctx->Socket = NULL;

    Ctx->Stage = HttpStageDispatch;
    HttpKick(Ctx);
}

static NTSTATUS HttpParseHeaders(HTTP_CONTEXT* Ctx)
{
    const char* msg;
    SIZE_T msgLen;
    SIZE_T headerCount = HTTP_MAX_HEADERS;

    int bytesProcessed = phr_parse_response(
        Ctx->Buffer,
        Ctx->Length,
        &Ctx->MinorVersion,
        &Ctx->StatusCode,
        &msg,
        &msgLen,
        Ctx->Headers,
        &headerCount,
        0);

    if (-2 == bytesProcessed)
    {
        return (Ctx->Length >= HTTP_MAX_HEADER_BYTES)
            ? STATUS_INVALID_NETWORK_RESPONSE
            : STATUS_BUFFER_TOO_SMALL;
    }

    if (bytesProcessed < 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Ctx->HeaderCount = headerCount;
    Ctx->BodyOffset = C_CAST(SIZE_T, bytesProcessed);

    SIZE_T contentLength = 0;
    NTSTATUS status = HttpGetContentLengthFromHeaders(Ctx->Headers, Ctx->HeaderCount, &contentLength);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if (contentLength > HTTP_MAX_CONTENT_LENGTH)
    {
        BLORGFS_PRINT(
            "HttpParseHeaders() - Content-Length %Iu exceeds policy maximum %Iu, rejecting\n",
            contentLength,
            C_CAST(SIZE_T, HTTP_MAX_CONTENT_LENGTH));

        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T bodyEndOffset;

    if (!HttpCheckedAddSizeT(Ctx->BodyOffset, contentLength, &bodyEndOffset))
    {
        BLORGFS_PRINT("HttpParseHeaders() - BodyOffset + ContentLength overflow, rejecting\n");
        return STATUS_INVALID_PARAMETER;
    }

    Ctx->ContentLength = contentLength;
    Ctx->BodyEndOffset = bodyEndOffset;
    Ctx->NoStore = (HttpOpDirInfo == Ctx->Operation || HttpOpFileInfo == Ctx->Operation) &&
        HttpForbidsStoring(Ctx->Headers, Ctx->HeaderCount);
    Ctx->HasVersion = (HttpOpFileRead == Ctx->Operation) &&
        HttpParseFileVersion(Ctx->Headers, Ctx->HeaderCount, &Ctx->VersionSize, &Ctx->VersionTime);

    return STATUS_SUCCESS;
}

static VOID HttpDispatchInline(HTTP_CONTEXT* Ctx)
{
    NTSTATUS result = STATUS_SUCCESS;

    switch (Ctx->Operation)
    {
    case HttpOpDirInfo:
    {
        PDIRECTORY_INFO dirInfo = NULL;
        result = HttpDeserializeDirectoryInfo(Ctx, &dirInfo);

        if (NT_SUCCESS(result))
        {
            Ctx->Completion.DirInfo.Routine(STATUS_SUCCESS, dirInfo, Ctx->CallerContext);
            Ctx->Completion.DirInfo.Routine = NULL;
        }

        break;
    }

    case HttpOpFileInfo:
    {
        DIRECTORY_ENTRY_METADATA dirEntInfo = { 0 };
        result = HttpDeserializeDirectoryEntryInfo(Ctx, &dirEntInfo);

        if (NT_SUCCESS(result))
        {
            Ctx->Completion.FileInfo.Routine(STATUS_SUCCESS, &dirEntInfo, Ctx->CallerContext);
            Ctx->Completion.FileInfo.Routine = NULL;
        }

        break;
    }

    case HttpOpFileRead:
    {
        FILE_BUFFER fileBuffer =
        {
            .BodyBuffer = Ctx->TargetMdl ? NULL : Ctx->Buffer + Ctx->BodyOffset,
            .BodyBufferSize = Ctx->ContentLength,
            .BaseAddress = Ctx->TargetMdl ? NULL : Ctx->Buffer,
            .VersionSize = Ctx->VersionSize,
            .VersionTime = Ctx->VersionTime,
            .HasVersion = Ctx->HasVersion
        };

        Ctx->Completion.FileRead.Routine(STATUS_SUCCESS, &fileBuffer, Ctx->CallerContext);
        Ctx->Completion.FileRead.Routine = NULL;

        break;
    }

    case HttpOpChanges:
    {
        PCHANGE_BATCH batch = NULL;
        result = HttpDeserializeChangeBatch(Ctx, &batch);

        if (NT_SUCCESS(result))
        {
            Ctx->Completion.Changes.Routine(STATUS_SUCCESS, batch, Ctx->CallerContext);
            Ctx->Completion.Changes.Routine = NULL;
        }

        break;
    }
    }

    if (!NT_SUCCESS(result))
    {
        HttpFail(Ctx, result);
        return;
    }

    Ctx->Stage = HttpStageComplete;
    HttpKick(Ctx);
}

static VOID HttpDispatchWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    HttpDispatchInline(Context);
}

static VOID HttpDispatch(HTTP_CONTEXT* Ctx)
{
    if (HttpMustBounceToPassive(Ctx))
    {
        IoQueueWorkItem(Ctx->WorkItem, HttpDispatchWorker, DelayedWorkQueue, Ctx);
        return;
    }

    HttpDispatchInline(Ctx);
}

static VOID HttpCompleteWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    HTTP_CONTEXT* ctx = Context;

    HttpComplete(ctx, ctx->FinalStatus);
}

static VOID HttpComplete(HTTP_CONTEXT* Ctx, NTSTATUS Status)
{
    Ctx->FinalStatus = Status;

    if (HttpMustBounceToPassive(Ctx))
    {
        IoQueueWorkItem(Ctx->WorkItem, HttpCompleteWorker, DelayedWorkQueue, Ctx);
        return;
    }

    PBLORGFS_STATISTICS statsBlock = BlorgStatisticsForCurrentProcessor();

    if (statsBlock && HttpOpFileRead == Ctx->Operation && 0 != Ctx->HeadersQpc)
    {
        if (0 != Ctx->SendQpc)
        {
            BlorgStatisticsRecordLatency(
                &statsBlock->FetchPreSendSumUs,
                &statsBlock->FetchPreSendMaxUs,
                NULL,
                Ctx->SendQpc - Ctx->IssueQpc);
        }

        if (0 != Ctx->SocketQpc)
        {
            BlorgStatisticsRecordLatency(
                &statsBlock->FetchAcquireSumUs,
                &statsBlock->FetchAcquireMaxUs,
                NULL,
                Ctx->SocketQpc - Ctx->IssueQpc);

            if (HttpConnectionFresh == Ctx->ConnectionSource)
            {
                statsBlock->FetchFreshConnects++;

                BlorgStatisticsRecordLatency(
                    &statsBlock->FetchFreshAcquireSumUs,
                    &statsBlock->FetchFreshAcquireMaxUs,
                    NULL,
                    Ctx->SocketQpc - Ctx->IssueQpc);
            }
        }

        if (0 != Ctx->SendDoneQpc && 0 != Ctx->SendQpc)
        {
            BlorgStatisticsRecordLatency(
                &statsBlock->FetchSendSumUs,
                &statsBlock->FetchSendMaxUs,
                NULL,
                Ctx->SendDoneQpc - Ctx->SendQpc);

            BlorgStatisticsRecordLatency(
                &statsBlock->FetchWaitSumUs,
                &statsBlock->FetchWaitMaxUs,
                NULL,
                Ctx->HeadersQpc - Ctx->SendDoneQpc);
        }

        if (0 != Ctx->SendIssuedQpc && 0 != Ctx->SendQpc)
        {
            BlorgStatisticsRecordLatency(
                &statsBlock->FetchSendSubmitSumUs,
                &statsBlock->FetchSendSubmitMaxUs,
                NULL,
                Ctx->SendIssuedQpc - Ctx->SendQpc);
        }

        if (0 != Ctx->SendDoneQpc && 0 != Ctx->SendIssuedQpc)
        {
            BlorgStatisticsRecordLatency(
                &statsBlock->FetchSendSettleSumUs,
                &statsBlock->FetchSendSettleMaxUs,
                NULL,
                Ctx->SendDoneQpc - Ctx->SendIssuedQpc);
        }

        BlorgStatisticsRecordLatency(
            &statsBlock->FetchTtfbSumUs,
            &statsBlock->FetchTtfbMaxUs,
            NULL,
            Ctx->HeadersQpc - Ctx->IssueQpc);

        const LONG64 completedQpc = BlorgStatisticsNow();

        BlorgStatisticsRecordLatency(
            &statsBlock->FetchBodySumUs,
            &statsBlock->FetchBodyMaxUs,
            NULL,
            completedQpc - Ctx->HeadersQpc);

        statsBlock->FetchSplitSamples++;

        BlorgStatisticsRecordSlowFetch(
            completedQpc - Ctx->IssueQpc,
            (0 != Ctx->SocketQpc)
                ? Ctx->SocketQpc - Ctx->IssueQpc : 0,
            (0 != Ctx->SendDoneQpc && 0 != Ctx->SendQpc)
                ? Ctx->SendDoneQpc - Ctx->SendQpc : 0,
            (0 != Ctx->SendDoneQpc)
                ? Ctx->HeadersQpc - Ctx->SendDoneQpc : 0,
            Ctx->HeadersQpc - Ctx->IssueQpc,
            completedQpc - Ctx->HeadersQpc,
            Ctx->ExpectedContentLength,
            C_CAST(BOOLEAN, HttpConnectionFresh != Ctx->ConnectionSource));
    }

    ULONG64* latencySum = NULL;
    ULONG64* failures = NULL;

    if (statsBlock)
    {
        switch (Ctx->Operation)
        {
            case HttpOpDirInfo:
            {
                latencySum = &statsBlock->DirInfoLatencySumUs;
                failures = &statsBlock->DirInfoFailures;
                break;
            }
            case HttpOpFileInfo:
            {
                latencySum = &statsBlock->FileInfoLatencySumUs;
                failures = &statsBlock->FileInfoFailures;
                break;
            }
            default:
            {
                break;
            }
        }
    }

    if (latencySum && failures)
    {
        ULONG64 discardedMax = 0;

        BlorgStatisticsRecordLatency(
            latencySum,
            &discardedMax,
            NULL,
            BlorgStatisticsNow() - Ctx->IssueQpc);

        if (NT_SUCCESS(Status))
        {
            statsBlock->MetaDataReadBytes += Ctx->ContentLength;
        }
        else
        {
            (*failures)++;
        }
    }

    if (!NT_SUCCESS(Status))
    {
        switch (Ctx->Operation)
        {
            case HttpOpDirInfo:
            {
                if (Ctx->Completion.DirInfo.Routine)
                {
                    Ctx->Completion.DirInfo.Routine(Status, NULL, Ctx->CallerContext);
                }

                break;
            }
            case HttpOpFileInfo:
            {
                if (Ctx->Completion.FileInfo.Routine)
                {
                    Ctx->Completion.FileInfo.Routine(Status, NULL, Ctx->CallerContext);
                }

                break;
            }
            case HttpOpFileRead:
            {
                if (Ctx->Completion.FileRead.Routine)
                {
                    Ctx->Completion.FileRead.Routine(Status, NULL, Ctx->CallerContext);
                }

                break;
            }
            case HttpOpChanges:
            {
                if (Ctx->Completion.Changes.Routine)
                {
                    Ctx->Completion.Changes.Routine(Status, NULL, Ctx->CallerContext);
                }

                break;
            }
        }

        if (Ctx->Socket)
        {
            BlorgCloseWskSocketAsync(Ctx->Socket);
            Ctx->Socket = NULL;
        }
    }

    HttpFreeContext(Ctx);
}

#define HTTP_BUILD_REQUEST_FORMAT_STRING_MAX_BYTES 256

static NTSTATUS HttpBuildRequest(
    const ANSI_STRING* Target,
    const char* FormatString,
    SIZE_T ExtraDigitsBudget,
    SIZE_T StartOffset,
    SIZE_T EndOffsetInclusive,
    BOOLEAN IsRangedRequest,
    HTTP_CONTEXT* Ctx
)
{
    size_t remoteHostLength;
    NTSTATUS result = RtlStringCbLengthA(global.RemoteHostAnsi, BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES, &remoteHostLength);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    size_t formatStringLength;
    result = RtlStringCbLengthA(FormatString, HTTP_BUILD_REQUEST_FORMAT_STRING_MAX_BYTES, &formatStringLength);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    ULONG sendBufferSize = C_CAST(ULONG, formatStringLength) + 1 + Target->Length + C_CAST(ULONG, ExtraDigitsBudget) + C_CAST(ULONG, remoteHostLength);

    Ctx->RequestBuffer = ExAllocatePoolZero(NonPagedPoolNx, sendBufferSize, HTTP_REQUEST_TAG);

    if (!Ctx->RequestBuffer)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (IsRangedRequest)
    {
        result = RtlStringCbPrintfA(Ctx->RequestBuffer, sendBufferSize, FormatString, Target->Buffer, global.RemoteHostAnsi, StartOffset, EndOffsetInclusive);
    }
    else
    {
        result = RtlStringCbPrintfA(Ctx->RequestBuffer, sendBufferSize, FormatString, Target->Buffer, global.RemoteHostAnsi);
    }

    size_t requestLength = 0;

    if (NT_SUCCESS(result))
    {
        result = RtlStringCbLengthA(Ctx->RequestBuffer, sendBufferSize, &requestLength);
    }

    if (!NT_SUCCESS(result))
    {
        ExFreePool(Ctx->RequestBuffer);
        Ctx->RequestBuffer = NULL;
        return result;
    }

    Ctx->RequestLength = C_CAST(ULONG, requestLength);

    return STATUS_SUCCESS;
}

static NTSTATUS HttpBuildPathRequest(
    const UNICODE_STRING* Path,
    const char* FormatString,
    SIZE_T ExtraDigitsBudget,
    SIZE_T StartOffset,
    SIZE_T EndOffsetInclusive,
    BOOLEAN IsRangedRequest,
    HTTP_CONTEXT* Ctx
)
{
    ANSI_STRING encoded;
    NTSTATUS result = HttpUrlEncodePathToAnsi(Path, 0, &encoded);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    result = HttpBuildRequest(&encoded, FormatString, ExtraDigitsBudget, StartOffset, EndOffsetInclusive, IsRangedRequest, Ctx);

    ExFreePool(encoded.Buffer);

    return result;
}

#define HTTP_SUBTREE_QUERY_SUFFIX_BYTES 24

static NTSTATUS HttpBuildSubtreeRequest(const UNICODE_STRING* Path, ULONG Entries, const char* FormatString, HTTP_CONTEXT* Ctx)
{
    ANSI_STRING encoded;
    NTSTATUS result = HttpUrlEncodePathToAnsi(Path, HTTP_SUBTREE_QUERY_SUFFIX_BYTES, &encoded);

    if (!NT_SUCCESS(result))
    {
        return result;
    }

    const size_t suffixRoom = C_CAST(size_t, encoded.MaximumLength) - encoded.Length;
    size_t suffixLength = 0;

    result = RtlStringCbPrintfA(encoded.Buffer + encoded.Length, suffixRoom, "&subtree=%lu", Entries);

    if (NT_SUCCESS(result))
    {
        result = RtlStringCbLengthA(encoded.Buffer + encoded.Length, suffixRoom, &suffixLength);
    }

    if (NT_SUCCESS(result))
    {
        encoded.Length += C_CAST(USHORT, suffixLength);
        result = HttpBuildRequest(&encoded, FormatString, 0, 0, 0, FALSE, Ctx);
    }

    ExFreePool(encoded.Buffer);

    return result;
}

static HTTP_CONTEXT* HttpAllocateContext(HTTP_OPERATION Operation, int ExpectedStatusCode, SIZE_T InitialCapacity)
{
    if (!HttpAcquireActive())
    {
        return NULL;
    }

    HTTP_CONTEXT* ctx = ExAllocatePoolZero(NonPagedPoolNx, sizeof(HTTP_CONTEXT), HTTP_TAG);

    if (!ctx)
    {
        HttpReleaseActive();
        return NULL;
    }

    ctx->Buffer = ExAllocatePoolUninitialized(NonPagedPoolNx, InitialCapacity, HTTP_TAG);

    if (!ctx->Buffer)
    {
        ExFreePool(ctx);
        HttpReleaseActive();
        return NULL;
    }

    if (HttpNeedsWorkItem(Operation))
    {
        ctx->WorkItem = IoAllocateWorkItem(global.FileSystemDeviceObject);

        if (!ctx->WorkItem)
        {
            ExFreePool(ctx->Buffer);
            ExFreePool(ctx);
            HttpReleaseActive();
            return NULL;
        }
    }

    ctx->Capacity = C_CAST(ULONG, InitialCapacity);
    ctx->IssueQpc = BlorgStatisticsNow();
    ctx->Operation = Operation;
    ctx->ExpectedStatusCode = ExpectedStatusCode;
    ctx->Stage = HttpStageAcquireSocket;

    RtlCopyMemory(&ctx->RemoteAddress, global.RemoteAddressInfo->ai_addr, global.RemoteAddressInfo->ai_addrlen);

    return ctx;
}

NTSTATUS BlorgHttpGetDirectoryInfo(
    const UNICODE_STRING* Path,
    ULONG SubtreeEntries,
    PBLORG_DIRINFO_COMPLETION CompletionRoutine,
    PVOID CallerContext
)
{
    if (!Path || 0 == Path->Length || !Path->Buffer || !CompletionRoutine)
    {
        return STATUS_INVALID_PARAMETER;
    }

    HTTP_CONTEXT* ctx = HttpAllocateContext(HttpOpDirInfo, 200, HTTP_INITIAL_RECV_CAPACITY);

    if (!ctx)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->Completion.DirInfo.Routine = CompletionRoutine;
    ctx->CallerContext = CallerContext;
    ctx->SubtreeEntries = SubtreeEntries;

    BLORGFS_STAT_INC(DirInfoRequests);
    BLORGFS_STAT_INC(MetaDataDiskReads);

    static const char requestFormat[] =
        "GET /get_dir_info?path=%hs HTTP/1.1\r\n"
        "Host: %hs\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";

    NTSTATUS result = (0 == SubtreeEntries) ?
        HttpBuildPathRequest(Path, requestFormat, 0, 0, 0, FALSE, ctx) :
        HttpBuildSubtreeRequest(Path, SubtreeEntries, requestFormat, ctx);

    if (!NT_SUCCESS(result))
    {
        ctx->FinalStatus = result;
        HttpFreeContext(ctx);
        return result;
    }

    HttpKick(ctx);
    return STATUS_PENDING;
}

NTSTATUS BlorgHttpGetFileInformation(
    const UNICODE_STRING* Path,
    PBLORG_FILEINFO_COMPLETION CompletionRoutine,
    PVOID CallerContext
)
{
    if (!Path || 0 == Path->Length || !Path->Buffer || !CompletionRoutine)
    {
        return STATUS_INVALID_PARAMETER;
    }

    HTTP_CONTEXT* ctx = HttpAllocateContext(HttpOpFileInfo, 200, PAGE_SIZE);

    if (!ctx)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->Completion.FileInfo.Routine = CompletionRoutine;
    ctx->CallerContext = CallerContext;

    BLORGFS_STAT_INC(FileInfoRequests);
    BLORGFS_STAT_INC(MetaDataDiskReads);

    static const char requestFormat[] =
        "GET /get_dir_entry_info?path=%hs HTTP/1.1\r\n"
        "Host: %hs\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";

    NTSTATUS result = HttpBuildPathRequest(Path, requestFormat, 0, 0, 0, FALSE, ctx);

    if (!NT_SUCCESS(result))
    {
        ctx->FinalStatus = result;
        HttpFreeContext(ctx);
        return result;
    }

    HttpKick(ctx);
    return STATUS_PENDING;
}

#define HTTP_CHANGES_QUERY_MAX_BYTES 64

NTSTATUS BlorgHttpGetChanges(
    ULONG64 Epoch,
    ULONG64 Since,
    PBLORG_CHANGES_COMPLETION CompletionRoutine,
    PVOID CallerContext
)
{
    if (!CompletionRoutine)
    {
        return STATUS_INVALID_PARAMETER;
    }

    HTTP_CONTEXT* ctx = HttpAllocateContext(HttpOpChanges, 200, HTTP_INITIAL_RECV_CAPACITY);

    if (!ctx)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->Completion.Changes.Routine = CompletionRoutine;
    ctx->CallerContext = CallerContext;

    CHAR queryBuffer[HTTP_CHANGES_QUERY_MAX_BYTES];
    size_t queryLength = 0;
    NTSTATUS result = RtlStringCbPrintfA(queryBuffer, sizeof(queryBuffer), "epoch=%I64u&since=%I64u", Epoch, Since);

    if (NT_SUCCESS(result))
    {
        result = RtlStringCbLengthA(queryBuffer, sizeof(queryBuffer), &queryLength);
    }

    if (!NT_SUCCESS(result))
    {
        ctx->FinalStatus = result;
        HttpFreeContext(ctx);
        return result;
    }

    ANSI_STRING query;
    query.Buffer = queryBuffer;
    query.Length = C_CAST(USHORT, queryLength);
    query.MaximumLength = C_CAST(USHORT, sizeof(queryBuffer));

    static const char requestFormat[] =
        "GET /get_changes?%hs HTTP/1.1\r\n"
        "Host: %hs\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";

    result = HttpBuildRequest(&query, requestFormat, 0, 0, 0, FALSE, ctx);

    if (!NT_SUCCESS(result))
    {
        ctx->FinalStatus = result;
        HttpFreeContext(ctx);
        return result;
    }

    HttpKick(ctx);
    return STATUS_PENDING;
}

static NTSTATUS HttpGetFileCommon(
    const UNICODE_STRING* Path,
    SIZE_T StartOffset,
    SIZE_T Length,
    PMDL TargetMdl,
    PBLORG_FILEREAD_COMPLETION CompletionRoutine,
    PVOID CallerContext
)
{
    if (!Path || 0 == Path->Length || !Path->Buffer || !CompletionRoutine || 0 == Length)
    {
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T endOffsetExclusive;

    if (!HttpCheckedAddSizeT(StartOffset, Length, &endOffsetExclusive) || 0 == endOffsetExclusive)
    {
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T capacity = HTTP_MDL_INITIAL_RECV_CAPACITY;

    if (!TargetMdl && !HttpCheckedAddSizeT(Length, HTTP_MDL_INITIAL_RECV_CAPACITY, &capacity))
    {
        return STATUS_INVALID_PARAMETER;
    }

    HTTP_CONTEXT* ctx = HttpAllocateContext(HttpOpFileRead, 206, capacity);

    if (!ctx)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->TargetMdl = TargetMdl;
    ctx->Completion.FileRead.Routine = CompletionRoutine;
    ctx->CallerContext = CallerContext;
    ctx->ExpectedContentLength = Length;

    static const char requestFormat[] =
        "GET /get_file?path=%hs HTTP/1.1\r\n"
        "Host: %hs\r\n"
        "Connection: keep-alive\r\n"
        "Range: bytes=%zu-%zu\r\n"
        "\r\n";

    const SIZE_T ULLONG_MAX_DIGITS = 20;

    NTSTATUS result = HttpBuildPathRequest(
        Path,
        requestFormat,
        ULLONG_MAX_DIGITS * 2,
        StartOffset,
        endOffsetExclusive - 1,
        TRUE,
        ctx);

    if (!NT_SUCCESS(result))
    {
        ctx->FinalStatus = result;
        HttpFreeContext(ctx);
        return result;
    }

    HttpKick(ctx);
    return STATUS_PENDING;
}

NTSTATUS BlorgHttpGetFile(
    const UNICODE_STRING* Path,
    SIZE_T StartOffset,
    SIZE_T Length,
    PBLORG_FILEREAD_COMPLETION CompletionRoutine,
    PVOID CallerContext
)
{
    return HttpGetFileCommon(Path, StartOffset, Length, NULL, CompletionRoutine, CallerContext);
}

NTSTATUS BlorgHttpGetFileMdl(
    const UNICODE_STRING* Path,
    SIZE_T StartOffset,
    SIZE_T Length,
    PMDL TargetMdl,
    PBLORG_FILEREAD_COMPLETION CompletionRoutine,
    PVOID CallerContext
)
{
    if (!TargetMdl)
    {
        return STATUS_INVALID_PARAMETER;
    }

    return HttpGetFileCommon(Path, StartOffset, Length, TargetMdl, CompletionRoutine, CallerContext);
}

VOID BlorgReferenceDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    InterlockedIncrement(&DirInfo->RefCount);
}

VOID BlorgReleaseDirectoryInfo(PDIRECTORY_INFO DirInfo)
{
    if (DirInfo && 0 == InterlockedDecrement(&DirInfo->RefCount))
    {
        BlorgReleaseDescendants(DirInfo->Descendants, DirInfo->DescendantCount);
        ExFreePool(DirInfo);
    }
}

PDIRECTORY_DESCENDANT BlorgTakeDescendants(PDIRECTORY_INFO DirInfo, PSIZE_T Count)
{
    PDIRECTORY_DESCENDANT descendants = DirInfo->Descendants;

    *Count = DirInfo->DescendantCount;
    DirInfo->Descendants = NULL;
    DirInfo->DescendantCount = 0;

    return descendants;
}

VOID BlorgReleaseDescendants(PDIRECTORY_DESCENDANT Descendants, SIZE_T Count)
{
    if (!Descendants)
    {
        return;
    }

    for (SIZE_T i = 0; i < Count; ++i)
    {
        BlorgReleaseDirectoryInfo(Descendants[i].Listing);
    }

    ExFreePool(Descendants);
}

VOID BlorgFreeHttpFile(PFILE_BUFFER FileBuffer)
{
    if (FileBuffer && FileBuffer->BaseAddress)
    {
        ExFreePool(FileBuffer->BaseAddress);
    }
}

VOID BlorgFreeChangeBatch(PCHANGE_BATCH Batch)
{
    if (Batch)
    {
        ExFreePool(Batch);
    }
}

NTSTATUS BlorgGetHttpAddrInfo(const UNICODE_STRING* NodeName, const UNICODE_STRING* ServiceName, const ADDRINFOEXW* Hints, PADDRINFOEXW* RemoteAddrInfo)
{
    return BlorgGetWskAddrInfo(NodeName, ServiceName, Hints, RemoteAddrInfo);
}

VOID BlorgFreeHttpAddrInfo(PADDRINFOEXW AddrInfo)
{
    BlorgFreeWskAddrInfo(AddrInfo);
}

NTSTATUS BlorgInitialiseHttpClient(VOID)
{
    KeInitializeEvent(&HttpDrainEvent, NotificationEvent, FALSE);

    return BlorgInitialiseWskClient();
}

VOID BlorgDrainHttpClient(VOID)
{
    HttpReleaseActive();

    KeWaitForSingleObject(&HttpDrainEvent, Executive, KernelMode, FALSE, NULL);
}

VOID BlorgCleanupHttpClient(VOID)
{
    BlorgCleanupWskClient();
}
