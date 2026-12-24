#pragma once

#include <string.h>

//
// Builds the DER SubjectPublicKeyInfo a server's certificate carries for a
// P-256 key (RFC 5480), which the driver only ever decodes: its header, as
// OpenSSL writes it, then the uncompressed point. Kept apart from Tls.c so
// the decoder is checked against bytes it did not supply. Included after
// Tls.h.
//
static inline void EncodeP256Spki(const UCHAR PublicKey[TLS_ECC_PUBKEY_LEN], UCHAR DerOut[TLS_SPKI_DER_LEN])
{
    static const UCHAR header[] =
    {
        0x30, 0x59,
        0x30, 0x13,
        0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
        0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07,
        0x03, 0x42, 0x00
    };

    memcpy(DerOut, header, sizeof(header));
    memcpy(DerOut + sizeof(header), PublicKey, TLS_ECC_PUBKEY_LEN);
}
