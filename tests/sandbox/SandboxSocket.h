#pragma once

#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
#include "..\..\src\TlsHandshake.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum _SANDBOX_STEP_KIND
{
    SandboxStepDeliver = 0,

    SandboxStepClose,

    SandboxStepFail,

    SandboxStepStall
} SANDBOX_STEP_KIND;

typedef struct _SANDBOX_STEP
{
    SANDBOX_STEP_KIND Kind;
    const unsigned char* Data;
    SIZE_T Length;
    NTSTATUS Status;

    BOOLEAN Inline;
} SANDBOX_STEP;

typedef struct SANDBOX_PEER
{
    const SANDBOX_STEP* Steps;
    SIZE_T StepCount;
    SIZE_T StepIndex;

    SIZE_T StepOffset;

    unsigned char SentBuffer[8192];
    SIZE_T SentLength;

    BOOLEAN Stalled;
} SANDBOX_PEER;

VOID SandboxInitialize(VOID);
VOID SandboxCleanup(VOID);

VOID SandboxSetPeerScript(const SANDBOX_STEP* Steps, SIZE_T StepCount);

VOID SandboxFailNextAcquires(ULONG Count);

VOID SandboxFailNextAcquiresWith(ULONG Count, NTSTATUS Status);

VOID SandboxFailNextHandshakesWith(ULONG Count, NTSTATUS Status);

VOID SandboxResetHandshakes(VOID);
ULONG SandboxHandshakesStarted(VOID);
ULONG SandboxHandshakesAbovePassive(VOID);

VOID SandboxSetTrafficKeys(const UCHAR* ClientKey, const UCHAR* ClientIv, const UCHAR* ServerKey, const UCHAR* ServerIv);

VOID SandboxDrainCompletions(VOID);

VOID SandboxResumeStalled(VOID);

ULONG SandboxSocketsParked(VOID);

ULONG SandboxSocketsCreated(VOID);
ULONG SandboxSocketsClosed(VOID);
ULONG SandboxSocketsPooled(VOID);
ULONG SandboxSocketsLive(VOID);

VOID SandboxSocketsReset(VOID);

const unsigned char* SandboxLastRequest(SIZE_T* Length);

#ifdef __cplusplus
}
#endif
