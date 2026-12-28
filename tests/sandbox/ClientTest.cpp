#include "SubtreeResponse.h"

#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "SandboxSocket.h"
#include "TlsRecord.h"

}

#include "StatisticsEnvironment.h"

namespace
{

struct PoolFree
{
    void operator()(char* Block) const
    {
        ExFreePool(Block);
    }
};

std::unique_ptr<char, PoolFree> FileRequest(const UNICODE_STRING& Path)
{
    PCHAR request = nullptr;
    EXPECT_EQ(STATUS_SUCCESS, BlorgHttpBuildFileRequest(&Path, &request));
    return std::unique_ptr<char, PoolFree>(request);
}

struct ReadResult
{
    int Calls = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    SIZE_T Bytes = 0;
    BOOLEAN HasVersion = FALSE;
    ULONG64 VersionSize = 0;
    ULONG64 VersionTime = 0;
};

ReadResult LastRead;

void OnFileRead(NTSTATUS Status, PFILE_BUFFER FileBuffer, PVOID CallerContext)
{
    (void)CallerContext;

    LastRead.Calls++;
    LastRead.Status = Status;
    LastRead.Bytes = FileBuffer ? FileBuffer->BodyBufferSize : 0;
    LastRead.HasVersion = FileBuffer ? FileBuffer->HasVersion : FALSE;
    LastRead.VersionSize = FileBuffer ? FileBuffer->VersionSize : 0;
    LastRead.VersionTime = FileBuffer ? FileBuffer->VersionTime : 0;
}

struct FileInfoResult
{
    int Calls = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    DIRECTORY_ENTRY_METADATA Meta = {};
};

FileInfoResult LastFileInfo;

void OnFileInfo(NTSTATUS Status, const DIRECTORY_ENTRY_METADATA* FileInfo, PVOID CallerContext)
{
    (void)CallerContext;

    LastFileInfo.Calls++;
    LastFileInfo.Status = Status;

    if (FileInfo)
    {
        LastFileInfo.Meta = *FileInfo;
    }
}

struct ChangesResult
{
    int Calls = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    PCHANGE_BATCH Batch = nullptr;
};

ChangesResult LastChanges;

struct DirInfoResult
{
    int Calls = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    PDIRECTORY_INFO DirInfo = nullptr;
};

DirInfoResult LastDirInfo;

void OnDirInfo(NTSTATUS Status, PDIRECTORY_INFO DirInfo, PVOID CallerContext)
{
    (void)CallerContext;

    LastDirInfo.Calls++;
    LastDirInfo.Status = Status;
    LastDirInfo.DirInfo = DirInfo;
}

void OnChanges(NTSTATUS Status, PCHANGE_BATCH Batch, PVOID CallerContext)
{
    (void)CallerContext;

    LastChanges.Calls++;
    LastChanges.Status = Status;
    LastChanges.Batch = Batch;
}

UNICODE_STRING MakePath(wchar_t* literal)
{
    UNICODE_STRING path;
    path.Buffer = literal;
    path.Length = (USHORT)(wcslen(literal) * sizeof(wchar_t));
    path.MaximumLength = path.Length;
    return path;
}

#define DELIVER(bytes) \
    { SandboxStepDeliver, (const unsigned char*)(bytes), sizeof(bytes) - 1, STATUS_SUCCESS, TRUE }

#define CLOSE_STEP \
    { SandboxStepClose, nullptr, 0, STATUS_SUCCESS, TRUE }

class HttpClientTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        SandboxInitialize();
        LastRead = {};
        LastFileInfo = {};
        LastChanges = {};
        LastDirInfo = {};
    }

    void TearDown() override
    {
        SandboxDrainCompletions();
        ShimDrainWorkItems();
        BlorgCleanupWskClient();
        BlorgFreeChangeBatch(LastChanges.Batch);
        BlorgReleaseDirectoryInfo(LastDirInfo.DirInfo);

        EXPECT_EQ(0u, ShimPoolOutstanding()) << "pool allocation(s) leaked";
    }

    void Drain()
    {
        do
        {
            SandboxDrainCompletions();
        } while (ShimDrainWorkItems() > 0);
    }

    NTSTATUS Read(unsigned char* target, SIZE_T length, SIZE_T offset = 0)
    {
        Mdl = ShimCreateMdl(target, length);

        return BlorgHttpGetFileMdl("GET /get_file?path=%2Fmedia%2Ffile.bin HTTP/1.1\r\nRange: bytes=",
            offset, length, Mdl, OnFileRead, nullptr);
    }

    void Respond(const char* Headers, const void* Body, SIZE_T Length)
    {
        SIZE_T headerLength = strlen(Headers);

        Response.assign(Headers, Headers + headerLength);
        Response.insert(Response.end(), C_CAST(const unsigned char*, Body), C_CAST(const unsigned char*, Body) + Length);

        Step = { SandboxStepDeliver, Response.data(), Response.size(), STATUS_SUCCESS, TRUE };
        SandboxSetPeerScript(&Step, 1);
    }

    void FreeMdl()
    {
        if (Mdl)
        {
            ShimFreeMdl(Mdl);
            Mdl = nullptr;
        }
    }

    PMDL Mdl = nullptr;
    std::vector<unsigned char> Response;
    SANDBOX_STEP Step = {};
};

TEST_F(HttpClientTest, RangedReadSucceeds)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 8\r\n\r\nABCDEFGH")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    ASSERT_EQ(STATUS_PENDING, Read(target, sizeof(target)));

    Drain();

    EXPECT_TRUE(NT_SUCCESS(LastRead.Status));
    EXPECT_EQ(sizeof(target), LastRead.Bytes);
    EXPECT_EQ(0, memcmp(target, "ABCDEFGH", sizeof(target))) << "body did not land in the caller's MDL";
    EXPECT_EQ(1u, SandboxSocketsPooled()) << "a clean response should return its connection to the pool";
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, AFileReadCarriesTheVersionItsEntityTagNames)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nETag: \"5f5e1000.000003e8-2a\"\r\nContent-Length: 8\r\n\r\nABCDEFGH")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    ASSERT_EQ(STATUS_PENDING, Read(target, sizeof(target)));

    Drain();

    EXPECT_TRUE(NT_SUCCESS(LastRead.Status));
    EXPECT_TRUE(LastRead.HasVersion);
    EXPECT_EQ(0x2Aull, LastRead.VersionSize);
    EXPECT_EQ(1600000000ull * 10000000 + 116444736000000000ull + 10, LastRead.VersionTime);

    FreeMdl();
}

TEST_F(HttpClientTest, AWeakOrForeignEntityTagNamesNoVersion)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nETag: W/\"5f5e1000.000003e8-2a\"\r\nContent-Length: 8\r\n\r\nABCDEFGH"),
        DELIVER("HTTP/1.1 206 Partial Content\r\nETag: \"5f5e1000.3b9aca00-2a\"\r\nContent-Length: 8\r\n\r\nABCDEFGH"),
        DELIVER("HTTP/1.1 206 Partial Content\r\nETag: \"5f5e1000-2a\"\r\nContent-Length: 8\r\n\r\nABCDEFGH"),
        DELIVER("HTTP/1.1 206 Partial Content\r\nETag: \"d41d8cd98f00b204e9800998ecf8427e\"\r\nContent-Length: 8\r\n\r\nABCDEFGH")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    for (SIZE_T i = 0; i < RTL_NUMBER_OF(script); ++i)
    {
        unsigned char target[8] = {};

        LastRead = {};

        ASSERT_EQ(STATUS_PENDING, Read(target, sizeof(target)));

        Drain();

        EXPECT_TRUE(NT_SUCCESS(LastRead.Status)) << "response " << i;
        EXPECT_FALSE(LastRead.HasVersion) << "response " << i;

        FreeMdl();
    }

    EXPECT_EQ(1u, SandboxSocketsCreated()) << "every response should have come over the one pooled connection";
}

TEST_F(HttpClientTest, PeerSendingMoreBodyThanContentLengthMustNotOverrunTheCallerBuffer)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWXYZ"
                "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
                "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
                "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
                "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char canaried[512];
    memset(canaried, 0xAA, sizeof(canaried));

    const SIZE_T requested = 4;

    Read(canaried, requested);
    Drain();

    ASSERT_EQ(1, LastRead.Calls);
    ASSERT_EQ(STATUS_INVALID_PARAMETER, LastRead.Status);

    for (SIZE_T i = 0; i < sizeof(canaried); ++i)
    {
        ASSERT_EQ(0xAA, canaried[i])
            << "byte " << i << " was overwritten -- byte 0..3 must survive "
               "unwritten too; a peer that over-sends its declared Content-Length "
               "must not reach the caller's MDL at all";
    }

    FreeMdl();
}

TEST_F(HttpClientTest, ContentLengthNotMatchingRangeIsRejected)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4096\r\n\r\n")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_FALSE(NT_SUCCESS(LastRead.Status));
    EXPECT_EQ(0u, SandboxSocketsPooled()) << "a connection that misbehaved must not be pooled";
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, ContentLengthOverPolicyCeilingIsRejected)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 999999999999\r\n\r\n")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_FALSE(NT_SUCCESS(LastRead.Status));
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, ResponseWithManyHeadersIsStillParsed)
{
    std::string response = "HTTP/1.1 206 Partial Content\r\nContent-Length: 8\r\n";

    for (int i = 0; i < 20; ++i)
    {
        response += "X-Filler-" + std::to_string(i) + ": v\r\n";
    }

    response += "\r\nABCDEFGH";

    const SANDBOX_STEP script[] =
    {
        { SandboxStepDeliver, (const unsigned char*)response.data(), response.size(), STATUS_SUCCESS, TRUE }
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status)
        << "a well-formed response was rejected for carrying more headers than the array held";
    EXPECT_EQ(0, memcmp(target, "ABCDEFGH", sizeof(target)))
        << "the body must survive a header set that fills more of the array";

    FreeMdl();
}

TEST_F(HttpClientTest, DuplicateContentLengthIsRejected)
{
    static const SANDBOX_STEP shortFirst[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\nContent-Length: 8\r\n\r\nABCDEFGH")
    };

    static const SANDBOX_STEP longFirst[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 8\r\nContent-Length: 4\r\n\r\nABCDEFGH")
    };

    const SANDBOX_STEP* const scripts[] = { shortFirst, longFirst };

    for (const SANDBOX_STEP* script : scripts)
    {
        SandboxSetPeerScript(script, 1);

        LastRead = {};

        unsigned char target[8] = {};

        Read(target, sizeof(target));
        Drain();

        EXPECT_EQ(1, LastRead.Calls);
        EXPECT_EQ(STATUS_INVALID_NETWORK_RESPONSE, LastRead.Status)
            << "a response declaring its own length twice must not be framed by either value";

        FreeMdl();
    }
}

TEST_F(HttpClientTest, UnterminatedHeadersAreRejectedRatherThanGrownWithoutLimit)
{
    std::string flood = "HTTP/1.1 206 Partial Content\r\nX-Endless: ";
    flood.append(256 * 1024, 'a');

    const SANDBOX_STEP script[] =
    {
        { SandboxStepDeliver, (const unsigned char*)flood.data(), flood.size(), STATUS_SUCCESS, TRUE }
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_INVALID_NETWORK_RESPONSE, LastRead.Status)
        << "unterminated headers must be refused at the ceiling, not grown into";

    FreeMdl();
}

TEST_F(HttpClientTest, TruncatedBodyFailsWithoutRetry)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 16\r\n\r\nABCD"),
        CLOSE_STEP
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[16] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_FALSE(NT_SUCCESS(LastRead.Status));
    EXPECT_EQ(1u, SandboxSocketsCreated()) << "retried after consuming response bytes";
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, NotFoundMapsToObjectNameNotFound)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, LastRead.Status);
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, EveryRefusalHasAnErrorOfItsOwnKind)
{
    static const struct
    {
        SANDBOX_STEP Step;
        NTSTATUS     Expected;
    } answers[] =
    {
        { DELIVER("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n"), STATUS_OBJECT_NAME_INVALID },
        { DELIVER("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n"), STATUS_ACCESS_DENIED },
        { DELIVER("HTTP/1.1 404 Not Found\r\nX-Not-Found: folder\r\nContent-Length: 0\r\n\r\n"), STATUS_OBJECT_PATH_NOT_FOUND },
        { DELIVER("HTTP/1.1 404 Not Found\r\nX-Not-Found: other\r\nContent-Length: 0\r\n\r\n"), STATUS_OBJECT_NAME_NOT_FOUND },
        { DELIVER("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\n\r\n"), STATUS_FILE_INVALID },
        { DELIVER("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n"), STATUS_UNEXPECTED_NETWORK_ERROR },
        { DELIVER("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n"), STATUS_UNEXPECTED_NETWORK_ERROR },
        { DELIVER("HTTP/1.1 302 Found\r\nContent-Length: 0\r\n\r\n"), STATUS_UNEXPECTED_NETWORK_ERROR }
    };

    for (const auto& answer : answers)
    {
        SCOPED_TRACE(answer.Expected);
        SandboxSetPeerScript(&answer.Step, 1);

        unsigned char target[8] = {};

        Read(target, sizeof(target));
        Drain();

        EXPECT_EQ(answer.Expected, LastRead.Status);
        FreeMdl();
    }
}

TEST_F(HttpClientTest, ACompleteErrorResponseKeepsItsConnection)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\nnone"),
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nABCD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[4] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, LastRead.Status);
    EXPECT_EQ(1u, SandboxSocketsPooled());
    FreeMdl();

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_EQ(0, memcmp(target, "ABCD", sizeof(target)));
    EXPECT_EQ(1u, SandboxSocketsCreated()) << "the second request opened a connection of its own";

    FreeMdl();
}

TEST_F(HttpClientTest, AnErrorResponseOutOfStepClosesItsConnection)
{
    static const SANDBOX_STEP partial[] = { DELIVER("HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot") };
    static const SANDBOX_STEP overSent[] = { DELIVER("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\nnot") };

    for (const SANDBOX_STEP* script : { partial, overSent })
    {
        SandboxSetPeerScript(script, 1);

        unsigned char target[4] = {};

        Read(target, sizeof(target));
        Drain();

        EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, LastRead.Status);
        EXPECT_EQ(0u, SandboxSocketsPooled());
        FreeMdl();
    }
}

TEST_F(HttpClientTest, ForbiddenMapsToAccessDenied)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(static_cast<NTSTATUS>(STATUS_ACCESS_DENIED), LastRead.Status);
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, AReadOfAFileThatShrankIsNotAnEndOfFile)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\n\r\n")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(static_cast<NTSTATUS>(STATUS_FILE_INVALID), LastRead.Status);
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, MalformedStatusLineIsRejected)
{
    static const SANDBOX_STEP script[] = { DELIVER("NOT-HTTP AT ALL\r\n\r\n") };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_FALSE(NT_SUCCESS(LastRead.Status));
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, MissingContentLengthIsRejected)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nServer: x\r\n\r\nABCDEFGH")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_FALSE(NT_SUCCESS(LastRead.Status));
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, DribbledResponseReassembles)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Par"),
        DELIVER("tial Content\r\nCont"),
        DELIVER("ent-Length: 8\r\n"),
        DELIVER("\r\n"),
        DELIVER("ABCD"),
        DELIVER("EFGH")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    ShimSetRemainingStack(4096);

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_TRUE(NT_SUCCESS(LastRead.Status));
    EXPECT_EQ(0, memcmp(target, "ABCDEFGH", sizeof(target)));
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, StackThatCannotGrowFailsTheRequestOnce)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 8\r\n\r\nABCDEFGH")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    ShimSetRemainingStack(4096);
    ShimFailNextStackExpansion();

    unsigned char target[8] = {};

    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, LastRead.Status);
    EXPECT_EQ(1, LastRead.Calls);

    FreeMdl();
}

TEST_F(HttpClientTest, IdleClosedPooledConnectionIsRetriedOnce)
{
    static const SANDBOX_STEP warmup[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWARM")
    };

    SandboxSetPeerScript(warmup, RTL_NUMBER_OF(warmup));

    unsigned char first[4] = {};
    Read(first, sizeof(first));
    Drain();

    ASSERT_EQ(1u, SandboxSocketsPooled());
    FreeMdl();

    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nGOOD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    LastRead = {};
    ULONG createdBefore = SandboxSocketsCreated();

    unsigned char second[4] = {};
    Read(second, sizeof(second));
    Drain();

    EXPECT_GT(SandboxSocketsCreated(), createdBefore) << "the retry did not open a fresh connection";
    EXPECT_EQ(1, LastRead.Calls);

    ASSERT_EQ(STATUS_SUCCESS, LastRead.Status)
        << "the retry reconnected but the read still failed";
    ASSERT_EQ(sizeof(second), LastRead.Bytes);
    EXPECT_EQ(0, memcmp(second, "GOOD", sizeof(second)))
        << "the retried read delivered wrong body bytes";

    FreeMdl();
}

TEST_F(HttpClientTest, APooledConnectionWhoseHandshakeFailsIsRetriedOnceOnAFreshOne)
{
    static const SANDBOX_STEP warmup[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWARM")
    };

    SandboxSetPeerScript(warmup, RTL_NUMBER_OF(warmup));

    unsigned char first[4] = {};
    Read(first, sizeof(first));
    Drain();

    ASSERT_EQ(1u, SandboxSocketsPooled());
    FreeMdl();

    global.TlsEnabled = TRUE;
    SandboxFailNextHandshakesWith(2, STATUS_CONNECTION_RESET);

    LastRead = {};
    ULONG createdBefore = SandboxSocketsCreated();

    unsigned char second[4] = {};
    Read(second, sizeof(second));
    Drain();

    EXPECT_EQ(createdBefore + 1, SandboxSocketsCreated()) << "the retry must open exactly one fresh connection";
    EXPECT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_CONNECTION_RESET, LastRead.Status);

    FreeMdl();
}

TEST_F(HttpClientTest, AFreshConnectionWhoseHandshakeFailsIsNotRetried)
{
    global.TlsEnabled = TRUE;
    SandboxFailNextHandshakesWith(1, STATUS_CONNECTION_RESET);

    unsigned char target[4] = {};
    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(1u, SandboxSocketsCreated());
    EXPECT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_CONNECTION_RESET, LastRead.Status);

    FreeMdl();
}

TEST_F(HttpClientTest, TimedOutConnectIsRetriedOnANewSocket)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nGOOD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    SandboxFailNextAcquiresWith(3, STATUS_IO_TIMEOUT);

    const ULONG64 retries = BlorgStatisticsForCurrentProcessor()->ConnectRetries;

    unsigned char target[4] = {};
    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(1, LastRead.Calls);
    ASSERT_EQ(STATUS_SUCCESS, LastRead.Status)
        << "a timed-out connect failed the read instead of being retried";
    EXPECT_EQ(0, memcmp(target, "GOOD", sizeof(target)));
    EXPECT_EQ(retries + 3, BlorgStatisticsForCurrentProcessor()->ConnectRetries);

    FreeMdl();
}

TEST_F(HttpClientTest, ConnectThatKeepsTimingOutFailsAfterTheAttemptBudget)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nGOOD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    SandboxFailNextAcquiresWith(4, STATUS_IO_TIMEOUT);

    unsigned char first[4] = {};
    Read(first, sizeof(first));
    Drain();

    EXPECT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_IO_TIMEOUT, LastRead.Status)
        << "four timed-out connects must fail the read, not retry forever";
    FreeMdl();

    LastRead = {};
    unsigned char second[4] = {};
    Read(second, sizeof(second));
    Drain();

    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status)
        << "the failed read gave up before using all four attempts";
    FreeMdl();
}

TEST_F(HttpClientTest, RefusedConnectIsNotRetried)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nGOOD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    SandboxFailNextAcquiresWith(1, STATUS_CONNECTION_REFUSED);

    unsigned char target[4] = {};
    Read(target, sizeof(target));
    Drain();

    EXPECT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_CONNECTION_REFUSED, LastRead.Status);

    FreeMdl();
}

TEST_F(HttpClientTest, RequestLineAndRangeAreWellFormed)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nABCD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[4] = {};

    Mdl = ShimCreateMdl(target, sizeof(target));

    wchar_t path[] = L"/a b/c.bin";
    UNICODE_STRING pathString = MakePath(path);

    BlorgHttpGetFileMdl(FileRequest(pathString).get(), 100, sizeof(target), Mdl, OnFileRead, nullptr);

    Drain();

    SIZE_T sentLength = 0;
    const char* text = (const char*)SandboxLastRequest(&sentLength);

    ASSERT_GT(sentLength, 0u);
    EXPECT_NE(nullptr, strstr(text, "GET /get_file?path=")) << "request line does not target get_file";
    EXPECT_NE(nullptr, strstr(text, "%2Fa%20b%2Fc.bin")) << "path was not percent-encoded";
    EXPECT_NE(nullptr, strstr(text, "Range: bytes=100-103")) << "Range must be inclusive of the last byte";
    EXPECT_NE(nullptr, strstr(text, "Connection: keep-alive"));

    FreeMdl();
}

TEST_F(HttpClientTest, ARangeIsWrittenAtEveryWidthAtDispatchLevel)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nABCD")
    };

    const struct
    {
        SIZE_T Offset;
        const char* Request;
    } cases[] =
    {
        { 0, "bytes=0-3\r\n\r\n" },
        { 996, "bytes=996-999\r\n\r\n" },
        { 18446744073709551611ull, "bytes=18446744073709551611-18446744073709551614\r\n\r\n" }
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[4] = {};
    Mdl = ShimCreateMdl(target, sizeof(target));

    for (const auto& range : cases)
    {
        LastRead = {};

        KIRQL oldIrql;
        KeRaiseIrql(DISPATCH_LEVEL, &oldIrql);
        EXPECT_EQ(STATUS_PENDING, BlorgHttpGetFileMdl("bytes=", range.Offset, sizeof(target), Mdl, OnFileRead, nullptr));
        KeLowerIrql(oldIrql);

        Drain();

        SIZE_T sentLength = 0;
        const char* text = (const char*)SandboxLastRequest(&sentLength);

        EXPECT_EQ(std::string(range.Request), std::string(text, sentLength));
        EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    }

    FreeMdl();
}

TEST_F(HttpClientTest, AZeroCopyReadMakesTwoAllocations)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nABCD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[4] = {};

    Mdl = ShimCreateMdl(target, sizeof(target));

    wchar_t path[] = L"/a b/\u00FC.bin";
    UNICODE_STRING pathString = MakePath(path);

    const auto request = FileRequest(pathString);
    const LONG before = ShimPoolAllocations();

    BlorgHttpGetFileMdl(request.get(), 0, sizeof(target), Mdl, OnFileRead, nullptr);

    Drain();

    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_EQ(2, ShimPoolAllocations() - before);

    FreeMdl();
}

TEST_F(HttpClientTest, APathThatIsAllEscapesIsEncodedInPlaceWhole)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nABCD")
    };

    for (const size_t length : { 1u, 2u, 3u, 500u })
    {
        SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

        unsigned char target[4] = {};

        Mdl = ShimCreateMdl(target, sizeof(target));

        std::wstring path(length, L'\u20AC');
        UNICODE_STRING pathString = MakePath(&path[0]);

        BlorgHttpGetFileMdl(FileRequest(pathString).get(), 0, sizeof(target), Mdl, OnFileRead, nullptr);

        Drain();

        std::string expected = "GET /get_file?path=";

        for (size_t i = 0; i < length; ++i)
        {
            expected += "%E2%82%AC";
        }

        SIZE_T sentLength = 0;
        const char* text = (const char*)SandboxLastRequest(&sentLength);

        EXPECT_EQ(0u, std::string(text, sentLength).find(expected + " HTTP/1.1\r\nHost: ")) << length;

        FreeMdl();
    }
}

TEST_F(HttpClientTest, NonAsciiPathIsPercentEncodedFromItsUtf8Bytes)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nABCD")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[4] = {};

    Mdl = ShimCreateMdl(target, sizeof(target));

    wchar_t path[] = L"/m\u00E9dia/\u00FCn\u00EFcode.bin";
    UNICODE_STRING pathString = MakePath(path);

    BlorgHttpGetFileMdl(FileRequest(pathString).get(), 0, sizeof(target), Mdl, OnFileRead, nullptr);

    Drain();

    SIZE_T sentLength = 0;
    const char* text = (const char*)SandboxLastRequest(&sentLength);

    ASSERT_GT(sentLength, 0u);
    EXPECT_NE(nullptr, strstr(text, "path=%2Fm%C3%A9dia%2F%C3%BCn%C3%AFcode.bin"))
        << "multi-byte characters must be escaped one UTF-8 byte at a time";

    FreeMdl();
}

TEST_F(HttpClientTest, OverSentMetadataBodyMustNotSlidePastTheReceiveBuffer)
{
    const char* headers =
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 4\r\n"
        "X: aaaaaa\r\n"
        "\r\n";

    const SIZE_T headerLength = strlen(headers);

    ASSERT_EQ(1u, headerLength % 8)
        << "this scenario needs headers ending 1 past a multiple of 8 so the "
           "body slides the maximum 7 bytes";

    std::vector<unsigned char> response(PAGE_SIZE);
    memcpy(response.data(), headers, headerLength);
    memset(response.data() + headerLength, 'B', response.size() - headerLength);

    const SANDBOX_STEP script[] =
    {
        { SandboxStepDeliver, response.data(), response.size(), STATUS_SUCCESS, TRUE }
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    wchar_t path[] = L"/media/file.bin";
    UNICODE_STRING pathString = MakePath(path);

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetFileInformation(&pathString, OnFileInfo, nullptr));

    Drain();

    EXPECT_EQ(1, LastFileInfo.Calls);
    EXPECT_FALSE(NT_SUCCESS(LastFileInfo.Status))
        << "a body longer than the declared Content-Length must be rejected";
}

static const char kChangeBatch[] =
    "\x18\x00\x00\x00\x00\x00\x00\x00\x10\x00\x24\x00\x18\x00\x10\x00"
    "\x00\x00\x0c\x00\x08\x00\x04\x00\x10\x00\x00\x00\x20\x00\x00\x00"
    "\x30\x00\x00\x00\x58\x00\x00\x00\x2a\x00\x00\x00\x00\x00\x00\x00"
    "\x07\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00"
    "\x04\x00\x00\x00\x07\x00\x00\x00\x6f\x6c\x64\x2e\x62\x69\x6e\x00"
    "\x02\x00\x00\x00\x14\x00\x00\x00\x04\x00\x00\x00\x06\x00\x00\x00"
    "\x6d\xc3\xa9\x64\x69\x61\x00\x00\x0d\x00\x00\x00\x6d\x65\x64\x69"
    "\x61\x2f\x6e\x65\x77\x20\x64\x69\x72\x00\x00\x00\x02\x00\x00\x00"
    "\x10\x00\x00\x00\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    "\x0b\x00\x00\x00\x6d\x65\x64\x69\x61\x2f\x61\x2e\x62\x69\x6e\x00";

static const char kResetBatch[] =
    "\x14\x00\x00\x00\x10\x00\x24\x00\x1c\x00\x14\x00\x13\x00\x0c\x00"
    "\x08\x00\x04\x00\x10\x00\x00\x00\x20\x00\x00\x00\x20\x00\x00\x00"
    "\x20\x00\x00\x00\x00\x00\x00\x01\x03\x00\x00\x00\x00\x00\x00\x00"
    "\x09\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    "\x01\x00\x00\x00\x04\x00\x00\x00\x01\x00\x00\x00\x78\x00\x00\x00";

static const char kFileInfo[] =
    "\x14\x00\x00\x00\x00\x00\x00\x00\x0c\x00\x24\x00\x1c\x00\x14\x00"
    "\x0c\x00\x04\x00\x0c\x00\x00\x00\x03\x00\x00\x00\x00\x00\x00\x00"
    "\x02\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x10\x00\x00\x00\x00\x00\x00";

// M\u00E9dia/Fichier.bin
static const char kSpelledFileInfo[] =
    "\x18\x00\x00\x00\x00\x00\x00\x00\x10\x00\x28\x00\x08\x00\x10\x00"
    "\x18\x00\x20\x00\x00\x00\x04\x00\x10\x00\x00\x00\x24\x00\x00\x00"
    "\x00\x10\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"
    "\x02\x00\x00\x00\x00\x00\x00\x00\x03\x00\x00\x00\x00\x00\x00\x00"
    "\x12\x00\x00\x00\x4d\xc3\xa9\x64\x69\x61\x2f\x46\x69\x63\x68\x69"
    "\x65\x72\x2e\x62\x69\x6e\x00\x00";

std::wstring EntryPath(const CHANGE_ENTRY& Entry)
{
    return std::wstring(Entry.Path.Buffer, Entry.Path.Length / sizeof(WCHAR));
}

static std::string Renamed(const char* body, SIZE_T length, const std::string& from, const std::string& to)
{
    std::string changed(body, length);
    const size_t at = changed.find(from);

    EXPECT_NE(std::string::npos, at);
    EXPECT_EQ(from.size(), to.size());

    return changed.replace(at, to.size(), to);
}

TEST_F(HttpClientTest, AChangeOfANameThatLeavesItsFolderIsLeftOut)
{
    const std::string body = Renamed(kChangeBatch, sizeof(kChangeBatch) - 1, "media/a.bin", "media/..\\.b");
    char headers[128];
    sprintf_s(headers, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", body.size());
    Respond(headers, body.data(), body.size());

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetChanges(7, 41, OnChanges, nullptr));
    Drain();

    ASSERT_EQ(STATUS_SUCCESS, LastChanges.Status);
    ASSERT_EQ(4u, LastChanges.Batch->Count);
    EXPECT_EQ(L"\\", EntryPath(LastChanges.Batch->Entries[0]));
    EXPECT_EQ(L"\\media\\new dir", EntryPath(LastChanges.Batch->Entries[1]));
}

TEST_F(HttpClientTest, ChangeBatchArrivesInTheVolumesOwnSpelling)
{
    char headers[128];
    sprintf_s(headers, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", sizeof(kChangeBatch) - 1);
    Respond(headers, kChangeBatch, sizeof(kChangeBatch) - 1);

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetChanges(7, 41, OnChanges, nullptr));

    Drain();

    SIZE_T sentLength = 0;
    const char* text = (const char*)SandboxLastRequest(&sentLength);
    ASSERT_GT(sentLength, 0u);
    EXPECT_NE(nullptr, strstr(text, "GET /get_changes?epoch=7&since=41 HTTP/1.1\r\n"));

    ASSERT_EQ(1, LastChanges.Calls);
    ASSERT_EQ(STATUS_SUCCESS, LastChanges.Status);
    ASSERT_NE(nullptr, LastChanges.Batch);

    const CHANGE_BATCH* batch = LastChanges.Batch;
    EXPECT_EQ(7u, batch->Epoch);
    EXPECT_EQ(42u, batch->Generation);
    EXPECT_FALSE(batch->Reset);
    ASSERT_EQ(5u, batch->Count);

    EXPECT_EQ(L"\\media\\a.bin", EntryPath(batch->Entries[0]));
    EXPECT_EQ(ChangeModified, batch->Entries[0].Kind);
    EXPECT_EQ(L"\\", EntryPath(batch->Entries[1]));
    EXPECT_EQ(ChangeModified, batch->Entries[1].Kind);
    EXPECT_EQ(L"\\media\\new dir", EntryPath(batch->Entries[2]));
    EXPECT_EQ(ChangeCreated, batch->Entries[2].Kind);
    EXPECT_EQ(L"\\m\u00E9dia", EntryPath(batch->Entries[3]));
    EXPECT_EQ(ChangeCreated, batch->Entries[3].Kind);
    EXPECT_EQ(L"\\old.bin", EntryPath(batch->Entries[4]));
    EXPECT_EQ(ChangeRemoved, batch->Entries[4].Kind);
}

TEST_F(HttpClientTest, ResetBatchCarriesNoEntries)
{
    char headers[128];
    sprintf_s(headers, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", sizeof(kResetBatch) - 1);
    Respond(headers, kResetBatch, sizeof(kResetBatch) - 1);

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetChanges(0, 0, OnChanges, nullptr));

    Drain();

    ASSERT_EQ(STATUS_SUCCESS, LastChanges.Status);
    ASSERT_NE(nullptr, LastChanges.Batch);
    EXPECT_TRUE(LastChanges.Batch->Reset);
    EXPECT_EQ(9u, LastChanges.Batch->Epoch);
    EXPECT_EQ(3u, LastChanges.Batch->Generation);
    EXPECT_EQ(0u, LastChanges.Batch->Count);
}

TEST_F(HttpClientTest, BatchPastTheEntryCapArrivesAsAReset)
{
    const ULONG count = CHANGE_BATCH_MAX_ENTRIES + 1;
    const SIZE_T vectorAt = 24;
    const SIZE_T stringAt = vectorAt + 4 + (4 * C_CAST(SIZE_T, count));
    std::vector<unsigned char> body(stringAt + 8);

    auto put16 = [&body](SIZE_T At, USHORT Value) { memcpy(&body[At], &Value, sizeof(Value)); };
    auto put32 = [&body](SIZE_T At, ULONG Value) { memcpy(&body[At], &Value, sizeof(Value)); };

    put32(0, 16);
    put16(4, 12);
    put16(6, 8);
    put16(14, 4);
    put32(16, 12);
    put32(20, C_CAST(ULONG, vectorAt - 20));
    put32(vectorAt, count);

    for (ULONG i = 0; i < count; ++i)
    {
        SIZE_T at = vectorAt + 4 + (4 * C_CAST(SIZE_T, i));
        put32(at, C_CAST(ULONG, stringAt - at));
    }

    char headers[128];
    sprintf_s(headers, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", body.size());
    Respond(headers, body.data(), body.size());

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetChanges(7, 1, OnChanges, nullptr));

    Drain();

    ASSERT_EQ(STATUS_SUCCESS, LastChanges.Status);
    ASSERT_NE(nullptr, LastChanges.Batch);
    EXPECT_TRUE(LastChanges.Batch->Reset);
    EXPECT_EQ(0u, LastChanges.Batch->Count);
}

TEST_F(HttpClientTest, FeedThatIsNotLiveFailsThePoll)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetChanges(7, 1, OnChanges, nullptr));

    Drain();

    ASSERT_EQ(1, LastChanges.Calls);
    EXPECT_FALSE(NT_SUCCESS(LastChanges.Status));
    EXPECT_EQ(nullptr, LastChanges.Batch);
}

TEST_F(HttpClientTest, AnAnswerRespellsThePathItWasAskedBy)
{
    const struct
    {
        const wchar_t* Asked;
        const char* Body;
        SIZE_T Length;
        NTSTATUS Status;
        const wchar_t* Spelled;
    } answers[] =
    {
        { L"\\M\u00C9DIA\\fichier.BIN", kSpelledFileInfo, sizeof(kSpelledFileInfo) - 1, STATUS_SUCCESS, L"\\M\u00E9dia\\Fichier.bin" },
        { L"\\MEDIA\\fichier.BIN", kSpelledFileInfo, sizeof(kSpelledFileInfo) - 1, STATUS_OBJECT_NAME_NOT_FOUND, L"\\MEDIA\\fichier.BIN" },
        { L"\\MEDIA\\fichier.BIN", kFileInfo, sizeof(kFileInfo) - 1, STATUS_SUCCESS, L"\\MEDIA\\fichier.BIN" },
    };

    for (const auto& answer : answers)
    {
        char headers[128];
        sprintf_s(headers, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", answer.Length);
        Respond(headers, answer.Body, answer.Length);

        std::wstring path = answer.Asked;
        UNICODE_STRING pathString = MakePath(&path[0]);

        LastFileInfo = {};
        ASSERT_EQ(STATUS_PENDING, BlorgHttpGetFileInformation(&pathString, OnFileInfo, nullptr));

        Drain();

        ASSERT_EQ(1, LastFileInfo.Calls);
        EXPECT_EQ(answer.Status, LastFileInfo.Status);
        EXPECT_EQ(answer.Spelled, path);
    }
}

struct NoStoreCase
{
    const char* Header;
    BOOLEAN NoStore;
};

class HttpClientNoStoreTest : public HttpClientTest,
                              public ::testing::WithParamInterface<NoStoreCase>
{
};

TEST_P(HttpClientNoStoreTest, DirectiveMarksTheAnswer)
{
    char headers[256];
    sprintf_s(headers, "HTTP/1.1 200 OK\r\n%sContent-Length: %zu\r\n\r\n", GetParam().Header, sizeof(kFileInfo) - 1);
    Respond(headers, kFileInfo, sizeof(kFileInfo) - 1);

    wchar_t path[] = L"/media/file.bin";
    UNICODE_STRING pathString = MakePath(path);

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetFileInformation(&pathString, OnFileInfo, nullptr));

    Drain();

    ASSERT_EQ(1, LastFileInfo.Calls);
    ASSERT_EQ(STATUS_SUCCESS, LastFileInfo.Status);
    EXPECT_EQ(4096u, LastFileInfo.Meta.Size);
    EXPECT_EQ(GetParam().NoStore, LastFileInfo.Meta.NoStore);
}

INSTANTIATE_TEST_SUITE_P(
    CacheControlSpellings,
    HttpClientNoStoreTest,
    ::testing::Values(
        NoStoreCase{ "", FALSE },
        NoStoreCase{ "Cache-Control: no-store\r\n", TRUE },
        NoStoreCase{ "cache-control: max-age=0, No-Store\r\n", TRUE },
        NoStoreCase{ "Cache-Control: private\r\nCache-Control: no-store\r\n", TRUE },
        NoStoreCase{ "Cache-Control: no-store-later, no-cache\r\n", FALSE }));

static const char kSubtreeOutOfRange[] =
    "\x04\x00\x00\x00\x82\xff\xff\xff\x0c\x00\x00\x00\x28\x00\x00\x00"
    "\x18\x00\x00\x00\x04\x00\x00\x00\x40\x01\x00\x00\xf4\x00\x00\x00"
    "\xb0\x00\x00\x00\x68\x00\x00\x00\x02\x00\x00\x00\x20\x00\x00\x00"
    "\x0c\x00\x00\x00\x01\x00\x00\x00\x2c\x00\x00\x00\xb6\xfe\xff\xff"
    "\x04\x00\x00\x00\x01\x00\x00\x00\x62\x00\x00\x00\xc6\xfe\xff\xff"
    "\x04\x00\x00\x00\x01\x00\x00\x00\x61\x00\x00\x00\x08\x00\x14\x00"
    "\x10\x00\x04\x00\x08\x00\x00\x00\x00\x10\x00\x00\x00\x00\x00\x00"
    "\x00\x00\x00\x00\x04\x00\x00\x00\x05\x00\x00\x00\x72\x2e\x62\x69"
    "\x6e\x00\x0a\x00\x10\x00\x0c\x00\x08\x00\x04\x00\x0a\x00\x00\x00"
    "\x0c\x00\x00\x00\x01\x00\x00\x00\x01\x00\x00\x00\x80\xff\xff\xff"
    "\x04\x00\x00\x00\x01\x00\x00\x00\x04\x00\x00\x00\x10\xff\xff\xff"
    "\x00\x10\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00\x05\x00\x00\x00"
    "\x64\x2e\x62\x69\x6e\x00\x0a\x00\x0c\x00\x08\x00\x00\x00\x04\x00"
    "\x0a\x00\x00\x00\x08\x00\x00\x00\x01\x00\x00\x00\xc0\xff\xff\xff"
    "\x04\x00\x00\x00\x01\x00\x00\x00\x04\x00\x00\x00\x50\xff\xff\xff"
    "\x00\x10\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00\x05\x00\x00\x00"
    "\x63\x2e\x62\x69\x6e\x00\x0a\x00\x0c\x00\x00\x00\x08\x00\x04\x00"
    "\x0a\x00\x00\x00\x10\x00\x00\x00\x01\x00\x00\x00\x08\x00\x08\x00"
    "\x00\x00\x04\x00\x08\x00\x00\x00\x04\x00\x00\x00\x01\x00\x00\x00"
    "\x04\x00\x00\x00\x98\xff\xff\xff\x00\x10\x00\x00\x00\x00\x00\x00"
    "\x04\x00\x00\x00\x05\x00\x00\x00\x62\x2e\x62\x69\x6e\x00\x0a\x00"
    "\x08\x00\x00\x00\x00\x00\x04\x00\x0a\x00\x00\x00\x0c\x00\x00\x00"
    "\x08\x00\x0c\x00\x08\x00\x04\x00\x08\x00\x00\x00\x10\x00\x00\x00"
    "\x04\x00\x00\x00\x01\x00\x00\x00\x14\x00\x00\x00\x01\x00\x00\x00"
    "\x24\x00\x00\x00\x00\x00\x06\x00\x08\x00\x04\x00\x06\x00\x00\x00"
    "\x04\x00\x00\x00\x01\x00\x00\x00\x63\x00\x00\x00\x08\x00\x10\x00"
    "\x0c\x00\x04\x00\x08\x00\x00\x00\x00\x10\x00\x00\x00\x00\x00\x00"
    "\x04\x00\x00\x00\x05\x00\x00\x00\x61\x2e\x62\x69\x6e\x00\x00\x00";

class HttpClientSubtreeTest : public HttpClientTest
{
protected:
    PDIRECTORY_INFO List(ULONG SubtreeEntries, const char* Body, SIZE_T Length)
    {
        char headers[128];
        sprintf_s(headers, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", Length);
        Respond(headers, Body, Length);

        wchar_t path[] = L"/r";
        UNICODE_STRING pathString = MakePath(path);

        EXPECT_EQ(STATUS_PENDING, BlorgHttpGetDirectoryInfo(&pathString, SubtreeEntries, OnDirInfo, nullptr));

        Drain();

        EXPECT_EQ(1, LastDirInfo.Calls);
        EXPECT_EQ(STATUS_SUCCESS, LastDirInfo.Status);
        return LastDirInfo.DirInfo;
    }
};

TEST_F(HttpClientSubtreeTest, ListingsArriveInOrderUpToAParentNotYetDecoded)
{
    PDIRECTORY_INFO root = List(64, kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1);
    ASSERT_NE(nullptr, root);

    SIZE_T sentLength = 0;
    const char* text = (const char*)SandboxLastRequest(&sentLength);
    ASSERT_GT(sentLength, 0u);
    EXPECT_NE(nullptr, strstr(text, "&subtree=64 HTTP/1.1\r\n"));

    ASSERT_EQ(2u, root->SubDirCount);
    ASSERT_EQ(3u, root->DescendantCount);

    const DIRECTORY_DESCENDANT* descendants = root->Descendants;
    EXPECT_EQ(0u, descendants[0].Parent);
    EXPECT_EQ(0u, descendants[0].SubDir);
    EXPECT_EQ(0u, descendants[1].Parent);
    EXPECT_EQ(1u, descendants[1].SubDir);
    EXPECT_EQ(1u, descendants[2].Parent);
    EXPECT_EQ(0u, descendants[2].SubDir);

    PDIRECTORY_FILE_METADATA file = BlorgGetFileEntry(descendants[2].Listing, 0);
    EXPECT_EQ(L"c.bin", std::wstring(file->Name, file->NameLength));
    EXPECT_EQ(nullptr, descendants[2].Listing->Descendants);
}

TEST_F(HttpClientSubtreeTest, ANameThatLeavesItsFolderIsLeftOutOfTheListing)
{
    for (const char* name : { "..\\ab", "../ab", "\\b.in" })
    {
        const std::string body = Renamed(kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1, "r.bin", name);
        PDIRECTORY_INFO root = List(64, body.data(), body.size());
        ASSERT_NE(nullptr, root);

        EXPECT_EQ(0u, root->FileCount);
        EXPECT_EQ(2u, root->SubDirCount);
        EXPECT_EQ(3u, root->DescendantCount);

        wchar_t lookup[] = L"a";
        UNICODE_STRING asked = MakePath(lookup);
        SIZE_T entry = 1;
        EXPECT_TRUE(BlorgFindDirectoryEntry(root, &asked, &entry));
        EXPECT_EQ(0u, entry);

        BlorgReleaseDirectoryInfo(root);
        LastDirInfo = {};
    }
}

TEST_F(HttpClientSubtreeTest, ListingsBeneathAFolderWithASubfolderLeftOutAreNotDecoded)
{
    const std::string name("\x01\0\0\0a\0", 6);
    const std::string body = Renamed(kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1, name, std::string("\x01\0\0\0.\0", 6));
    PDIRECTORY_INFO root = List(64, body.data(), body.size());
    ASSERT_NE(nullptr, root);

    ASSERT_EQ(1u, root->SubDirCount);
    EXPECT_EQ(L"b", std::wstring(BlorgGetSubDirEntry(root, 0)->Name));
    EXPECT_EQ(0u, root->DescendantCount);
}

TEST_F(HttpClientSubtreeTest, ADescendantNamingASubdirectoryItsParentLacksEndsTheDecode)
{
    PDIRECTORY_INFO root = List(64, kSubtreeOutOfRange, sizeof(kSubtreeOutOfRange) - 1);
    ASSERT_NE(nullptr, root);

    EXPECT_EQ(3u, root->DescendantCount);
}

TEST_F(HttpClientSubtreeTest, ListingsPastTheEntriesAskedForAreNotDecoded)
{
    PDIRECTORY_INFO root = List(3, kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1);
    ASSERT_NE(nullptr, root);

    EXPECT_EQ(2u, root->DescendantCount);
}

TEST_F(HttpClientSubtreeTest, ARequestThatAskedForNoSubtreeDecodesNone)
{
    PDIRECTORY_INFO root = List(0, kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1);
    ASSERT_NE(nullptr, root);

    SIZE_T sentLength = 0;
    const char* text = (const char*)SandboxLastRequest(&sentLength);
    ASSERT_GT(sentLength, 0u);
    EXPECT_EQ(nullptr, strstr(text, "subtree="));

    EXPECT_EQ(2u, root->SubDirCount);
    EXPECT_EQ(0u, root->DescendantCount);
    EXPECT_EQ(nullptr, root->Descendants);
}

TEST_F(HttpClientSubtreeTest, TheSubtreeQueryFollowsTheEncodedPath)
{
    char headers[128];
    sprintf_s(headers, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", sizeof(kSubtreeOutOfOrder) - 1);
    Respond(headers, kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1);

    wchar_t path[] = L"/a b/m\u00e9dia";
    UNICODE_STRING pathString = MakePath(path);

    EXPECT_EQ(STATUS_PENDING, BlorgHttpGetDirectoryInfo(&pathString, 64, OnDirInfo, nullptr));

    Drain();

    ASSERT_EQ(1, LastDirInfo.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastDirInfo.Status);

    SIZE_T sentLength = 0;
    const char* text = (const char*)SandboxLastRequest(&sentLength);
    ASSERT_GT(sentLength, 0u);
    EXPECT_NE(nullptr, strstr(text, "GET /get_dir_info?path=%2Fa%20b%2Fm%C3%A9dia&subtree=64 HTTP/1.1\r\n"));
}

TEST_F(HttpClientSubtreeTest, AnEncodedPathPastItsLimitIsRefusedAndOneAtItIsSentWhole)
{
    std::wstring path(21846, L' ');
    path[0] = L'/';
    UNICODE_STRING tooLong = MakePath(&path[0]);

    EXPECT_EQ(STATUS_NAME_TOO_LONG, BlorgHttpGetDirectoryInfo(&tooLong, 64, OnDirInfo, nullptr));
    EXPECT_EQ(0, LastDirInfo.Calls);
    EXPECT_EQ(0u, SandboxSocketsCreated());

    path.pop_back();
    path.back() = L'a';
    UNICODE_STRING longest = MakePath(&path[0]);

    static const SANDBOX_STEP script[] = { DELIVER("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n") };
    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    EXPECT_EQ(STATUS_PENDING, BlorgHttpGetDirectoryInfo(&longest, MAXULONG, OnDirInfo, nullptr));
    Drain();

    EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, LastDirInfo.Status);

    SIZE_T sentLength = 0;
    const char* text = (const char*)SandboxLastRequest(&sentLength);
    ASSERT_GT(sentLength, 65000u);
    EXPECT_NE(nullptr, strstr(text, "a&subtree=4294967295 HTTP/1.1\r\nHost: "));
    EXPECT_EQ(0, memcmp(text + sentLength - 4, "\r\n\r\n", 4));
}

TEST_F(HttpClientSubtreeTest, ADecodedListingsNamesStandApartAndAreFoundThroughItsIndex)
{
    PDIRECTORY_INFO root = List(0, kSubtreeOutOfOrder, sizeof(kSubtreeOutOfOrder) - 1);
    ASSERT_NE(nullptr, root);
    ASSERT_EQ(1u, root->FileCount);
    ASSERT_EQ(2u, root->SubDirCount);

    const PUCHAR names = (PUCHAR)root + root->NamesOffset;
    const PUCHAR end = (PUCHAR)root + root->Bytes;

    const struct
    {
        PWCH Name;
        SIZE_T NameLength;
        const wchar_t* Expected;
    } entries[] = {
        { BlorgGetFileEntry(root, 0)->Name, BlorgGetFileEntry(root, 0)->NameLength, L"r.bin" },
        { BlorgGetSubDirEntry(root, 0)->Name, BlorgGetSubDirEntry(root, 0)->NameLength, L"a" },
        { BlorgGetSubDirEntry(root, 1)->Name, BlorgGetSubDirEntry(root, 1)->NameLength, L"b" },
    };

    for (const auto& entry : entries)
    {
        EXPECT_EQ(std::wstring(entry.Expected), std::wstring(entry.Name));
        EXPECT_EQ(wcslen(entry.Expected), entry.NameLength);
        EXPECT_GE((PUCHAR)entry.Name, names);
        EXPECT_LE((PUCHAR)(entry.Name + entry.NameLength + 1), end);
    }

    const struct
    {
        const wchar_t* Name;
        BOOLEAN Found;
        SIZE_T Entry;
    } lookups[] = {
        { L"r.bin", TRUE, 0 },
        { L"R.BIN", TRUE, 0 },
        { L"a", TRUE, 1 },
        { L"B", TRUE, 2 },
        { L"c", FALSE, 0 },
        { L"r.bi", FALSE, 0 },
    };

    for (const auto& lookup : lookups)
    {
        wchar_t buffer[16];
        wcscpy_s(buffer, lookup.Name);
        UNICODE_STRING name = MakePath(buffer);
        SIZE_T entry = ~SIZE_T(0);

        EXPECT_EQ(lookup.Found, BlorgFindDirectoryEntry(root, &name, &entry)) << lookup.Name;

        if (lookup.Found)
        {
            EXPECT_EQ(lookup.Entry, entry) << lookup.Name;
        }
    }
}

class HttpClientAllocationFailureTest : public HttpClientTest,
                                        public ::testing::WithParamInterface<LONG>
{
};

TEST_P(HttpClientAllocationFailureTest, DeliversExactlyOneOutcomeAndLeaksNothing)
{
    static const SANDBOX_STEP script[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 8\r\n\r\nABCDEFGH")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    unsigned char target[8] = {};

    ShimPoolFailAt(GetParam());

    NTSTATUS status = Read(target, sizeof(target));

    ShimPoolFailAt(-1);

    Drain();

    const int expected = (STATUS_PENDING == status) ? 1 : 0;

    EXPECT_EQ(expected, LastRead.Calls)
        << "an issue that returned 0x" << std::hex << status
        << " delivered " << std::dec << LastRead.Calls << " callback(s)";

    FreeMdl();
}

INSTANTIATE_TEST_SUITE_P(
    EveryAllocationSite,
    HttpClientAllocationFailureTest,
    ::testing::Range<LONG>(0, 12));

TEST_F(HttpClientTest, AZeroCopyReadGrowsItsHeaderBufferOnlyOnceHeadersFillIt)
{
    std::vector<unsigned char> body(64 * 1024);

    for (SIZE_T i = 0; i < body.size(); ++i)
    {
        body[i] = C_CAST(unsigned char, i * 7);
    }

    std::string padded = "HTTP/1.1 206 Partial Content\r\nX-Pad: ";
    padded.append(3000, 'p');
    padded += "\r\nContent-Length: 65536\r\n\r\n";

    const char* const headers[] =
    {
        "HTTP/1.1 206 Partial Content\r\nContent-Length: 65536\r\n\r\n",
        padded.c_str()
    };

    LONG allocations[RTL_NUMBER_OF(headers)] = {};

    for (SIZE_T i = 0; i < RTL_NUMBER_OF(headers); ++i)
    {
        std::vector<unsigned char> target(body.size());

        Respond(headers[i], body.data(), body.size());
        LastRead = {};
        ShimPoolFailAt(-1);

        ASSERT_EQ(STATUS_PENDING, Read(target.data(), target.size()));

        Drain();

        allocations[i] = ShimPoolAllocations();

        EXPECT_EQ(STATUS_SUCCESS, LastRead.Status) << "headers " << i;
        EXPECT_EQ(body, target) << "headers " << i;

        FreeMdl();
        BlorgCleanupWskClient();
    }

    EXPECT_EQ(allocations[0] + 1, allocations[1])
        << "a read whose headers fit the buffer must not regrow it";
}

TEST_F(HttpClientTest, AReadLargerThanAnyPooledResponseLandsInTheCallersPages)
{
    const std::vector<unsigned char> body(64 * 1024 * 1024 + 4096, 'B');
    std::vector<unsigned char> target(body.size());
    const std::string headers = "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";

    Respond(headers.c_str(), body.data(), body.size());

    ASSERT_EQ(STATUS_PENDING, Read(target.data(), target.size()));
    Drain();

    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_TRUE(body == target);

    FreeMdl();
}

TEST_F(HttpClientTest, AListingLargerThanItsLimitIsRefused)
{
    Respond("HTTP/1.1 200 OK\r\nContent-Length: 67108865\r\n\r\n", "", 0);

    wchar_t literal[] = L"\\media";
    UNICODE_STRING path = MakePath(literal);
    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetDirectoryInfo(&path, 0, OnDirInfo, nullptr));
    Drain();

    EXPECT_EQ(STATUS_INVALID_PARAMETER, LastDirInfo.Status);
}

TEST_F(HttpClientTest, OnlyHeadersAndWholePiecesOfABodyMoveTheDeadline)
{
    const std::vector<unsigned char> body(2 * SOCKET_RECEIVE_PIECE + 4096, 'B');
    std::vector<unsigned char> target(body.size());
    std::string response = "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    response.append(body.begin(), body.end());

    std::vector<SANDBOX_STEP> steps;

    for (SIZE_T at = 0, take; at < response.size(); at += take)
    {
        take = (at < 200) ? 1 : min(response.size() - at, C_CAST(SIZE_T, 100000));
        steps.push_back({ SandboxStepDeliver, C_CAST(const unsigned char*, response.data()) + at, take, STATUS_SUCCESS, TRUE });
    }

    SandboxSetPeerScript(steps.data(), steps.size());

    const LONG before = SandboxReceiveDeadlines();

    ASSERT_EQ(STATUS_PENDING, Read(target.data(), target.size()));
    Drain();

    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_TRUE(body == target);
    EXPECT_EQ(4, SandboxReceiveDeadlines() - before) << "the request, the headers and two whole pieces";

    FreeMdl();
}

std::string BufferedReadBody;

void OnBufferedFileRead(NTSTATUS Status, PFILE_BUFFER FileBuffer, PVOID CallerContext)
{
    OnFileRead(Status, FileBuffer, CallerContext);

    if (NT_SUCCESS(Status) && FileBuffer->BodyBuffer)
    {
        BufferedReadBody.assign(FileBuffer->BodyBuffer, FileBuffer->BodyBufferSize);
    }
}

TEST_F(HttpClientTest, ABufferedFetchTakesItsHeadersAndBodyInOneReceive)
{
    const std::string body(16 * 1024, 'B');
    const std::string response = "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    const SANDBOX_STEP script[] =
    {
        { SandboxStepDeliver, C_CAST(const unsigned char*, response.data()), response.size(), STATUS_SUCCESS, TRUE }
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));

    wchar_t path[] = L"/media/file.bin";
    UNICODE_STRING pathString = MakePath(path);

    BufferedReadBody.clear();

    const LONG before = SandboxReceives();

    ASSERT_EQ(STATUS_PENDING, BlorgHttpGetFile(FileRequest(pathString).get(), 0, body.size(), OnBufferedFileRead, nullptr));

    Drain();

    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_TRUE(body == BufferedReadBody);
    EXPECT_EQ(1, SandboxReceives() - before);
}

TEST_F(HttpClientTest, AnAlertOnAPooledTlsConnectionIsRetriedOnceOnAFreshOne)
{
    ASSERT_EQ(STATUS_SUCCESS, BlorgTlsGlobalInit());

    static const SANDBOX_STEP warmup[] =
    {
        DELIVER("HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\nWARM"),
        DELIVER("\x15\x03\x03\x00\x02\x01\x00")
    };

    SandboxSetPeerScript(warmup, RTL_NUMBER_OF(warmup));

    unsigned char first[4] = {};
    Read(first, sizeof(first));
    Drain();

    ASSERT_EQ(STATUS_SUCCESS, LastRead.Status);
    ASSERT_EQ(1u, SandboxSocketsPooled());
    FreeMdl();

    static const SANDBOX_STEP script[] =
    {
        DELIVER("\x15\x03\x03\x00\x02\x01\x00")
    };

    SandboxSetPeerScript(script, RTL_NUMBER_OF(script));
    global.TlsEnabled = TRUE;

    LastRead = {};
    const ULONG createdBefore = SandboxSocketsCreated();
    const ULONG64 retriesBefore = BlorgStatisticsForCurrentProcessor()->KeepAliveRetries;

    unsigned char second[4] = {};
    Read(second, sizeof(second));
    Drain();

    EXPECT_EQ(createdBefore + 1, SandboxSocketsCreated()) << "an alert on a pooled connection was not retried on a fresh one";
    EXPECT_EQ(retriesBefore + 1, BlorgStatisticsForCurrentProcessor()->KeepAliveRetries);
    EXPECT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_CONNECTION_RESET, LastRead.Status);

    FreeMdl();
    BlorgCleanupWskClient();
    BlorgTlsGlobalCleanup();
}

const UCHAR kClientWriteKey[TLS_KEY_LEN] =
    { 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f };
const UCHAR kClientWriteIv[TLS_IV_LEN] =
    { 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b };
const UCHAR kServerWriteKey[TLS_KEY_LEN] =
    { 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f };
const UCHAR kServerWriteIv[TLS_IV_LEN] =
    { 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b };

class HttpClientTlsTest : public HttpClientTest
{
protected:
    void SetUp() override
    {
        HttpClientTest::SetUp();

        SavedRecvCapacity = BlorgTlsRecvCapacity;

        ASSERT_EQ(STATUS_SUCCESS, BlorgTlsGlobalInit());

        global.TlsEnabled = TRUE;
        SandboxResetHandshakes();
        SandboxSetTrafficKeys(kClientWriteKey, kClientWriteIv, kServerWriteKey, kServerWriteIv);
    }

    void TearDown() override
    {
        HttpClientTest::TearDown();

        BlorgTlsRecvCapacity = SavedRecvCapacity;
        SandboxResetHandshakes();
        global.TlsEnabled = FALSE;

        BlorgTlsGlobalCleanup();
    }

    static std::vector<unsigned char> SealRecord(ULONGLONG Seq, UCHAR InnerType, const std::string& Content, size_t Padding = 0)
    {
        std::vector<unsigned char> inner(Content.begin(), Content.end());
        inner.push_back(InnerType);
        inner.insert(inner.end(), Padding, 0);

        const ULONG innerLength = C_CAST(ULONG, inner.size());
        const ULONG recordLength = innerLength + TLS_TAG_LEN;

        std::vector<unsigned char> record(5 + recordLength);
        record[0] = 0x17;
        record[1] = 0x03;
        record[2] = 0x03;
        record[3] = C_CAST(unsigned char, recordLength >> 8);
        record[4] = C_CAST(unsigned char, recordLength & 0xFF);

        EXPECT_EQ(STATUS_SUCCESS, BlorgTlsAeadEncrypt(
            kServerWriteKey, kServerWriteIv, Seq,
            record.data(), 5,
            inner.data(), innerLength,
            record.data() + 5, record.data() + 5 + innerLength));

        return record;
    }

    void DeliverInPieces(const std::vector<std::vector<unsigned char>>& NewPieces)
    {
        Pieces = NewPieces;
        Steps.clear();

        for (const std::vector<unsigned char>& piece : Pieces)
        {
            Steps.push_back({ SandboxStepDeliver, piece.data(), piece.size(), STATUS_SUCCESS, TRUE });
        }

        SandboxSetPeerScript(Steps.data(), Steps.size());
    }

    void DeliverInPieces(const std::vector<std::vector<unsigned char>>& NewPieces, const SANDBOX_STEP& Last)
    {
        DeliverInPieces(NewPieces);
        Steps.push_back(Last);
        SandboxSetPeerScript(Steps.data(), Steps.size());
    }

    static std::vector<unsigned char> Join(const std::vector<std::vector<unsigned char>>& Records)
    {
        std::vector<unsigned char> joined;

        for (const std::vector<unsigned char>& record : Records)
        {
            joined.insert(joined.end(), record.begin(), record.end());
        }

        return joined;
    }

    static ::testing::AssertionResult OpenClientRecord(size_t Index, std::string* Request, UCHAR* InnerType)
    {
        SIZE_T sentLength = 0;
        const unsigned char* sent = SandboxLastRequest(&sentLength);
        SIZE_T offset = 0;

        for (size_t i = 0;; ++i)
        {
            if (offset + 5 > sentLength)
            {
                return ::testing::AssertionFailure() << "the client sent only " << i << " record(s)";
            }

            const ULONG recordLength = (C_CAST(ULONG, sent[offset + 3]) << 8) | sent[offset + 4];

            if (0x17 != sent[offset] || recordLength < TLS_TAG_LEN + 1 || offset + 5 + recordLength > sentLength)
            {
                return ::testing::AssertionFailure() << "record " << i << " is not a whole application_data record";
            }

            if (i == Index)
            {
                const ULONG innerLength = recordLength - TLS_TAG_LEN;
                std::vector<unsigned char> inner(innerLength);

                NTSTATUS status = BlorgTlsAeadDecrypt(
                    kClientWriteKey, kClientWriteIv, Index,
                    sent + offset, 5,
                    sent + offset + 5, innerLength, sent + offset + 5 + innerLength,
                    inner.data());

                if (!NT_SUCCESS(status))
                {
                    return ::testing::AssertionFailure() << "record " << i << " does not open at sequence " << Index;
                }

                *InnerType = inner.back();
                Request->assign(C_CAST(const char*, inner.data()), innerLength - 1);
                return ::testing::AssertionSuccess();
            }

            offset += 5 + recordLength;
        }
    }

    NTSTATUS GetFileInformation()
    {
        wchar_t path[] = L"/media/file.bin";
        UNICODE_STRING pathString = MakePath(path);

        return BlorgHttpGetFileInformation(&pathString, OnFileInfo, nullptr);
    }

    static std::string FileInfoResponse()
    {
        return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(sizeof(kFileInfo) - 1) + "\r\n\r\n" +
            std::string(kFileInfo, sizeof(kFileInfo) - 1);
    }

    std::vector<std::vector<unsigned char>> Pieces;
    std::vector<SANDBOX_STEP> Steps;
    ULONG SavedRecvCapacity = 0;
};

TEST_F(HttpClientTlsTest, RequestsAreSealedInSequenceOnAKeptAliveConnection)
{
    DeliverInPieces({ SealRecord(0, 0x17, FileInfoResponse()), SealRecord(1, 0x17, FileInfoResponse()) });

    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();
    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();

    ASSERT_EQ(2, LastFileInfo.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastFileInfo.Status);
    EXPECT_EQ(4096u, LastFileInfo.Meta.Size);
    EXPECT_EQ(1u, SandboxSocketsCreated()) << "the second request did not stay on the kept-alive connection";
    EXPECT_EQ(1u, SandboxHandshakesStarted());

    for (size_t i = 0; i < 2; ++i)
    {
        std::string request;
        UCHAR innerType = 0;

        ASSERT_TRUE(OpenClientRecord(i, &request, &innerType));
        EXPECT_EQ(0x17, innerType) << "request " << i;
        EXPECT_EQ(0u, request.find("GET /get_dir_entry_info?path=")) << request;
        EXPECT_NE(std::string::npos, request.find("\r\n\r\n")) << "request " << i << " is not whole";
    }
}

TEST_F(HttpClientTlsTest, StackThatCannotGrowFailsTheRequestOnce)
{
    DeliverInPieces({ SealRecord(0, 0x17, FileInfoResponse()) });
    ShimSetRemainingStack(4096);
    ShimFailNextStackExpansion();

    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();

    EXPECT_EQ(1, LastFileInfo.Calls);
    EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, LastFileInfo.Status);
}

TEST_F(HttpClientTlsTest, RecordsSplitAcrossReceivesAndPackedTogetherAreReassembled)
{
    const std::vector<unsigned char> stream = Join({
        SealRecord(0, 0x17, "HTTP/1.1 206 Partial Content\r\nContent-Length: 12\r\n\r\n"),
        SealRecord(1, 0x17, "ABCD"),
        SealRecord(2, 0x17, "EFGH"),
        SealRecord(3, 0x17, "IJKL") });

    const size_t firstCut = 3;
    const size_t secondCut = stream.size() - 2 * (5 + 5 + TLS_TAG_LEN) - 10;

    DeliverInPieces({
        std::vector<unsigned char>(stream.begin(), stream.begin() + firstCut),
        std::vector<unsigned char>(stream.begin() + firstCut, stream.begin() + secondCut),
        std::vector<unsigned char>(stream.begin() + secondCut, stream.end()) });

    const ULONG64 decryptedBefore = BlorgStatisticsForCurrentProcessor()->TlsRecordsDecrypted;

    unsigned char target[12 + 16];
    memset(target, 0xEE, sizeof(target));

    ASSERT_EQ(STATUS_PENDING, Read(target, 12));
    Drain();

    ASSERT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_EQ(12u, LastRead.Bytes);
    EXPECT_EQ(0, memcmp(target, "ABCDEFGHIJKL", 12));
    EXPECT_EQ(decryptedBefore + 4, BlorgStatisticsForCurrentProcessor()->TlsRecordsDecrypted);

    for (size_t i = 12; i < sizeof(target); ++i)
    {
        ASSERT_EQ(0xEE, target[i]) << "byte " << i << " past the caller's buffer was written";
    }

    FreeMdl();
}

TEST_F(HttpClientTlsTest, FinalRecordOverhangingTheBufferIsCopiedFromScratch)
{
    DeliverInPieces({ Join({
        SealRecord(0, 0x17, "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\n"),
        SealRecord(1, 0x17, "WXYZ", 64) }) });

    unsigned char target[4 + 80];
    memset(target, 0xEE, sizeof(target));

    ASSERT_EQ(STATUS_PENDING, Read(target, 4));
    Drain();

    ASSERT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_EQ(0, memcmp(target, "WXYZ", 4));

    for (size_t i = 4; i < sizeof(target); ++i)
    {
        ASSERT_EQ(0xEE, target[i]) << "byte " << i << " past the caller's buffer was written";
    }

    FreeMdl();
}

TEST_F(HttpClientTlsTest, FinalRecordWithMoreContentThanRoomFailsTheRead)
{
    DeliverInPieces({ Join({
        SealRecord(0, 0x17, "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n\r\n"),
        SealRecord(1, 0x17, "WXYZWXYZ") }) });

    unsigned char target[4 + 80];
    memset(target, 0xEE, sizeof(target));

    ASSERT_EQ(STATUS_PENDING, Read(target, 4));
    Drain();

    ASSERT_EQ(1, LastRead.Calls);
    EXPECT_FALSE(NT_SUCCESS(LastRead.Status));

    for (size_t i = 4; i < sizeof(target); ++i)
    {
        ASSERT_EQ(0xEE, target[i]) << "byte " << i << " past the caller's buffer was written";
    }

    FreeMdl();
}

TEST_F(HttpClientTlsTest, PostHandshakeMessageIsDiscarded)
{
    DeliverInPieces({ Join({
        SealRecord(0, 0x16, std::string(40, '\x04')),
        SealRecord(1, 0x17, FileInfoResponse()) }) });

    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();

    ASSERT_EQ(1, LastFileInfo.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastFileInfo.Status);
    EXPECT_EQ(4096u, LastFileInfo.Meta.Size);
    EXPECT_EQ(1u, SandboxSocketsCreated()) << "the ticket was taken for a broken connection";
}

TEST_F(HttpClientTlsTest, PooledConnectionThePeerClosedIsRetriedWithAFreshHandshake)
{
    DeliverInPieces({ SealRecord(0, 0x17, FileInfoResponse()) }, CLOSE_STEP);

    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();
    ASSERT_EQ(1u, SandboxSocketsPooled());

    const ULONG64 retriesBefore = BlorgStatisticsForCurrentProcessor()->KeepAliveRetries;

    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();

    ASSERT_EQ(2, LastFileInfo.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastFileInfo.Status);
    EXPECT_EQ(4096u, LastFileInfo.Meta.Size);
    EXPECT_EQ(retriesBefore + 1, BlorgStatisticsForCurrentProcessor()->KeepAliveRetries);
    EXPECT_EQ(2u, SandboxSocketsCreated());
    EXPECT_EQ(2u, SandboxHandshakesStarted());

    std::string request;
    UCHAR innerType = 0;
    EXPECT_TRUE(OpenClientRecord(0, &request, &innerType))
        << "the retried request must be sealed from the fresh connection's first sequence number";
}

TEST_F(HttpClientTlsTest, PooledConnectionClosedWithCloseNotifyIsRetriedOnAFreshOne)
{
    DeliverInPieces({ SealRecord(0, 0x17, FileInfoResponse()), SealRecord(1, 0x15, std::string("\x01\x00", 2)) },
        CLOSE_STEP);

    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();
    ASSERT_EQ(1u, SandboxSocketsPooled());

    const ULONG64 retriesBefore = BlorgStatisticsForCurrentProcessor()->KeepAliveRetries;

    ASSERT_EQ(STATUS_PENDING, GetFileInformation());
    Drain();

    ASSERT_EQ(2, LastFileInfo.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastFileInfo.Status);
    EXPECT_EQ(4096u, LastFileInfo.Meta.Size);
    EXPECT_EQ(retriesBefore + 1, BlorgStatisticsForCurrentProcessor()->KeepAliveRetries);
    EXPECT_EQ(2u, SandboxSocketsCreated());
    EXPECT_EQ(2u, SandboxHandshakesStarted());
}

TEST_F(HttpClientTlsTest, PartialRecordIsMovedToTheFrontWhenTheTailCannotTakeAWholeRecord)
{
    const ULONG maxRecord = 5 + TLS_RECORD_CIPHERTEXT_MAX;

    BlorgTlsRecvCapacity = maxRecord + 2000;

    const std::string first(3000, 'a');
    const std::string second(16384, 'b');

    const std::vector<unsigned char> headers = SealRecord(0, 0x17,
        "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(first.size() + second.size()) + "\r\n\r\n");
    const std::vector<unsigned char> firstRecord = SealRecord(1, 0x17, first);
    const std::vector<unsigned char> secondRecord = SealRecord(2, 0x17, second);

    ASSERT_EQ(maxRecord, secondRecord.size());

    std::vector<unsigned char> arrival = Join({ headers, firstRecord });
    arrival.insert(arrival.end(), secondRecord.begin(), secondRecord.begin() + 1000);

    DeliverInPieces({ arrival, std::vector<unsigned char>(secondRecord.begin() + 1000, secondRecord.end()) });

    std::vector<unsigned char> target(first.size() + second.size());

    ASSERT_EQ(STATUS_PENDING, Read(target.data(), target.size()));
    Drain();

    ASSERT_EQ(1, LastRead.Calls);
    EXPECT_EQ(STATUS_SUCCESS, LastRead.Status);
    EXPECT_EQ(target.size(), LastRead.Bytes);
    EXPECT_EQ(0, memcmp(target.data(), (first + second).data(), target.size()));

    FreeMdl();
}

TEST_F(HttpClientTlsTest, ABufferedBodyIsGrownOnceAndNotAgainForItsLastRecordsTypeByte)
{
    auto fetch = [this](const std::string& Body, SIZE_T Misalignment) -> LONG
    {
        std::string response = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(Body.size()) + "\r\nX-Pad: ";

        while ((response.size() + 4) % 8 != Misalignment)
        {
            response += 'p';
        }

        response += "\r\n\r\n" + Body;

        std::vector<std::vector<unsigned char>> records;

        for (size_t at = 0; at < response.size(); at += 1024)
        {
            records.push_back(SealRecord(records.size(), 0x17, response.substr(at, 1024)));
        }

        DeliverInPieces({ Join(records) });

        wchar_t path[] = L"/media/file.bin";
        UNICODE_STRING pathString = MakePath(path);

        LastFileInfo = {};
        ShimPoolFailAt(-1);

        EXPECT_EQ(STATUS_PENDING, BlorgHttpGetFileInformation(&pathString, OnFileInfo, nullptr));

        Drain();

        LONG allocations = ShimPoolAllocations();

        EXPECT_EQ(1, LastFileInfo.Calls) << Body.size() << " bytes, misaligned by " << Misalignment;
        EXPECT_EQ(STATUS_SUCCESS, LastFileInfo.Status) << Body.size() << " bytes, misaligned by " << Misalignment;
        EXPECT_EQ(4096u, LastFileInfo.Meta.Size) << Body.size() << " bytes, misaligned by " << Misalignment;

        BlorgCleanupWskClient();

        return allocations;
    };

    const std::string shortBody(kFileInfo, sizeof(kFileInfo) - 1);
    std::string longBody = shortBody;
    longBody.append(20 * 1024, '\0');

    const LONG reference = fetch(shortBody, 4);

    for (SIZE_T misalignment : { SIZE_T(0), SIZE_T(4) })
    {
        EXPECT_EQ(reference + 1, fetch(longBody, misalignment))
            << "misaligned by " << misalignment
            << ": the body's buffer must be grown once, with room for the last record's type byte";
    }
}

}
