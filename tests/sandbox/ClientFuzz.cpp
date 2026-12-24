extern "C" {
#include "SandboxSocket.h"
}

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

namespace
{
    int CompletionCalls = 0;
    NTSTATUS CompletionStatus = STATUS_SUCCESS;

    void OnFileRead(NTSTATUS Status, PFILE_BUFFER FileBuffer, PVOID CallerContext)
    {
        (void)FileBuffer;
        (void)CallerContext;

        CompletionCalls++;
        CompletionStatus = Status;
    }

    void OnDirInfo(NTSTATUS Status, PDIRECTORY_INFO DirInfo, PVOID CallerContext)
    {
        (void)CallerContext;

        CompletionCalls++;
        CompletionStatus = Status;

        if (DirInfo)
        {
            BlorgReleaseDirectoryInfo(DirInfo);
        }
    }

    const size_t kMaxSteps = 64;

    SANDBOX_STEP Steps[kMaxSteps];
}

extern "C" int BlorgFuzzOnce(const unsigned char* Data, size_t Size)
{
    if (Size < 2)
    {
        return 0;
    }

    const unsigned char chunkMode = Data[0];
    const unsigned char* body = Data + 1;
    const size_t bodySize = Size - 1;

    SandboxInitialize();

    size_t stepCount = 0;
    size_t offset = 0;

    while (offset < bodySize && stepCount < kMaxSteps)
    {
        size_t take;

        switch (chunkMode & 0x03)
        {
            case 0:
            {
                take = bodySize - offset;
                break;
            }
            case 1:
            {
                take = 1;
                break;
            }
            case 2:
            {
                take = 7;
                break;
            }
            default:
            {
                take = 1 + (body[offset] % 29);
                break;
            }
        }

        if (take > bodySize - offset)
        {
            take = bodySize - offset;
        }

        Steps[stepCount].Kind = SandboxStepDeliver;
        Steps[stepCount].Data = body + offset;
        Steps[stepCount].Length = take;
        Steps[stepCount].Status = STATUS_SUCCESS;

        Steps[stepCount].Inline = ((chunkMode & 0x80) == 0) ? TRUE : FALSE;

        offset += take;
        stepCount++;
    }

    if (0 == stepCount)
    {
        SandboxCleanup();
        return 0;
    }

    SandboxSetPeerScript(Steps, stepCount);

    ShimSetRemainingStack(4096);

    unsigned char target[512];
    memset(target, 0, sizeof(target));

    PMDL mdl = ShimCreateMdl(target, sizeof(target));

    CompletionCalls = 0;

    wchar_t path[] = L"/fuzz/target.bin";
    UNICODE_STRING pathString;
    pathString.Buffer = path;
    pathString.Length = (USHORT)(wcslen(path) * sizeof(wchar_t));
    pathString.MaximumLength = pathString.Length;

    const bool fuzzDirectoryListing = (chunkMode & 0x04) != 0;

    PCHAR fileRequest = nullptr;

    if (!NT_SUCCESS(BlorgHttpBuildFileRequest(&pathString, &fileRequest)))
    {
        abort();
    }

    NTSTATUS status = fuzzDirectoryListing
        ? BlorgHttpGetDirectoryInfo(&pathString, 64, OnDirInfo, nullptr)
        : BlorgHttpGetFileMdl(fileRequest, 0, sizeof(target), mdl, OnFileRead, nullptr);

    SandboxDrainCompletions();
    ShimDrainWorkItems();

    int expected = (STATUS_PENDING == status) ? 1 : 0;

    if (CompletionCalls != expected)
    {
        fprintf(stderr, "[fuzz] completion contract violated: issue=0x%08lX callbacks=%d expected=%d\n",
            status, CompletionCalls, expected);
        abort();
    }

    ShimFreeMdl(mdl);
    ExFreePool(fileRequest);
    BlorgCleanupWskClient();
    SandboxCleanup();

    if (ShimPoolOutstanding() != 0)
    {
        fprintf(stderr, "[fuzz] %zu pool allocation(s) leaked\n", ShimPoolOutstanding());
        abort();
    }

    return 0;
}

#ifdef BLORGFS_LIBFUZZER

extern "C" int LLVMFuzzerTestOneInput(const unsigned char* Data, size_t Size)
{
    return BlorgFuzzOnce(Data, Size);
}

#else

namespace
{
    struct Seed
    {
        const char* Data;
        size_t Size;
    };

#define SEED(bytes) { bytes, sizeof(bytes) - 1 }

    const Seed kSeeds[] =
    {
        SEED("HTTP/1.1 206 Partial Content\r\nContent-Length: 8\r\n\r\nABCDEFGH"),
        SEED("HTTP/1.1 206 Partial Content\r\nContent-Length: 512\r\n\r\n"),
        SEED("HTTP/1.1 206 Partial Content\r\nContent-Length: 0\r\n\r\n"),
        SEED("HTTP/1.1 206 Partial Content\r\nContent-Length: 99999999999999999999\r\n\r\n"),
        SEED("HTTP/1.1 206 Partial Content\r\nContent-Length: -1\r\n\r\n"),
        SEED("HTTP/1.1 206 Partial Content\r\nContent-Length:\r\n\r\n"),
        SEED("HTTP/1.1 206 Partial Content\r\nContent-Length: 8\r\nContent-Length: 9\r\n\r\nABCDEFGH"),
        SEED("HTTP/1.1 200 OK\r\nContent-Length: 512\r\n\r\n"),
        SEED("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"),
        SEED("HTTP/1.1 999 Nonsense\r\nContent-Length: 1\r\n\r\nX"),
        SEED("HTTP/1.1 206\r\n\r\n"),
        SEED("\r\n\r\n"),
        SEED("HTTP/1.1 206 Partial Content\r\n\r\n"),
        SEED("NOT HTTP AT ALL"),
        SEED("HTTP/1.1 200 OK\r\nContent-Length: 144\r\n\r\n"
             "\x10\x00\x00\x00\x00\x00\x0a\x00\x0c\x00\x08\x00\x00\x00\x04\x00"
             "\x0a\x00\x00\x00\x08\x00\x00\x00\x0c\x00\x00\x00\x01\x00\x00\x00"
             "\x2c\x00\x00\x00\x01\x00\x00\x00\x0c\x00\x00\x00\x00\x00\x06\x00"
             "\x08\x00\x04\x00\x06\x00\x00\x00\x04\x00\x00\x00\x01\x00\x00\x00"
             "\x61\x00\x0a\x00\x08\x00\x00\x00\x00\x00\x04\x00\x0a\x00\x00\x00"
             "\x0c\x00\x00\x00\x08\x00\x08\x00\x00\x00\x04\x00\x08\x00\x00\x00"
             "\x04\x00\x00\x00\x01\x00\x00\x00\x0c\x00\x00\x00\x08\x00\x10\x00"
             "\x0c\x00\x04\x00\x08\x00\x00\x00\x00\x10\x00\x00\x00\x00\x00\x00"
             "\x04\x00\x00\x00\x05\x00\x00\x00\x63\x2e\x62\x69\x6e\x00\x00\x00"),
    };

#undef SEED

    unsigned int RandomState = 0x1234567u;

    unsigned int NextRandom()
    {
        RandomState = RandomState * 1664525u + 1013904223u;
        return RandomState >> 8;
    }

    void Mutate(unsigned char* Buffer, size_t* Size, size_t Capacity)
    {
        const unsigned int operations = 1 + (NextRandom() % 4);

        for (unsigned int i = 0; i < operations; ++i)
        {
            if (*Size == 0)
            {
                return;
            }

            switch (NextRandom() % 4)
            {
                case 0:
                {
                    Buffer[NextRandom() % *Size] = (unsigned char)(NextRandom() & 0xFF);
                    break;
                }
                case 1:
                {
                    if (*Size + 1 < Capacity)
                    {
                        size_t at = NextRandom() % *Size;
                        memmove(Buffer + at + 1, Buffer + at, *Size - at);
                        Buffer[at] = (unsigned char)(NextRandom() & 0xFF);
                        (*Size)++;
                    }
                    break;
                }
                case 2:
                {
                    size_t at = NextRandom() % *Size;
                    memmove(Buffer + at, Buffer + at + 1, *Size - at - 1);
                    (*Size)--;
                    break;
                }
                default:
                {
                    size_t at = NextRandom() % *Size;
                    Buffer[at] = (unsigned char)('0' + (NextRandom() % 10));
                    break;
                }
            }
        }
    }
}

int main(int argc, char** argv)
{
    unsigned long iterations = 200000;

    if (argc > 1)
    {
        iterations = strtoul(argv[1], nullptr, 10);
    }

    if (0 == iterations || argc > 2)
    {
        fprintf(stderr, "Usage: ClientFuzz [iterations], at least 1\n");
        return 1;
    }

    printf("=== BlorgFS HTTP client fuzz ===\n");
    printf("  %lu iterations over %zu seeds\n\n", iterations, sizeof(kSeeds) / sizeof(kSeeds[0]));

    const size_t capacity = 2048;
    unsigned char* buffer = (unsigned char*)malloc(capacity);

    for (unsigned long i = 0; i < iterations; ++i)
    {
        const Seed& seed = kSeeds[NextRandom() % (sizeof(kSeeds) / sizeof(kSeeds[0]))];

        size_t size = seed.Size;

        if (size + 1 > capacity)
        {
            size = capacity - 1;
        }

        buffer[0] = (unsigned char)(NextRandom() & 0xFF);
        memcpy(buffer + 1, seed.Data, size);

        size_t total = size + 1;

        Mutate(buffer, &total, capacity);

        BlorgFuzzOnce(buffer, total);

        if (0 == (i % 20000) && i > 0)
        {
            printf("  %lu iterations, no findings\n", i);
        }
    }

    free(buffer);

    printf("\n=== %lu iterations, no crash, no leak, no contract violation ===\n", iterations);

    return 0;
}

#endif
