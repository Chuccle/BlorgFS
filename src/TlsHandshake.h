#pragma once

typedef VOID(*PBLORG_TLS_HANDSHAKE_COMPLETION)(NTSTATUS Status, PVOID CallerContext);

VOID BlorgTlsStartHandshakeAsync(
    PKSOCKET Socket,
    PBLORG_TLS_HANDSHAKE_COMPLETION CompletionRoutine,
    PVOID CallerContext);

VOID BlorgTlsHandshakeGlobalInit(VOID);
NTSTATUS BlorgTlsSetPin(const UCHAR Pin[TLS_HASH_LEN]);
BOOLEAN BlorgTlsCheckPin(const UCHAR* Spki, ULONG SpkiLen);
