#pragma once

//
// The receive half of the TLS record layer: each connection's ciphertext
// accumulator, and the framing that takes whole records out of it. Both
// readers of a connection use it -- the handshake (TlsHandshake.c) and the
// HTTP client's record drain (Client.c) -- so ciphertext one of them
// received past its last record is there for the other.
//
// Needs PKSOCKET: include Driver.h, then Socket.h, before this.
//

//
// Bytes of ciphertext one accumulator holds, set once by
// BlorgInitialiseTlsRecord and never below one record of maximum size.
//
extern ULONG BlorgTlsRecvCapacity;

//
// Sizes the accumulators for this machine. Called before the first
// connection, at PASSIVE_LEVEL.
//
VOID BlorgInitialiseTlsRecord(VOID);

//
// The next whole record in Socket's accumulator: Record is its header and
// PayloadLength the bytes behind it, which stay where they are until the
// next BlorgTlsReceive. The record is consumed. STATUS_PENDING means none is
// complete and the caller should receive more; STATUS_INVALID_PARAMETER, that
// the peer declared one longer than TLS allows. <= DISPATCH_LEVEL.
//
NTSTATUS BlorgTlsNextRecord(PKSOCKET Socket, PUCHAR* Record, ULONG* PayloadLength);

//
// Receives whatever ciphertext arrives next into Socket's accumulator,
// allocating it on the connection's first receive. Completes and returns as
// BlorgReceiveWskAsyncMdl does; CompletionRoutine owes the bytes it is given
// to Socket->TlsRecvLength. <= DISPATCH_LEVEL.
//
NTSTATUS BlorgTlsReceive(PKSOCKET Socket, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);

//
// Frees Socket's accumulator, if it ever had one. <= DISPATCH_LEVEL.
//
VOID BlorgTlsFreeRecvBuffer(PKSOCKET Socket);
