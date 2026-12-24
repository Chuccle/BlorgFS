#pragma once

//
// Scriptable implementation of Socket.h / TlsHandshake.h.
//
// It substitutes the implementation, not the interface: the declarations
// and the KSOCKET layout come from the driver's own Socket.h, so a field
// added there is a field this sees. An earlier version declared its own
// KSOCKET, which had already drifted -- it was missing PoolEntry and
// carried three fields the real one does not have.
//
// What makes it a test tool rather than a stub is the script. A scenario
// declares what the peer does -- these bytes, then a short read, then a
// reset -- and whether each step completes inline or later. Both matter:
// inline completion is what builds the deep synchronous chains the real
// client's stack-expansion logic exists for, and only a script can
// produce the hostile shapes (a lying Content-Length, a record split
// across three receives, an alert mid-flight) that a well-behaved server
// never will.
//

#include "..\..\src\Driver.h"
#include "..\..\src\Socket.h"
#include "..\..\src\TlsHandshake.h"

#ifdef __cplusplus
extern "C" {
#endif

///////////////////////////////////////////////////////////////////////////
// Peer scripting
///////////////////////////////////////////////////////////////////////////

//
// One scripted step of peer behaviour. A receive consumes steps until it
// has satisfied its caller or hit a step that ends the conversation.
//
typedef enum _SANDBOX_STEP_KIND
{
    //
    // Deliver up to Length bytes from Data. A receive takes as much as
    // it asked for and leaves the rest for the next one, so a single
    // Deliver can feed many receives -- or, with a short Length, force a
    // response to arrive in pieces and exercise the client's
    // reassembly.
    //
    SandboxStepDeliver = 0,

    // Complete with zero bytes: the peer closed. The idle-close race.
    SandboxStepClose,

    // Complete with an error status, e.g. a reset or a timeout.
    SandboxStepFail,

    //
    // Deliver nothing and leave the request outstanding. Models a peer
    // that accepts and never answers -- in the driver the watchdog kills
    // this; here the scenario asserts the request is still parked, and
    // SandboxResumeStalled can let it carry on.
    //
    SandboxStepStall
} SANDBOX_STEP_KIND;

typedef struct _SANDBOX_STEP
{
    SANDBOX_STEP_KIND Kind;
    const unsigned char* Data;
    SIZE_T Length;
    NTSTATUS Status;

    //
    // TRUE completes the operation inline, before the issuing call
    // returns -- which is what chains synchronous completions deep enough
    // to reach the stack-expansion logic. FALSE defers it to the
    // scenario's drain, modelling a genuinely asynchronous completion.
    //
    BOOLEAN Inline;
} SANDBOX_STEP;

typedef struct SANDBOX_PEER
{
    const SANDBOX_STEP* Steps;
    SIZE_T StepCount;
    SIZE_T StepIndex;

    // Offset within the current Deliver step.
    SIZE_T StepOffset;

    // Bytes the client sent, for asserting on the request it built.
    unsigned char SentBuffer[128 * 1024];
    SIZE_T SentLength;

    BOOLEAN Stalled;
} SANDBOX_PEER;

//
// Installs the script every subsequently acquired socket replays.
// Sockets acquired from the pool keep their own position in it, so a
// keep-alive retry sees a *fresh* peer -- which is exactly the shape the
// driver's retry-on-reused-connection path assumes.
//
VOID SandboxInitialize(VOID);
VOID SandboxCleanup(VOID);

VOID SandboxSetPeerScript(const SANDBOX_STEP* Steps, SIZE_T StepCount);

//
// Fails the next N socket acquisitions with Status, for the connect-failure
// paths: STATUS_IO_TIMEOUT is what the real connect watchdog produces, and
// the client retries only that.
//
VOID SandboxFailNextAcquiresWith(ULONG Count, NTSTATUS Status);

//
// Fails the next N TLS handshakes with Status, as a server that dropped the
// connection would. Defined by NoTlsHandshakeStub.c, so only targets that
// link it have it.
//
VOID SandboxFailNextHandshakesWith(ULONG Count, NTSTATUS Status);

//
// Clears the above and the counts below, which are the handshakes started
// and those started above PASSIVE_LEVEL. Also NoTlsHandshakeStub.c's.
//
VOID SandboxResetHandshakes(VOID);
ULONG SandboxHandshakesStarted(VOID);
ULONG SandboxHandshakesAbovePassive(VOID);

//
// Sets the traffic keys every handshake completed from now on leaves on
// its socket, the client writing under ClientKey/ClientIv and reading under
// ServerKey/ServerIv, from sequence zero. Their handles are imported only
// once BlorgTlsGlobalInit has run. Each is TLS_KEY_LEN or TLS_IV_LEN
// bytes. Until it is called, and again after SandboxResetHandshakes, they
// are all zero. Also NoTlsHandshakeStub.c's.
//
VOID SandboxSetTrafficKeys(const UCHAR* ClientKey, const UCHAR* ClientIv, const UCHAR* ServerKey, const UCHAR* ServerIv);

//
// What DriverEntry asked of the transport: the host and port it resolved
// and the connections it asked to pre-warm. The next client start or
// resolution fails with a status set here.
//
VOID SandboxFailNextClientInitWith(NTSTATUS Status);
VOID SandboxFailNextResolveWith(NTSTATUS Status);
PCWSTR SandboxResolvedHost(VOID);
PCWSTR SandboxResolvedPort(VOID);
ULONG SandboxPrewarmRequested(VOID);

// Runs deferred connects until none remain, which sends their requests.
VOID SandboxDrainAcquires(VOID);

// Runs deferred (non-inline) completions until none remain, connects included.
VOID SandboxDrainCompletions(VOID);

// Whether a deferred connect or completion is waiting to be run.
BOOLEAN SandboxCompletionsPending(VOID);

// Runs deferred connects and then one other completion, if there is one.
VOID SandboxCompleteOne(VOID);

//
// Lets every receive parked on a Stall step carry on with the step after
// it, as a peer that was slow rather than dead. A scenario that needs a
// fetch kept in flight across drains stalls it, then resumes it here so
// it still completes before teardown.
//
VOID SandboxResumeStalled(VOID);

// Receives parked on a Stall step, waiting for SandboxResumeStalled.
ULONG SandboxSocketsParked(VOID);

// Counters a scenario asserts on.
ULONG SandboxSocketsCreated(VOID);
ULONG SandboxSocketsPooled(VOID);

VOID SandboxSocketsReset(VOID);

// The bytes the client wrote on its most recent connection.
const unsigned char* SandboxLastRequest(SIZE_T* Length);

#ifdef __cplusplus
}
#endif
